#include "ipc/SingleInstance.h"

#include <glib.h>
#include <glib-unix.h>
#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <cstdlib>
#include <cstring>
#include <nlohmann/json.hpp>
#include <optional>
#include <string_view>
#include <thread>

namespace notepadx {
namespace {

using Clock = std::chrono::steady_clock;
constexpr auto kRequestTimeout = std::chrono::milliseconds(1500);
constexpr size_t kMaxPayloadBytes = 10 * 1024 * 1024;

std::optional<std::vector<std::string>> parseRequest(const std::string& payload) {
    try {
        const auto parsed = nlohmann::json::parse(payload);
        if (!parsed.is_object() || parsed.value("action", std::string{}) != "open" ||
            !parsed.contains("files") || !parsed["files"].is_array()) {
            return std::nullopt;
        }
        auto paths = parsed["files"].get<std::vector<std::string>>();
        for (const auto& path : paths) {
            if (path.empty() || path.find('\0') != std::string::npos) {
                return std::nullopt;
            }
        }
        return paths;
    } catch (const nlohmann::json::exception&) {
        return std::nullopt;
    }
}

bool waitForSocket(int fd, short events, Clock::time_point deadline) {
    for (;;) {
        const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now()).count();
        if (remaining <= 0) {
            return false;
        }
        pollfd descriptor{fd, events, 0};
        const int result = poll(&descriptor, 1, static_cast<int>(remaining));
        if (result < 0 && errno == EINTR) {
            continue;
        }
        return result > 0 && (descriptor.revents & (events | POLLHUP | POLLERR));
    }
}

bool sendRequestBytes(int fd, std::string_view bytes, Clock::time_point deadline) {
    while (!bytes.empty()) {
        if (!waitForSocket(fd, POLLOUT, deadline)) {
            return false;
        }
        const ssize_t sent = send(fd, bytes.data(), bytes.size(), MSG_NOSIGNAL);
        if (sent < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) {
            continue;
        }
        if (sent <= 0) {
            return false;
        }
        bytes.remove_prefix(static_cast<size_t>(sent));
    }
    return true;
}

} // namespace

struct SingleInstance::Connection {
    SingleInstance* owner;
    int fd;
    uint64_t sequence;
    Clock::time_point deadline;
    unsigned int readySource{0};
    unsigned int timeoutSource{0};
    uint32_t length{0};
    size_t lengthBytes{0};
    bool parsing{false};
    std::string payload{};
};

std::filesystem::path SingleInstance::defaultSocketPath() {
    const char* xdgRuntime = std::getenv("XDG_RUNTIME_DIR");
    if (xdgRuntime && *xdgRuntime) {
        return std::filesystem::path(xdgRuntime) / "notepadx.sock";
    }
    const uid_t uid = getuid();
    return "/tmp/notepadx-" + std::to_string(uid) + ".sock";
}

std::string SingleInstance::serializePayload(const std::vector<std::string>& files) {
    nlohmann::json j;
    j["action"] = "open";
    j["files"] = files;
    return j.dump();
}

std::vector<std::string> SingleInstance::deserializePayload(const std::string& jsonStr) {
    auto result = parseRequest(jsonStr);
    return result ? std::move(*result) : std::vector<std::string>{};
}

SingleInstance::SingleInstance(std::filesystem::path socketPath)
    : socketPath_(std::move(socketPath)) {
}

SingleInstance::~SingleInstance() {
    dispatcher_.stop();
    stop();
}

void SingleInstance::stop() {
    stopListening();
    if (lockFd_ >= 0) {
        close(lockFd_);
        lockFd_ = -1;
    }
}

void SingleInstance::stopListening() {
    while (!connections_.empty()) {
        removeConnection(connections_.begin()->first);
    }
    if (watchId_ != 0) {
        g_source_remove(watchId_);
        watchId_ = 0;
    }
    if (serverFd_ >= 0) {
        close(serverFd_);
        serverFd_ = -1;
    }
    if (ownsSocketPath_) {
        struct stat info {};
        if (lstat(socketPath_.c_str(), &info) == 0 &&
            info.st_dev == socketDevice_ && info.st_ino == socketInode_) {
            unlink(socketPath_.c_str());
        }
        ownsSocketPath_ = false;
    }
}

bool SingleInstance::notifyRunningInstance(const std::vector<std::string>& files) {
    struct sockaddr_un addr {};
    addr.sun_family = AF_UNIX;
    const std::string pathStr = socketPath_.string();
    if (pathStr.length() >= sizeof(addr.sun_path)) {
        return false;
    }
    std::strncpy(addr.sun_path, pathStr.c_str(), sizeof(addr.sun_path) - 1);

    // Convert relative paths to canonical/absolute paths
    std::vector<std::string> absFiles;
    absFiles.reserve(files.size());
    for (const auto& f : files) {
        std::error_code ec;
        auto p = std::filesystem::absolute(f, ec);
        absFiles.push_back(ec ? f : p.string());
    }

    std::string payload;
    try {
        payload = serializePayload(absFiles);
    } catch (const nlohmann::json::exception&) {
        return false;
    }
    if (payload.size() > kMaxPayloadBytes) {
        return false;
    }

    const auto deadline = Clock::now() + kRequestTimeout;
    int clientFd = -1;
    do {
        clientFd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
        if (clientFd < 0) {
            return false;
        }
        if (connect(clientFd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) == 0) {
            break;
        }
        const int failure = errno;
        close(clientFd);
        clientFd = -1;
        if (failure != ENOENT && failure != ECONNREFUSED && failure != EINTR && failure != EAGAIN) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    } while (Clock::now() < deadline);
    if (clientFd < 0) {
        return false;
    }
    const uint32_t length = static_cast<uint32_t>(payload.size());
    bool accepted = false;
    if (sendRequestBytes(clientFd, {reinterpret_cast<const char*>(&length), sizeof(length)}, deadline) &&
        sendRequestBytes(clientFd, payload, deadline)) {
        while (waitForSocket(clientFd, POLLIN, deadline)) {
            char ack = 0;
            const ssize_t received = recv(clientFd, &ack, 1, 0);
            if (received < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) {
                continue;
            }
            accepted = received == 1 && ack == 'K';
            break;
        }
    }
    close(clientFd);
    return accepted;
}

bool SingleInstance::claimEndpoint() {
    if (serverFd_ >= 0) {
        return true;
    }

    struct sockaddr_un addr {};
    addr.sun_family = AF_UNIX;
    const std::string pathStr = socketPath_.string();
    if (pathStr.empty() || pathStr.length() >= sizeof(addr.sun_path)) {
        return false;
    }
    std::strncpy(addr.sun_path, pathStr.c_str(), sizeof(addr.sun_path) - 1);

    const auto lockPath = pathStr + ".lock";
    lockFd_ = open(lockPath.c_str(), O_CREAT | O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK, 0600);
    struct stat info {};
    if (lockFd_ < 0 || fstat(lockFd_, &info) != 0 || !S_ISREG(info.st_mode) ||
        info.st_uid != getuid() || flock(lockFd_, LOCK_EX | LOCK_NB) != 0) {
        stop();
        return false;
    }

    serverFd_ = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (serverFd_ < 0) {
        stop();
        return false;
    }

    auto* address = reinterpret_cast<struct sockaddr*>(&addr);
    if (bind(serverFd_, address, sizeof(addr)) != 0) {
        if (errno != EADDRINUSE || lstat(pathStr.c_str(), &info) != 0 ||
            !S_ISSOCK(info.st_mode) || info.st_uid != getuid()) {
            stop();
            return false;
        }
        const int probe = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        if (probe < 0) {
            stop();
            return false;
        }
        const bool refused = connect(probe, address, sizeof(addr)) < 0 && errno == ECONNREFUSED;
        close(probe);
        if (!refused || unlink(pathStr.c_str()) != 0 || bind(serverFd_, address, sizeof(addr)) != 0) {
            stop();
            return false;
        }
    }
    if (lstat(pathStr.c_str(), &info) != 0 || !S_ISSOCK(info.st_mode)) {
        stop();
        return false;
    }
    ownsSocketPath_ = true;
    socketDevice_ = info.st_dev;
    socketInode_ = info.st_ino;
    if (listen(serverFd_, 16) != 0) {
        stop();
        return false;
    }
    return true;
}

bool SingleInstance::startListening(FilesReceivedCallback cb) {
    if (!claimEndpoint()) {
        return false;
    }
    filesCb_ = std::move(cb);
    if (watchId_ != 0) {
        return true;
    }

    // Register with GLib event loop
    GIOChannel* channel = g_io_channel_unix_new(serverFd_);
    watchId_ = g_io_add_watch(
        channel,
        static_cast<GIOCondition>(G_IO_IN | G_IO_PRI | G_IO_HUP | G_IO_ERR | G_IO_NVAL),
        +[](GIOChannel* /*source*/, GIOCondition cond, gpointer data) -> gboolean {
            auto* self = static_cast<SingleInstance*>(data);
            if (cond & (G_IO_ERR | G_IO_HUP | G_IO_NVAL)) {
                self->watchId_ = 0;
                self->stopListening();
                g_warning("NotepadX stopped accepting forwarded file requests.");
                return G_SOURCE_REMOVE;
            }
            if (cond & (G_IO_IN | G_IO_PRI)) {
                self->acceptConnections();
            }
            return G_SOURCE_CONTINUE;
        },
        this
    );
    g_io_channel_unref(channel);

    return true;
}

void SingleInstance::acceptConnections() {
    for (int i = 0; i < 4; ++i) {
        const int fd = accept4(serverFd_, nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK);
        if (fd < 0) {
            return;
        }
        struct ucred peer {};
        socklen_t peerLength = sizeof(peer);
        if (connections_.size() >= 16 || getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &peerLength) != 0 ||
            peer.uid != getuid()) {
            close(fd);
            continue;
        }
        auto connection = std::make_unique<Connection>(Connection{this, fd, ++nextConnection_,
                                                                  Clock::now() + kRequestTimeout});
        auto* state = connection.get();
        connections_.emplace(fd, std::move(connection));
        state->readySource = g_unix_fd_add(fd, static_cast<GIOCondition>(G_IO_IN | G_IO_HUP | G_IO_ERR | G_IO_NVAL),
            +[](gint client, GIOCondition condition, gpointer data) -> gboolean {
                auto* pending = static_cast<Connection*>(data);
                if (!(condition & (G_IO_ERR | G_IO_NVAL)) && pending->owner->readConnection(*pending)) {
                    if (pending->parsing) {
                        pending->readySource = 0;
                        return G_SOURCE_REMOVE;
                    }
                    return G_SOURCE_CONTINUE;
                }
                pending->readySource = 0;
                pending->owner->removeConnection(client);
                return G_SOURCE_REMOVE;
            }, state);
        state->timeoutSource = g_timeout_add(static_cast<guint>(kRequestTimeout.count()), +[](gpointer data) -> gboolean {
            auto* pending = static_cast<Connection*>(data);
            pending->timeoutSource = 0;
            pending->owner->removeConnection(pending->fd);
            return G_SOURCE_REMOVE;
        }, state);
    }
}

bool SingleInstance::readConnection(Connection& connection) {
    std::array<char, 16384> buffer;
    if (connection.lengthBytes < sizeof(connection.length)) {
        auto* header = reinterpret_cast<char*>(&connection.length);
        const auto read = recv(connection.fd, header + connection.lengthBytes,
                               sizeof(connection.length) - connection.lengthBytes, 0);
        if (read < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) {
            return true;
        }
        if (read <= 0) {
            return false;
        }
        connection.lengthBytes += static_cast<size_t>(read);
        if (connection.lengthBytes < sizeof(connection.length)) {
            return true;
        }
        if (connection.length == 0 || connection.length > kMaxPayloadBytes) {
            return false;
        }
    }

    const auto remaining = connection.length - connection.payload.size();
    const auto read = recv(connection.fd, buffer.data(), std::min(remaining, buffer.size()), 0);
    if (read < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) {
        return true;
    }
    if (read <= 0) {
        return false;
    }
    connection.payload.append(buffer.data(), static_cast<size_t>(read));
    if (connection.payload.size() != connection.length) {
        return true;
    }

    connection.parsing = true;
    const int fd = connection.fd;
    const auto sequence = connection.sequence;
    const auto deadline = connection.deadline;
    requestParser_.submit([this, fd, sequence, deadline, payload = std::move(connection.payload)] {
        std::optional<std::vector<std::string>> paths;
        try {
            if (Clock::now() < deadline) {
                paths = parseRequest(payload);
            }
        } catch (const std::exception&) {
        }
        dispatcher_.post([this, fd, sequence, deadline, paths = std::move(paths)]() mutable {
            const auto client = connections_.find(fd);
            if (client == connections_.end() || client->second->sequence != sequence) {
                return;
            }
            if (Clock::now() < deadline && paths && filesCb_ && filesCb_(std::move(*paths))) {
                ++acceptedRequests_;
                const char ack = 'K';
                while (send(fd, &ack, 1, MSG_NOSIGNAL) < 0 && errno == EINTR) {
                }
            }
            removeConnection(fd);
        });
    });
    return true;
}

void SingleInstance::removeConnection(int fd) {
    const auto connection = connections_.find(fd);
    if (connection == connections_.end()) {
        return;
    }
    if (connection->second->readySource != 0) {
        g_source_remove(connection->second->readySource);
    }
    if (connection->second->timeoutSource != 0) {
        g_source_remove(connection->second->timeoutSource);
    }
    close(fd);
    connections_.erase(connection);
}

bool SingleInstance::processPendingConnection(int timeoutMs) {
    const auto initial = acceptedRequests_;
    const auto deadline = Clock::now() + std::chrono::milliseconds(timeoutMs);
    do {
        if (!g_main_context_iteration(nullptr, FALSE) && timeoutMs > 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    } while (acceptedRequests_ == initial && Clock::now() < deadline);
    return acceptedRequests_ != initial;
}

} // namespace notepadx

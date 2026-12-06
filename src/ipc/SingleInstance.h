#pragma once

#include "platform/BackgroundTask.h"

#include <filesystem>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <sys/types.h>
#include <unordered_map>
#include <vector>

namespace notepadx {

class SingleInstance {
public:
    using FilesReceivedCallback = std::function<bool(std::vector<std::string> files)>;

    explicit SingleInstance(std::filesystem::path socketPath = defaultSocketPath());
    ~SingleInstance();

    SingleInstance(const SingleInstance&) = delete;
    SingleInstance& operator=(const SingleInstance&) = delete;

    SingleInstance(SingleInstance&&) = delete;
    SingleInstance& operator=(SingleInstance&&) = delete;

    // Attempts to notify an existing running instance.
    // Relative paths in `files` are converted to absolute paths relative to current_path.
    // Returns true once the running instance accepts the request for dispatch.
    bool notifyRunningInstance(const std::vector<std::string>& files);

    // Claims the endpoint and listens before the GTK application starts.
    bool claimEndpoint();

    // Registers the listener with the main loop.
    bool startListening(FilesReceivedCallback cb);

    // Pumps the same GLib sources with a bounded wait for standalone tests.
    bool processPendingConnection(int timeoutMs = 0);

    // Stops listening and unlinks the socket file.
    void stop();

    [[nodiscard]] bool isListening() const noexcept { return serverFd_ >= 0; }
    [[nodiscard]] const std::filesystem::path& socketPath() const noexcept { return socketPath_; }
    [[nodiscard]] int serverFd() const noexcept { return serverFd_; }

    static std::filesystem::path defaultSocketPath();
    static std::string serializePayload(const std::vector<std::string>& files);
    static std::vector<std::string> deserializePayload(const std::string& jsonStr);

private:
    struct Connection;
    void acceptConnections();
    bool readConnection(Connection& connection);
    void removeConnection(int fd);
    void stopListening();

    std::filesystem::path socketPath_;
    int serverFd_{-1};
    int lockFd_{-1};
    bool ownsSocketPath_{false};
    dev_t socketDevice_{};
    ino_t socketInode_{};
    unsigned int watchId_{0};
    std::unordered_map<int, std::unique_ptr<Connection>> connections_;
    size_t acceptedRequests_{0};
    uint64_t nextConnection_{0};
    FilesReceivedCallback filesCb_{nullptr};
    GtkDispatcher dispatcher_;
    SerialBackgroundQueue requestParser_;
};

} // namespace notepadx

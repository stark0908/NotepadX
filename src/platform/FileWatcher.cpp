#include "platform/FileWatcher.h"

#include <sys/inotify.h>
#include <vector>

namespace notepadx {

FileWatcher::FileWatcher(VersionReader readVersion) : readVersion_(std::move(readVersion)) {
    inotifyFd_ = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (inotifyFd_ >= 0) {
        auto* channel = g_io_channel_unix_new(inotifyFd_);
        watchSourceId_ = g_io_add_watch(channel,
            static_cast<GIOCondition>(G_IO_IN | G_IO_HUP | G_IO_ERR | G_IO_NVAL), onIoCallback, this);
        g_io_channel_unref(channel);
    }
}

FileWatcher::~FileWatcher() {
    dispatcher_.stop();
    unwatchAll();
    if (watchSourceId_ != 0) {
        g_source_remove(watchSourceId_);
    }
    if (inotifyFd_ >= 0) {
        close(inotifyFd_);
    }
}

bool FileWatcher::watchDirectory(const std::string& path, WatchedDirectory& directory) {
    if (directory.descriptor >= 0) {
        return true;
    }
    if (inotifyFd_ < 0) {
        return false;
    }
    constexpr uint32_t flags = IN_ONLYDIR | IN_CLOSE_WRITE | IN_MOVED_TO | IN_MOVED_FROM |
                               IN_CREATE | IN_DELETE | IN_ATTRIB | IN_DELETE_SELF | IN_MOVE_SELF;
    directory.descriptor = inotify_add_watch(inotifyFd_, path.c_str(), flags);
    if (directory.descriptor < 0) {
        return false;
    }
    directoryByDescriptor_[directory.descriptor] = path;
    return true;
}

bool FileWatcher::watch(const std::string& filePath, std::optional<FileVersion> version, ChangeCallback cb) {
    if (inotifyFd_ < 0 || filePath.empty() || !cb) {
        return false;
    }
    if (isWatching(filePath)) {
        auto& watched = files_.at(filePath);
        watched.version = version;
        watched.callback = std::move(cb);
        watched.generation = ++nextGeneration_;
        pendingPaths_.insert(filePath);
        scheduleDispatch();
        return true;
    }
    const std::filesystem::path path(filePath);
    std::error_code error;
    const auto parent = std::filesystem::canonical(path.has_parent_path() ? path.parent_path() : ".", error);
    if (error) {
        return false;
    }
    const std::string directoryName = parent.string();
    const std::string fileName = path.filename().string();
    auto& directory = directories_[directoryName];
    if (!watchDirectory(directoryName, directory)) {
        if (directory.filesByName.empty()) {
            directories_.erase(directoryName);
        }
        return false;
    }
    directory.filesByName[fileName] = filePath;
    files_[filePath] = {directoryName, fileName, version, std::move(cb), ++nextGeneration_};
    pendingPaths_.insert(filePath);
    scheduleDispatch();
    return true;
}

bool FileWatcher::unwatch(const std::string& filePath) {
    const auto file = files_.find(filePath);
    if (file == files_.end()) {
        return false;
    }
    auto directory = directories_.find(file->second.directory);
    if (directory != directories_.end()) {
        directory->second.filesByName.erase(file->second.name);
        if (directory->second.filesByName.empty()) {
            if (directory->second.descriptor >= 0) {
                inotify_rm_watch(inotifyFd_, directory->second.descriptor);
                directoryByDescriptor_.erase(directory->second.descriptor);
            }
            directories_.erase(directory);
        }
    }
    files_.erase(file);
    pendingPaths_.erase(filePath);
    if (pendingPaths_.empty() && dispatchSourceId_ != 0) {
        g_source_remove(dispatchSourceId_);
        dispatchSourceId_ = 0;
    }
    return true;
}

void FileWatcher::unwatchAll() {
    for (const auto& [descriptor, path] : directoryByDescriptor_) {
        inotify_rm_watch(inotifyFd_, descriptor);
    }
    if (dispatchSourceId_ != 0) {
        g_source_remove(dispatchSourceId_);
        dispatchSourceId_ = 0;
    }
    directoryByDescriptor_.clear();
    directories_.clear();
    files_.clear();
    pendingPaths_.clear();
}

bool FileWatcher::isWatching(const std::string& filePath) const {
    const auto file = files_.find(filePath);
    if (file == files_.end()) {
        return false;
    }
    const auto directory = directories_.find(file->second.directory);
    return directory != directories_.end() && directory->second.descriptor >= 0;
}

gboolean FileWatcher::onIoCallback(GIOChannel*, GIOCondition condition, gpointer data) {
    auto* self = static_cast<FileWatcher*>(data);
    if (condition & (G_IO_HUP | G_IO_ERR | G_IO_NVAL)) {
        self->watchSourceId_ = 0;
        self->unwatchAll();
        close(self->inotifyFd_);
        self->inotifyFd_ = -1;
        g_warning("NotepadX stopped monitoring external file changes.");
        return G_SOURCE_REMOVE;
    }
    if (condition & G_IO_IN) {
        self->processInotifyEvents();
    }
    return G_SOURCE_CONTINUE;
}

void FileWatcher::processInotifyEvents() {
    alignas(inotify_event) char buffer[4096];
    const ssize_t length = read(inotifyFd_, buffer, sizeof(buffer));
    for (ssize_t offset = 0; offset < length;) {
        const auto* event = reinterpret_cast<const inotify_event*>(buffer + offset);
        offset += sizeof(inotify_event) + event->len;
        if (event->mask & IN_Q_OVERFLOW) {
            for (const auto& [path, file] : files_) {
                pendingPaths_.insert(path);
            }
            continue;
        }
        const auto name = directoryByDescriptor_.find(event->wd);
        if (name == directoryByDescriptor_.end()) {
            continue;
        }
        auto& directory = directories_.at(name->second);
        if (event->mask & (IN_IGNORED | IN_DELETE_SELF | IN_MOVE_SELF | IN_UNMOUNT)) {
            if (!(event->mask & IN_IGNORED)) {
                inotify_rm_watch(inotifyFd_, event->wd);
            }
            directory.descriptor = -1;
            directoryByDescriptor_.erase(name);
            for (const auto& [fileName, path] : directory.filesByName) {
                pendingPaths_.insert(path);
            }
        } else if (event->len > 0) {
            const auto file = directory.filesByName.find(event->name);
            if (file != directory.filesByName.end()) {
                pendingPaths_.insert(file->second);
            }
        }
    }
    scheduleDispatch();
}

void FileWatcher::scheduleDispatch() {
    if (dispatchSourceId_ == 0 && !checkingVersions_ && !pendingPaths_.empty()) {
        dispatchSourceId_ = g_timeout_add(75, +[](gpointer data) -> gboolean {
            auto* self = static_cast<FileWatcher*>(data);
            self->dispatchSourceId_ = 0;
            self->dispatchChanges();
            return G_SOURCE_REMOVE;
        }, this);
    }
}

void FileWatcher::dispatchChanges() {
    struct VersionCheck {
        std::string path;
        uint64_t generation;
        std::optional<FileVersion> version;
    };
    constexpr size_t batchSize = 32;
    std::vector<VersionCheck> checks;
    checks.reserve(std::min(batchSize, pendingPaths_.size()));
    for (size_t count = 0; count < batchSize && !pendingPaths_.empty(); ++count) {
        auto path = pendingPaths_.extract(pendingPaths_.begin());
        const auto file = files_.find(path.value());
        if (file == files_.end()) {
            continue;
        }
        auto& directory = directories_.at(file->second.directory);
        if (!watchDirectory(file->second.directory, directory)) {
            g_warning("Could not restore NotepadX file monitoring for '%s'.", file->second.directory.c_str());
        }
        checks.push_back({std::move(path.value()), file->second.generation, std::nullopt});
    }
    if (checks.empty()) {
        scheduleDispatch();
        return;
    }

    checkingVersions_ = true;
    versionChecks_.submit([this, checks = std::move(checks)]() mutable {
        for (auto& check : checks) {
            check.version = readVersion_(check.path);
        }
        dispatcher_.post([this, checks = std::move(checks)] {
            checkingVersions_ = false;
            for (const auto& check : checks) {
                const auto file = files_.find(check.path);
                if (file == files_.end() || file->second.generation != check.generation ||
                    file->second.version == check.version) {
                    continue;
                }
                file->second.version = check.version;
                const auto callback = file->second.callback;
                callback(check.path, check.version);
            }
            scheduleDispatch();
        });
    });
}

} // namespace notepadx

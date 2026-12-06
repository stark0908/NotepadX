#pragma once

#include "platform/BackgroundTask.h"
#include "platform/FileIO.h"

#include <glib.h>
#include <functional>
#include <string>
#include <unordered_map>
#include <unordered_set>

namespace notepadx {

class FileWatcher {
public:
    using ChangeCallback = std::function<void(const std::string& path, std::optional<FileVersion> version)>;
    using VersionReader = std::function<std::optional<FileVersion>(const std::filesystem::path&)>;

    explicit FileWatcher(VersionReader readVersion = readFileVersion);
    ~FileWatcher();

    FileWatcher(const FileWatcher&) = delete;
    FileWatcher& operator=(const FileWatcher&) = delete;

    FileWatcher(FileWatcher&&) = delete;
    FileWatcher& operator=(FileWatcher&&) = delete;

    bool watch(const std::string& filePath, std::optional<FileVersion> version, ChangeCallback cb);
    bool unwatch(const std::string& filePath);
    void unwatchAll();

    [[nodiscard]] bool isWatching(const std::string& filePath) const;

private:
    struct WatchedFile {
        std::string directory;
        std::string name;
        std::optional<FileVersion> version;
        ChangeCallback callback;
        uint64_t generation;
    };
    struct WatchedDirectory {
        int descriptor{-1};
        std::unordered_map<std::string, std::string> filesByName;
    };

    bool watchDirectory(const std::string& path, WatchedDirectory& directory);
    void scheduleDispatch();
    void processInotifyEvents();
    void dispatchChanges();
    static gboolean onIoCallback(GIOChannel* channel, GIOCondition condition, gpointer userData);

    int inotifyFd_{-1};
    unsigned int watchSourceId_{0};
    unsigned int dispatchSourceId_{0};
    uint64_t nextGeneration_{0};
    bool checkingVersions_{false};

    std::unordered_map<std::string, WatchedFile> files_;
    std::unordered_map<std::string, WatchedDirectory> directories_;
    std::unordered_map<int, std::string> directoryByDescriptor_;
    std::unordered_set<std::string> pendingPaths_;
    VersionReader readVersion_;
    GtkDispatcher dispatcher_;
    SerialBackgroundQueue versionChecks_;
};

} // namespace notepadx

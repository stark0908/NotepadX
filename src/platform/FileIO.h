#pragma once

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace notepadx {

struct FileVersion {
    dev_t device;
    ino_t inode;
    off_t size;
    int64_t modifiedSeconds;
    long modifiedNanoseconds;

    bool operator==(const FileVersion&) const = default;
};

inline FileVersion fileVersionFromStat(const struct stat& info) {
    return {info.st_dev, info.st_ino, info.st_size, info.st_mtim.tv_sec, info.st_mtim.tv_nsec};
}

inline std::optional<FileVersion> readFileVersion(const std::filesystem::path& path) {
    struct stat info {};
    if (stat(path.c_str(), &info) != 0 || !S_ISREG(info.st_mode)) {
        return std::nullopt;
    }
    return fileVersionFromStat(info);
}

inline std::optional<std::string> readFileBytes(const std::filesystem::path& path, FileVersion* fileVersion = nullptr) {
    struct InputFile {
        int fd;
        ~InputFile() { if (fd >= 0) close(fd); }
    } in{open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK)};
    struct stat info {};
    if (in.fd < 0 || fstat(in.fd, &info) != 0 || !S_ISREG(info.st_mode)) {
        return std::nullopt;
    }
    const auto before = fileVersionFromStat(info);
    std::string bytes;
    if (before.size > 0 && static_cast<uintmax_t>(before.size) <= bytes.max_size()) {
        bytes.reserve(static_cast<size_t>(before.size));
    }
    std::array<char, 64 * 1024> chunk;
    for (;;) {
        const ssize_t count = read(in.fd, chunk.data(), chunk.size());
        if (count < 0 && errno == EINTR) {
            continue;
        }
        if (count < 0) {
            return std::nullopt;
        }
        if (count == 0) {
            if ((before.size > 0 && static_cast<uintmax_t>(before.size) != bytes.size()) ||
                readFileVersion(path) != before) {
                return std::nullopt;
            }
            if (fileVersion) {
                *fileVersion = before;
            }
            return bytes;
        }
        bytes.append(chunk.data(), static_cast<size_t>(count));
    }
}

inline bool writeFileAtomically(const std::filesystem::path& path, std::string_view bytes,
                                bool preservePermissions = false,
                                const std::optional<FileVersion>* expected = nullptr,
                                FileVersion* installed = nullptr) {
    std::string temporary = (path.parent_path() / ".notepadx-XXXXXX").string();
    const int fd = mkostemp(temporary.data(), O_CLOEXEC);
    if (fd < 0) {
        return false;
    }

    bool ok = true;
    while (!bytes.empty()) {
        const auto count = std::min(bytes.size(), size_t{1024 * 1024 * 1024});
        const ssize_t written = write(fd, bytes.data(), count);
        if (written < 0 && errno == EINTR) {
            continue;
        }
        if (written <= 0) {
            ok = false;
            break;
        }
        bytes.remove_prefix(static_cast<size_t>(written));
    }

    struct stat existing {};
    if (ok && preservePermissions && stat(path.c_str(), &existing) == 0) {
        ok = S_ISREG(existing.st_mode) && fchmod(fd, existing.st_mode & 0777) == 0;
    }
    struct stat written {};
    if (ok && installed) {
        ok = fstat(fd, &written) == 0;
    }
    if (close(fd) != 0) {
        ok = false;
    }
    int directoryFd = -1;
    if (ok && expected) {
        const auto directory = path.has_parent_path() ? path.parent_path() : std::filesystem::path(".");
        directoryFd = open(directory.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        ok = directoryFd >= 0 && flock(directoryFd, LOCK_EX | LOCK_NB) == 0;
        if (ok) {
            if (lstat(path.c_str(), &existing) == 0) {
                ok = S_ISREG(existing.st_mode) && *expected == fileVersionFromStat(existing);
            } else {
                ok = errno == ENOENT && !expected->has_value();
            }
        }
    }
    const bool committed = ok && rename(temporary.c_str(), path.c_str()) == 0;
    if (directoryFd >= 0) {
        close(directoryFd);
    }
    if (committed) {
        if (installed) {
            *installed = fileVersionFromStat(written);
        }
        return true;
    }
    unlink(temporary.c_str());
    return false;
}

} // namespace notepadx

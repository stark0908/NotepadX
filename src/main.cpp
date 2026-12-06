#include "app/Application.h"
#include "ipc/SingleInstance.h"

#include <cerrno>
#include <fcntl.h>
#include <iostream>
#include <string>
#include <sys/file.h>
#include <unistd.h>
#include <vector>

namespace {

class SecondaryWindowProfile {
public:
    ~SecondaryWindowProfile() {
        if (lockFd_ >= 0) {
            close(lockFd_);
        }
    }

    bool acquire() {
        const auto root = notepadx::SessionManager::defaultSessionFile().parent_path() / "windows";
        for (size_t slot = 1; slot <= 256; ++slot) {
            path_ = root / std::to_string(slot);
            std::error_code error;
            std::filesystem::create_directories(path_, error);
            if (error) {
                return false;
            }
            const int fd = open((path_ / "profile.lock").c_str(),
                                O_CREAT | O_RDONLY | O_CLOEXEC | O_NOFOLLOW, 0600);
            if (fd < 0) {
                return false;
            }
            if (flock(fd, LOCK_EX | LOCK_NB) == 0) {
                lockFd_ = fd;
                return true;
            }
            const int failure = errno;
            close(fd);
            if (failure != EWOULDBLOCK) {
                return false;
            }
        }
        return false;
    }

    const std::filesystem::path& path() const { return path_; }

private:
    int lockFd_{-1};
    std::filesystem::path path_;
};

} // namespace

int main(int argc, char* argv[]) {
    const auto startTime = std::chrono::steady_clock::now();
    g_set_prgname("notepadx");
    g_set_application_name("NotepadX");

    using BenchmarkMode = notepadx::Application::BenchmarkMode;
    bool forceNewWindow = false;
    BenchmarkMode benchmarkMode = BenchmarkMode::Disabled;
    std::vector<std::string> files;

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--new-window") {
            forceNewWindow = true;
        } else if (arg == "--bench-startup") {
            benchmarkMode = BenchmarkMode::Startup;
        } else if (arg == "--bench-open") {
            benchmarkMode = BenchmarkMode::OpenAfterStartup;
        } else if (arg == "--bench-ready") {
            benchmarkMode = BenchmarkMode::Ready;
        } else if (!arg.empty() && arg[0] != '-') {
            files.push_back(arg);
        }
    }
    const bool benchmarking = benchmarkMode != BenchmarkMode::Disabled;
    forceNewWindow = forceNewWindow || benchmarking;

    notepadx::SingleInstance instance;
    if (!forceNewWindow && !instance.claimEndpoint()) {
        if (instance.notifyRunningInstance(files)) {
            return 0;
        }
        std::cerr << "Could not start or contact the primary NotepadX instance.\n";
        return 1;
    }

    SecondaryWindowProfile profile;
    if (forceNewWindow && !benchmarking && !profile.acquire()) {
        std::cerr << "Could not open a separate NotepadX window profile.\n";
        return 1;
    }
    notepadx::Application app(forceNewWindow ? nullptr : &instance, profile.path());
    app.setBenchmarkMode(benchmarkMode, startTime);

    std::vector<char*> cleanArgv;
    cleanArgv.push_back(argv[0]);
    for (int i = 1; i < argc; ++i) {
        std::string_view arg = argv[i];
        if (arg != "--new-window" && arg != "--bench-startup" && arg != "--bench-open" && arg != "--bench-ready") {
            cleanArgv.push_back(argv[i]);
        }
    }
    cleanArgv.push_back(nullptr);
    int cleanArgc = static_cast<int>(cleanArgv.size()) - 1;

    return app.run(cleanArgc, cleanArgv.data());
}

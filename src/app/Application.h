#pragma once

#include <gtk/gtk.h>
#include "app/MainWindow.h"
#include "ipc/SingleInstance.h"

#include <chrono>
#include <deque>
#include <memory>
#include <vector>
#include <string>

namespace notepadx {

class Application {
public:
    enum class BenchmarkMode { Disabled, Startup, OpenAfterStartup, Ready };

    explicit Application(SingleInstance* singleInstance, std::filesystem::path profile = {});
    ~Application();

    Application(const Application&) = delete;
    Application& operator=(const Application&) = delete;

    int run(int argc, char* argv[]);

    void setBenchmarkMode(BenchmarkMode mode, std::chrono::steady_clock::time_point start) noexcept {
        benchMode_ = mode;
        startTime_ = start;
    }

    [[nodiscard]] MainWindow* mainWindow() const noexcept { return mainWindow_.get(); }

private:
    void ensureInitialized();
    bool queueForwardedFiles(std::vector<std::string> files);
    void startBenchmark(std::vector<std::string> files);
    void openBenchmarkFiles(std::function<void()> onComplete);
    void watchBenchmarkFrame();
    void onBenchmarkFrame();
    void stopBenchmark();
    void failBenchmark(const char* reason);

    static void onActivate(GtkApplication* app, gpointer userData);
    static void onOpen(GtkApplication* app, GFile** files, gint nFiles, const gchar* hint, gpointer userData);

    GtkApplication* app_{nullptr};
    std::unique_ptr<MainWindow> mainWindow_;
    SingleInstance* singleInstance_{nullptr};
    std::filesystem::path profile_;
    std::deque<std::string> forwardedFiles_;
    guint forwardedOpenSource_{0};
    BenchmarkMode benchMode_{BenchmarkMode::Disabled};
    std::chrono::steady_clock::time_point startTime_{};
    std::chrono::steady_clock::time_point initializedAt_{};
    std::chrono::steady_clock::time_point restoredAt_{};
    std::chrono::steady_clock::time_point startupFrameAt_{};
    std::chrono::steady_clock::time_point openStartedAt_{};
    std::chrono::steady_clock::time_point openFinishedAt_{};
    std::vector<std::string> benchmarkFiles_;
    size_t benchmarkOpensRemaining_{0};
    int restoredTabs_{0};
    size_t restoredBytes_{0};
    GdkFrameClock* benchmarkClock_{nullptr};
    gulong benchmarkFrameHandler_{0};
    guint benchmarkOpenSource_{0};
    bool benchmarkFailed_{false};
};

} // namespace notepadx

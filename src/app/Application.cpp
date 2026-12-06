#include "app/Application.h"

#include <chrono>
#include <iostream>
#include <sys/resource.h>
#include <tuple>

namespace notepadx {

Application::Application(SingleInstance* singleInstance, std::filesystem::path profile)
    : app_(gtk_application_new("org.notepadx.editor",
                               static_cast<GApplicationFlags>(G_APPLICATION_HANDLES_OPEN | G_APPLICATION_NON_UNIQUE))),
      singleInstance_(singleInstance), profile_(std::move(profile)) {
    g_signal_connect(app_, "activate", G_CALLBACK(onActivate), this);
    g_signal_connect(app_, "open", G_CALLBACK(onOpen), this);
}

Application::~Application() {
    stopBenchmark();
    if (forwardedOpenSource_ != 0) {
        g_source_remove(forwardedOpenSource_);
    }
    if (singleInstance_) {
        singleInstance_->stop();
    }
    if (mainWindow_ && mainWindow_->window()) {
        gtk_widget_destroy(mainWindow_->window());
    }
    mainWindow_.reset();
    if (app_) {
        g_object_unref(app_);
    }
}

void Application::ensureInitialized() {
    if (!mainWindow_) {
        mainWindow_ = std::make_unique<MainWindow>(app_, profile_);
        if (singleInstance_) {
            singleInstance_->startListening([this](std::vector<std::string> files) {
                return queueForwardedFiles(std::move(files));
            });
        }
    }
}

bool Application::queueForwardedFiles(std::vector<std::string> files) {
    if (!mainWindow_ || !mainWindow_->acceptsOpenRequests() || files.size() + forwardedFiles_.size() > 8192) {
        return false;
    }
    for (auto& path : files) {
        forwardedFiles_.push_back(std::move(path));
    }
    if (forwardedOpenSource_ == 0) {
        forwardedOpenSource_ = g_idle_add(+[](gpointer data) -> gboolean {
            auto* self = static_cast<Application*>(data);
            if (!self->mainWindow_->acceptsOpenRequests()) {
                self->forwardedFiles_.clear();
                self->forwardedOpenSource_ = 0;
                return G_SOURCE_REMOVE;
            }
            self->mainWindow_->present();
            if (!self->forwardedFiles_.empty()) {
                std::string path = std::move(self->forwardedFiles_.front());
                self->forwardedFiles_.pop_front();
                self->mainWindow_->openFile(path);
            }
            if (!self->forwardedFiles_.empty()) {
                return G_SOURCE_CONTINUE;
            }
            self->forwardedOpenSource_ = 0;
            return G_SOURCE_REMOVE;
        }, this);
    }
    return true;
}

int Application::run(int argc, char* argv[]) {
    const int status = g_application_run(G_APPLICATION(app_), argc, argv);
    return benchmarkFailed_ ? 1 : status;
}

namespace {

double milliseconds(std::chrono::steady_clock::duration duration) {
    return std::chrono::duration<double, std::milli>(duration).count();
}

} // namespace

void Application::onActivate([[maybe_unused]] GtkApplication* app, gpointer userData) {
    auto* self = static_cast<Application*>(userData);
    self->ensureInitialized();
    if (self->benchMode_ == BenchmarkMode::Disabled) {
        self->mainWindow_->show();
    } else {
        self->startBenchmark({});
    }
}

void Application::onOpen([[maybe_unused]] GtkApplication* app,
                       GFile** files,
                       gint nFiles,
                       [[maybe_unused]] const gchar* hint,
                       gpointer userData) {
    auto* self = static_cast<Application*>(userData);
    self->ensureInitialized();

    std::vector<std::string> paths;
    if (files && nFiles > 0) {
        paths.reserve(static_cast<size_t>(nFiles));
        for (gint i = 0; i < nFiles; ++i) {
            char* path = g_file_get_path(files[i]);
            if (path) {
                paths.emplace_back(path);
                g_free(path);
            } else if (self->benchMode_ != BenchmarkMode::Disabled) {
                self->failBenchmark("A fixture is not a local file.");
                return;
            }
        }
    }

    if (self->benchMode_ == BenchmarkMode::Disabled) {
        self->mainWindow_->show();
        for (const auto& path : paths) {
            self->mainWindow_->openFile(path);
        }
    } else {
        self->startBenchmark(std::move(paths));
    }
}

void Application::startBenchmark(std::vector<std::string> files) {
    initializedAt_ = std::chrono::steady_clock::now();
    mainWindow_->whenSessionRestored([this, files = std::move(files)]() mutable {
        restoredAt_ = std::chrono::steady_clock::now();
        std::tie(restoredTabs_, restoredBytes_) = mainWindow_->documentStats();
        benchmarkFiles_ = std::move(files);
        if (benchMode_ == BenchmarkMode::OpenAfterStartup && benchmarkFiles_.empty()) {
            failBenchmark("The open benchmark requires at least one fixture.");
            return;
        }
        if (benchMode_ == BenchmarkMode::OpenAfterStartup || benchmarkFiles_.empty()) {
            watchBenchmarkFrame();
        } else {
            openBenchmarkFiles([this] { watchBenchmarkFrame(); });
        }
    });
}

void Application::watchBenchmarkFrame() {
    auto* window = mainWindow_->window();
    gtk_widget_realize(window);
    auto* clock = gtk_widget_get_frame_clock(window);
    if (!clock) {
        failBenchmark("GTK did not provide a frame clock.");
        return;
    }
    benchmarkClock_ = GDK_FRAME_CLOCK(g_object_ref(clock));
    benchmarkFrameHandler_ = g_signal_connect(clock, "after-paint", G_CALLBACK(+[](GdkFrameClock*, gpointer data) {
        static_cast<Application*>(data)->onBenchmarkFrame();
    }), this);
    mainWindow_->show();
    gtk_widget_queue_draw(window);
}

void Application::openBenchmarkFiles(std::function<void()> onComplete) {
    mainWindow_->beginFileOpenTiming();
    benchmarkOpensRemaining_ = benchmarkFiles_.size();
    openStartedAt_ = std::chrono::steady_clock::now();
    for (const auto& path : benchmarkFiles_) {
        mainWindow_->openFile(path, [this, onComplete](bool opened) {
            if (benchmarkFailed_) {
                return;
            }
            if (!opened) {
                failBenchmark("Could not open a benchmark fixture.");
                return;
            }
            if (--benchmarkOpensRemaining_ == 0) {
                openFinishedAt_ = std::chrono::steady_clock::now();
                onComplete();
            }
        });
    }
}

void Application::onBenchmarkFrame() {
    const auto now = std::chrono::steady_clock::now();
    if (startupFrameAt_ == std::chrono::steady_clock::time_point{}) {
        startupFrameAt_ = now;
        if (benchMode_ == BenchmarkMode::OpenAfterStartup) {
            benchmarkOpenSource_ = g_idle_add(+[](gpointer data) -> gboolean {
                auto* self = static_cast<Application*>(data);
                self->benchmarkOpenSource_ = 0;
                self->openBenchmarkFiles([self] {
                    gtk_widget_queue_draw(self->mainWindow_->window());
                });
                return G_SOURCE_REMOVE;
            }, this);
            return;
        }
    }
    const bool openedFiles = openFinishedAt_ != std::chrono::steady_clock::time_point{};
    if (benchMode_ == BenchmarkMode::OpenAfterStartup && !openedFiles) {
        return;
    }

    const auto [tabs, bytes] = mainWindow_->documentStats();
    const auto timing = mainWindow_->fileOpenTiming();
    struct rusage usage{};
    const auto peakRss = getrusage(RUSAGE_SELF, &usage) == 0 ? std::to_string(usage.ru_maxrss) : "NA";
    std::cout << "BENCHMARK_RESULT"
              << " initial_frame_ms=" << milliseconds(startupFrameAt_ - startTime_)
              << " initialized_ms=" << milliseconds(initializedAt_ - startTime_)
              << " restored_ms=" << milliseconds(restoredAt_ - startTime_)
              << " open_ms=" << (openedFiles ? milliseconds(openFinishedAt_ - openStartedAt_) : 0)
              << " open_to_frame_ms=" << (openedFiles ? milliseconds(now - openStartedAt_) : 0)
              << " final_frame_ms=" << milliseconds(now - startTime_)
              << " path_ms=" << timing.pathMs << " read_ms=" << timing.readMs << " decode_ms=" << timing.decodeMs
              << " install_ms=" << timing.installMs << " editor_insert_ms=" << timing.textInstall.insertionMs
              << " editor_other_ms=" << timing.textInstall.otherMessagesMs
              << " restored_tabs=" << restoredTabs_ << " restored_bytes=" << restoredBytes_
              << " tabs=" << tabs << " bytes=" << bytes
              << " peak_rss_kib=" << peakRss
              << " backend=" << G_OBJECT_TYPE_NAME(gtk_widget_get_display(mainWindow_->window()))
              << std::endl;
    stopBenchmark();
    if (benchMode_ != BenchmarkMode::Ready) {
        g_application_quit(G_APPLICATION(app_));
    }
}

void Application::stopBenchmark() {
    if (benchmarkOpenSource_ != 0) {
        g_source_remove(benchmarkOpenSource_);
        benchmarkOpenSource_ = 0;
    }
    if (benchmarkClock_) {
        g_signal_handler_disconnect(benchmarkClock_, benchmarkFrameHandler_);
        g_clear_object(&benchmarkClock_);
        benchmarkFrameHandler_ = 0;
    }
}

void Application::failBenchmark(const char* reason) {
    benchmarkFailed_ = true;
    std::cerr << "Benchmark failed: " << reason << '\n';
    stopBenchmark();
    g_application_quit(G_APPLICATION(app_));
}

} // namespace notepadx

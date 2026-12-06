#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <string>
#include <unordered_set>

namespace notepadx {

class Autosave {
public:
    using SaveCallback = std::function<bool(const std::string& docId)>;
    using TimerScheduler = std::function<void(uint32_t delayMs, std::function<void()> onTimeout)>;
    using TimerCanceller = std::function<void()>;

    explicit Autosave(SaveCallback saveCb,
                     uint32_t delayMs = 500,
                     TimerScheduler timerScheduler = nullptr);
    ~Autosave();

    Autosave(const Autosave&) = delete;
    Autosave& operator=(const Autosave&) = delete;

    Autosave(Autosave&&) = delete;
    Autosave& operator=(Autosave&&) = delete;

    void markDirty(const std::string& docId);
    void retryLater(const std::string& docId);
    void markClean(const std::string& docId);
    [[nodiscard]] bool isPending(const std::string& docId) const;
    [[nodiscard]] bool hasPending() const noexcept { return !pendingDocIds_.empty(); }

    void flushNow();
    void setTimerScheduler(TimerScheduler scheduler, TimerCanceller canceller);
    [[nodiscard]] uint32_t delayMs() const noexcept { return delayMs_; }

private:
    void triggerTimer(uint32_t delayMs);
    void cancelTimer();

    SaveCallback saveCb_;
    uint32_t delayMs_{2000};
    TimerScheduler scheduler_{nullptr};
    TimerCanceller canceller_{nullptr};
    std::unordered_set<std::string> pendingDocIds_;
    std::chrono::steady_clock::time_point firstPendingAt_{};
    bool timerRunning_{false};
};

} // namespace notepadx

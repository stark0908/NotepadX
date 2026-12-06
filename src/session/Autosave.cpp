#include "session/Autosave.h"

#include <algorithm>

namespace notepadx {
namespace {
constexpr uint32_t kMaximumCheckpointDelayMs = 5000;
}

Autosave::Autosave(SaveCallback saveCb, uint32_t delayMs, TimerScheduler timerScheduler)
    : saveCb_(std::move(saveCb)),
      delayMs_(delayMs),
      scheduler_(std::move(timerScheduler)) {
}

Autosave::~Autosave() {
    cancelTimer();
}

void Autosave::setTimerScheduler(TimerScheduler scheduler, TimerCanceller canceller) {
    cancelTimer();
    scheduler_ = std::move(scheduler);
    canceller_ = std::move(canceller);
}

void Autosave::markDirty(const std::string& docId) {
    if (docId.empty()) {
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    if (pendingDocIds_.empty()) {
        firstPendingAt_ = now;
    }
    pendingDocIds_.insert(docId);
    using std::chrono::milliseconds;
    const auto maximum = milliseconds(std::max(delayMs_, kMaximumCheckpointDelayMs));
    const auto remaining = std::chrono::ceil<milliseconds>(firstPendingAt_ + maximum - now);
    triggerTimer(static_cast<uint32_t>(std::clamp(remaining, milliseconds(0), milliseconds(delayMs_)).count()));
}

void Autosave::markClean(const std::string& docId) {
    pendingDocIds_.erase(docId);
    if (pendingDocIds_.empty()) {
        cancelTimer();
    }
}

void Autosave::retryLater(const std::string& docId) {
    pendingDocIds_.insert(docId);
    if (!timerRunning_) {
        firstPendingAt_ = std::chrono::steady_clock::now();
        triggerTimer(std::max(delayMs_, kMaximumCheckpointDelayMs));
    }
}

bool Autosave::isPending(const std::string& docId) const {
    return pendingDocIds_.contains(docId);
}

void Autosave::triggerTimer(uint32_t delayMs) {
    if (scheduler_) {
        timerRunning_ = true;
        scheduler_(delayMs, [this]() {
            timerRunning_ = false;
            flushNow();
        });
    }
}

void Autosave::cancelTimer() {
    if (timerRunning_ && canceller_) {
        canceller_();
    }
    timerRunning_ = false;
}

void Autosave::flushNow() {
    cancelTimer();
    if (pendingDocIds_.empty() || !saveCb_) {
        return;
    }

    auto copy = std::move(pendingDocIds_);
    pendingDocIds_.clear();

    for (const auto& docId : copy) {
        if (!saveCb_(docId)) {
            pendingDocIds_.insert(docId);
        }
    }
    if (hasPending()) {
        firstPendingAt_ = std::chrono::steady_clock::now();
        triggerTimer(std::max(delayMs_, kMaximumCheckpointDelayMs));
    }
}

} // namespace notepadx

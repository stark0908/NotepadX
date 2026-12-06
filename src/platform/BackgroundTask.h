#pragma once

#include <glib.h>

#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <unordered_set>
#include <utility>

namespace notepadx {

class GtkDispatcher {
public:
    void post(std::function<void()> callback) {
        std::lock_guard lock(mutex_);
        if (!active_) {
            return;
        }
        struct Dispatch {
            GtkDispatcher* dispatcher;
            std::function<void()> callback;
            guint id{0};
        };
        auto* task = new Dispatch{this, std::move(callback)};
        task->id = g_idle_add_full(G_PRIORITY_DEFAULT, +[](gpointer data) -> gboolean {
            auto* task = static_cast<Dispatch*>(data);
            {
                std::lock_guard lock(task->dispatcher->mutex_);
                task->dispatcher->sources_.erase(task->id);
            }
            task->callback();
            return G_SOURCE_REMOVE;
        }, task, +[](gpointer data) { delete static_cast<Dispatch*>(data); });
        sources_.insert(task->id);
    }

    void stop() {
        std::lock_guard lock(mutex_);
        active_ = false;
        for (const auto id : sources_) {
            g_source_remove(id);
        }
        sources_.clear();
    }

    ~GtkDispatcher() { stop(); }

private:
    std::mutex mutex_;
    std::unordered_set<guint> sources_;
    bool active_{true};
};

class LatestBackgroundTask {
public:
    using Task = std::function<void(std::stop_token)>;

    void submit(Task task) {
        const std::lock_guard lock(mutex_);
        active_.request_stop();
        pending_ = std::move(task);
        if (!worker_.joinable()) {
            worker_ = std::jthread([this](std::stop_token stop) { run(stop); });
        }
        condition_.notify_one();
    }

    void cancel() {
        const std::lock_guard lock(mutex_);
        active_.request_stop();
        pending_ = {};
    }

    ~LatestBackgroundTask() { cancel(); }

private:
    void run(std::stop_token stop) {
        std::unique_lock lock(mutex_);
        while (!stop.stop_requested()) {
            condition_.wait(lock, stop, [this] { return static_cast<bool>(pending_); });
            if (stop.stop_requested()) {
                return;
            }
            auto task = std::exchange(pending_, {});
            active_ = std::stop_source{};
            auto cancellation = active_.get_token();
            lock.unlock();
            task(cancellation);
            lock.lock();
        }
    }

    std::mutex mutex_;
    std::condition_variable_any condition_;
    Task pending_;
    std::stop_source active_;
    std::jthread worker_;
};

class SerialBackgroundQueue {
public:
    using Task = std::function<void()>;

    void submit(Task task) {
        const std::lock_guard lock(mutex_);
        tasks_.push_back(std::move(task));
        if (!worker_.joinable()) {
            worker_ = std::jthread([this](std::stop_token stop) { run(stop); });
        }
        condition_.notify_one();
    }

private:
    void run(std::stop_token stop) {
        std::unique_lock lock(mutex_);
        while (!stop.stop_requested()) {
            condition_.wait(lock, stop, [this] { return !tasks_.empty(); });
            if (stop.stop_requested()) {
                return;
            }
            auto task = std::move(tasks_.front());
            tasks_.pop_front();
            lock.unlock();
            task();
            lock.lock();
        }
    }

    std::mutex mutex_;
    std::condition_variable_any condition_;
    std::deque<Task> tasks_;
    std::jthread worker_;
};

} // namespace notepadx

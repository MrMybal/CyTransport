#pragma once

/// The task queue behind a backend's dispatch thread, shared by the Loopback and TLS backends.
/// Header-only on purpose: each backend library compiles its own copy, so linking both into one
/// program needs no extra library and cannot produce duplicate symbols.

#include <CyTransport/Types.hpp>

#include "Insight.hpp"

#include <array>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <utility>

namespace cytransport::detail {

/// Scheduling classes of the dispatch thread, most urgent first. Control carries connection and
/// session events; the other lanes mirror StreamPriority.
enum class Lane : std::uint8_t { Control = 0, Realtime, High, Normal, Background };

inline constexpr std::size_t kLaneCount = 5;

[[nodiscard]] constexpr Lane laneFor(StreamPriority priority) noexcept {
    switch (priority) {
    case StreamPriority::Realtime:
        return Lane::Realtime;
    case StreamPriority::High:
        return Lane::High;
    case StreamPriority::Normal:
        return Lane::Normal;
    case StreamPriority::Background:
        return Lane::Background;
    }
    return Lane::Normal;
}

/// Every callback of a backend runs as a task of this queue, which is what serializes them.
///
/// Strict priority between lanes, FIFO inside a lane. The queue is shared (std::shared_ptr) by the
/// backend, its sessions, its streams and the dispatch thread itself, so it outlives all of them.
class DispatchQueue {
public:
    using Task = std::function<void()>;

    /// Enqueues a task. Thread-safe. Returns false, dropping the task, once run() has returned.
    bool post(Lane lane, Task task) {
        {
            std::lock_guard lock(mutex_);
            if (finished_) {
                return false; // `task` is destroyed after the lock is released
            }
            lanes_[static_cast<std::size_t>(lane)].push_back(std::move(task));
        }
        wake_.notify_one();
        return true;
    }

    /// Body of the dispatch thread: runs tasks until a stop was requested and the queue is empty.
    /// Tasks posted while draining, including by the tasks themselves, are still run.
    void run() {
        CYT_INSIGHT_THREAD_NAME("CyTransport/Dispatch");
        for (;;) {
            Task task;
            {
                std::unique_lock lock(mutex_);
                std::deque<Task> *ready = nullptr;
                wake_.wait(lock, [&] {
                    for (auto &lane : lanes_) {
                        if (!lane.empty()) {
                            ready = &lane;
                            return true;
                        }
                    }
                    return stopRequested_;
                });
                if (ready == nullptr) {
                    finished_ = true;
                    return;
                }
                task = std::move(ready->front());
                ready->pop_front();
            }
            // Run, then destroy the task and whatever it captured, without holding the lock.
            CYT_INSIGHT_SCOPE("Dispatch/Callback");
            task();
        }
    }

    /// Asks run() to return once the queue is empty. Thread-safe, idempotent.
    void requestStop() {
        {
            std::lock_guard lock(mutex_);
            stopRequested_ = true;
        }
        wake_.notify_all();
    }

private:
    std::mutex mutex_;
    std::condition_variable wake_;
    std::array<std::deque<Task>, kLaneCount> lanes_;
    bool stopRequested_{false};
    bool finished_{false};
};

} // namespace cytransport::detail

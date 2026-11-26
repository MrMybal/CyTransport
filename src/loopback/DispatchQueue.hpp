#pragma once

#include <CyTransport/Types.hpp>

#include <array>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>

namespace cytransport::loopback::detail {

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

/// The task queue behind a backend's dispatch thread. Every callback of the backend runs as a task
/// of this queue, which is what serializes them.
///
/// Strict priority between lanes, FIFO inside a lane. The queue is shared (std::shared_ptr) by the
/// backend, its sessions, its streams and the dispatch thread itself, so it outlives all of them.
class DispatchQueue {
public:
    using Task = std::function<void()>;

    /// Enqueues a task. Thread-safe. Returns false, dropping the task, once run() has returned.
    bool post(Lane lane, Task task);

    /// Body of the dispatch thread: runs tasks until a stop was requested and the queue is empty.
    /// Tasks posted while draining, including by the tasks themselves, are still run.
    void run();

    /// Asks run() to return once the queue is empty. Thread-safe, idempotent.
    void requestStop();

private:
    std::mutex mutex_;
    std::condition_variable wake_;
    std::array<std::deque<Task>, kLaneCount> lanes_;
    bool stopRequested_{false};
    bool finished_{false};
};

} // namespace cytransport::loopback::detail

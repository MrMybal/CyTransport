#include "DispatchQueue.hpp"

#include <utility>

namespace cytransport::loopback::detail {

bool DispatchQueue::post(Lane lane, Task task) {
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

void DispatchQueue::run() {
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
        task();
    }
}

void DispatchQueue::requestStop() {
    {
        std::lock_guard lock(mutex_);
        stopRequested_ = true;
    }
    wake_.notify_all();
}

} // namespace cytransport::loopback::detail

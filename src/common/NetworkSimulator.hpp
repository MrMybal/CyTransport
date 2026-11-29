#pragma once

/// The network condition simulator shared by the Loopback and UDP backends (NetworkSim.hpp).
/// Header-only for the same reason as DispatchQueue.hpp: each backend library compiles its own
/// copy, so linking both into one program cannot produce duplicate symbols.

#include <CyTransport/NetworkSim.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>

namespace cytransport::detail {

/// Decides the fate of each packet a backend sends. Thread-safe.
class NetworkSimulator {
public:
    using Clock = std::chrono::steady_clock;

    /// Packets that would wait longer than this behind the bandwidth cap are dropped.
    static constexpr Clock::duration kMaxQueueDelay = std::chrono::seconds{1};

    /// Outcome of planDatagram(): `copies` deliveries (0 = lost, 2 = duplicated) at the given times.
    struct Plan {
        std::size_t copies{1};
        std::array<Clock::time_point, 2> at{};
    };

    explicit NetworkSimulator(const NetworkSimConfig &config = {}) { configure(config); }

    /// Applies a new configuration. Out-of-range values are clamped. Re-seeds the generator.
    void configure(const NetworkSimConfig &config) {
        NetworkSimConfig clean = config;
        const auto clamp01 = [](double value) {
            return std::isfinite(value) ? std::clamp(value, 0.0, 1.0) : 0.0;
        };
        const auto positive = [](double value) { return std::isfinite(value) && value > 0.0 ? value : 0.0; };
        clean.latencyMs = positive(clean.latencyMs);
        clean.jitterMs = positive(clean.jitterMs);
        clean.packetLossRatio = clamp01(clean.packetLossRatio);
        clean.duplicateRatio = clamp01(clean.duplicateRatio);
        clean.reorderRatio = clamp01(clean.reorderRatio);
        std::lock_guard lock(mutex_);
        config_ = clean;
        rng_ = clean.seed;
        active_.store(clean.isActive(), std::memory_order_release);
    }

    [[nodiscard]] NetworkSimConfig config() const {
        std::lock_guard lock(mutex_);
        return config_;
    }

    /// The fast path: false when nothing is simulated.
    [[nodiscard]] bool active() const noexcept { return active_.load(std::memory_order_relaxed); }

    /// Fate of one unreliable packet of `bytes` bytes handed to the link at `now`.
    [[nodiscard]] Plan planDatagram(std::size_t bytes, Clock::time_point now) {
        std::lock_guard lock(mutex_);
        Plan plan;
        plan.at[0] = now;
        if (!config_.isActive()) {
            return plan;
        }
        if (chance(config_.packetLossRatio)) {
            plan.copies = 0;
            return plan;
        }
        Clock::time_point departure = now;
        if (!serialize(bytes, now, true, departure)) {
            plan.copies = 0;
            return plan;
        }
        Clock::time_point at = departure + millis(config_.latencyMs) + jitter(departure);
        if (chance(config_.reorderRatio)) {
            // Held back, and outside the FIFO order: later packets overtake it.
            at += millis(5.0 + 15.0 * uniform() + 2.0 * config_.jitterMs * uniform());
        } else {
            at = std::max(at, lastDelivery_);
            lastDelivery_ = at;
        }
        plan.at[0] = at;
        if (chance(config_.duplicateRatio)) {
            plan.copies = 2;
            plan.at[1] = at + millis(std::max(config_.jitterMs, 1.0) * uniform());
        }
        return plan;
    }

    /// Arrival time of `bytes` bytes of a reliable stream written at `now`, for a backend without
    /// packets (Loopback). Never earlier than `notBefore`, which keeps a stream in order. Each
    /// simulated loss of one of the `mtu`-sized packets the write would take adds a retransmission
    /// timeout.
    [[nodiscard]] Clock::time_point planReliable(std::size_t bytes, Clock::time_point now,
                                                 Clock::time_point notBefore, std::size_t mtu = 1200) {
        std::lock_guard lock(mutex_);
        if (!config_.isActive()) {
            return std::max(now, notBefore);
        }
        Clock::time_point departure = now;
        (void)serialize(bytes, now, false, departure);
        const std::size_t packets = std::max<std::size_t>(1, (bytes + mtu - 1) / mtu);
        const double rtoMs = std::max(2.0 * config_.latencyMs + 4.0 * config_.jitterMs, 10.0);
        double worstPenaltyMs = 0.0;
        if (config_.packetLossRatio > 0.0) {
            for (std::size_t i = 0; i < packets; ++i) {
                double penalty = 0.0;
                for (int attempt = 0; attempt < 16 && chance(config_.packetLossRatio); ++attempt) {
                    penalty += rtoMs * static_cast<double>(1 << std::min(attempt, 4));
                }
                worstPenaltyMs = std::max(worstPenaltyMs, penalty);
            }
        }
        const Clock::time_point at =
            departure + millis(config_.latencyMs + worstPenaltyMs) + jitter(departure);
        return std::max(at, notBefore);
    }

private:
    [[nodiscard]] static Clock::duration millis(double value) noexcept {
        return std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double, std::milli>(value));
    }

    /// splitmix64: small, fast and good enough to drive a test.
    [[nodiscard]] std::uint64_t next() noexcept {
        rng_ += 0x9e3779b97f4a7c15ULL;
        std::uint64_t z = rng_;
        z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
        z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
        return z ^ (z >> 31);
    }

    /// Uniform in [0, 1).
    [[nodiscard]] double uniform() noexcept {
        return static_cast<double>(next() >> 11) * (1.0 / 9007199254740992.0);
    }

    [[nodiscard]] bool chance(double probability) noexcept {
        return probability > 0.0 && uniform() < probability;
    }

    /// Delay variation, never taking the arrival before the departure.
    [[nodiscard]] Clock::duration jitter(Clock::time_point /*departure*/) noexcept {
        if (config_.jitterMs <= 0.0) {
            return Clock::duration::zero();
        }
        const double offset = (2.0 * uniform() - 1.0) * config_.jitterMs;
        return millis(std::max(offset, -config_.latencyMs));
    }

    /// Queues `bytes` behind the bandwidth cap. False when the packet must be dropped instead.
    [[nodiscard]] bool serialize(std::size_t bytes, Clock::time_point now, bool droppable,
                                 Clock::time_point &departure) noexcept {
        if (config_.bandwidthLimitBps == 0) {
            departure = now;
            return true;
        }
        const Clock::time_point start = std::max(now, linkFreeAt_);
        if (droppable && start - now > kMaxQueueDelay) {
            return false;
        }
        const double seconds =
            static_cast<double>(bytes) * 8.0 / static_cast<double>(config_.bandwidthLimitBps);
        linkFreeAt_ = start + millis(seconds * 1000.0);
        departure = linkFreeAt_;
        return true;
    }

    mutable std::mutex mutex_;
    NetworkSimConfig config_{};
    std::uint64_t rng_{0};
    Clock::time_point lastDelivery_{};
    Clock::time_point linkFreeAt_{};
    std::atomic<bool> active_{false};
};

/// Runs tasks at given times on a thread of its own, started on first use. Tasks with the same time
/// run in the order they were scheduled. Used by the Loopback backend, which has no I/O thread;
/// tasks must not run user code, block, or throw.
class DelayLine {
public:
    using Clock = std::chrono::steady_clock;
    using Task = std::function<void()>;

    DelayLine() = default;
    ~DelayLine() { stop(); }
    DelayLine(const DelayLine &) = delete;
    DelayLine &operator=(const DelayLine &) = delete;

    /// Schedules `task` at `at`. Returns false, dropping it, once stop() was called.
    bool schedule(Clock::time_point at, Task task) {
        {
            std::lock_guard lock(state_->mutex);
            if (state_->stopped) {
                return false; // `task` is destroyed after the lock is released
            }
            state_->tasks.emplace(at, std::move(task));
            if (!thread_.joinable()) {
                // The thread co-owns the state, so it may outlive this object if it has to detach.
                thread_ = std::thread([state = state_] { run(*state); });
            }
        }
        state_->wake.notify_one();
        return true;
    }

    /// Drops the pending tasks and stops the thread. Idempotent.
    void stop() {
        std::multimap<Clock::time_point, Task> dropped;
        std::thread worker;
        {
            std::lock_guard lock(state_->mutex);
            state_->stopped = true;
            dropped.swap(state_->tasks);
            worker = std::move(thread_);
        }
        state_->wake.notify_all();
        if (worker.joinable()) {
            if (worker.get_id() == std::this_thread::get_id()) {
                worker.detach(); // the last owner went away inside a task
            } else {
                worker.join();
            }
        }
    }

private:
    struct State {
        std::mutex mutex;
        std::condition_variable wake;
        std::multimap<Clock::time_point, Task> tasks;
        bool stopped{false};
    };

    static void run(State &state) {
        std::unique_lock lock(state.mutex);
        while (!state.stopped) {
            if (state.tasks.empty()) {
                state.wake.wait(lock);
                continue;
            }
            const auto first = state.tasks.begin();
            if (first->first > Clock::now()) {
                state.wake.wait_until(lock, first->first);
                continue;
            }
            Task task = std::move(first->second);
            state.tasks.erase(first);
            lock.unlock();
            task();
            task = nullptr; // whatever it captured is released outside the lock
            lock.lock();
        }
    }

    const std::shared_ptr<State> state_ = std::make_shared<State>();
    std::thread thread_; // guarded by state_->mutex
};

} // namespace cytransport::detail

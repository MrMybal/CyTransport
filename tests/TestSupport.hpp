#pragma once

/// A minimal test harness, so that the tests need nothing beyond the standard library.
///
///   CYT_TEST(name) { ... }   defines and registers a test case
///   CYT_CHECK(expr)          records a failure and continues; safe on any thread
///   CYT_REQUIRE(expr)        records a failure and abandons the test; main test thread only

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <vector>

namespace cytest {

struct TestCase {
    const char *name;
    void (*run)();
};

inline std::vector<TestCase> &registry() {
    static std::vector<TestCase> cases;
    return cases;
}

inline std::atomic<int> &failureCount() {
    static std::atomic<int> count{0};
    return count;
}

struct Registrar {
    Registrar(const char *name, void (*run)()) { registry().push_back({name, run}); }
};

/// Thrown by CYT_REQUIRE to leave the current test.
struct AbortTest {};

inline void reportFailure(const char *file, int line, const char *expression) {
    failureCount().fetch_add(1);
    std::fprintf(stderr, "    FAILED %s:%d: %s\n", file, line, expression);
}

/// Shared state between a test and the callbacks that run on backend threads: mutate it with
/// update(), wait for a condition on it with waitFor().
class Monitor {
public:
    template <class Fn>
    void update(Fn &&fn) {
        {
            std::lock_guard lock(mutex_);
            fn();
        }
        changed_.notify_all();
    }

    /// Waits until `predicate` holds. Returns false on timeout.
    template <class Predicate>
    [[nodiscard]] bool waitFor(Predicate &&predicate,
                               std::chrono::milliseconds timeout = std::chrono::seconds{10}) {
        std::unique_lock lock(mutex_);
        return changed_.wait_for(lock, timeout, predicate);
    }

    template <class Fn>
    [[nodiscard]] auto read(Fn &&fn) {
        std::lock_guard lock(mutex_);
        return fn();
    }

private:
    std::mutex mutex_;
    std::condition_variable changed_;
};

} // namespace cytest

#define CYT_TEST(name)                                                                                       \
    static void name();                                                                                      \
    static const ::cytest::Registrar cytest_registrar_##name{#name, &name};                                  \
    static void name()

#define CYT_CHECK(expression)                                                                                \
    do {                                                                                                     \
        if (!(expression)) {                                                                                 \
            ::cytest::reportFailure(__FILE__, __LINE__, #expression);                                        \
        }                                                                                                    \
    } while (false)

#define CYT_REQUIRE(expression)                                                                              \
    do {                                                                                                     \
        if (!(expression)) {                                                                                 \
            ::cytest::reportFailure(__FILE__, __LINE__, #expression);                                        \
            throw ::cytest::AbortTest{};                                                                     \
        }                                                                                                    \
    } while (false)

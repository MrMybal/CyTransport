#include "TestSupport.hpp"

#include <cstdio>
#include <cstring>

/// Runs every registered test, or only those whose name contains argv[1].
int main(int argc, char **argv) {
    const char *filter = argc > 1 ? argv[1] : nullptr;
    int ran = 0;
    int failedTests = 0;

    for (const cytest::TestCase &test : cytest::registry()) {
        if (filter != nullptr && std::strstr(test.name, filter) == nullptr) {
            continue;
        }
        std::printf("[ RUN  ] %s\n", test.name);
        std::fflush(stdout);
        const int failuresBefore = cytest::failureCount().load();
        try {
            test.run();
        } catch (const cytest::AbortTest &) {
            // already reported by CYT_REQUIRE
        }
        const bool passed = cytest::failureCount().load() == failuresBefore;
        std::printf("[ %s ] %s\n", passed ? " OK " : "FAIL", test.name);
        std::fflush(stdout);
        ++ran;
        failedTests += passed ? 0 : 1;
    }

    std::printf("%d test(s) run, %d failed\n", ran, failedTests);
    if (ran == 0) {
        std::fprintf(stderr, "no test matched\n");
        return 1;
    }
    return failedTests == 0 ? 0 : 1;
}

#include <doctest.h>

#include "ConsoleFlushDedup.hpp"

#include <string>

// A script that console.logs the same string every property tick (a common
// way to eyeball a per-frame value while writing a script) would otherwise
// put ~30 identical lines a second into the journal forever. These pin the
// dedup decision in isolation, with no QJSEngine involved.
TEST_SUITE("ConsoleFlushDedup") {
    using wek::qml_helper::ConsoleFlushDedup;

    TEST_CASE("first occurrence of a message logs") {
        ConsoleFlushDedup dedup;
        auto              decision = dedup.recordAndDecide("hello", 0);
        CHECK(decision.shouldLog);
        CHECK(decision.repeatedCount == 0);
    }

    TEST_CASE("a repeat within the window is suppressed") {
        ConsoleFlushDedup dedup;
        dedup.recordAndDecide("hello", 0);
        auto decision = dedup.recordAndDecide("hello", 1);
        CHECK_FALSE(decision.shouldLog);
    }

    TEST_CASE("a repeat after the window logs again with the suppressed count") {
        ConsoleFlushDedup dedup;
        dedup.recordAndDecide("hello", 0); // tick 0: logs
        dedup.recordAndDecide("hello", 1); // suppressed, count -> 1
        dedup.recordAndDecide("hello", 2); // suppressed, count -> 2
        auto decision = dedup.recordAndDecide("hello", ConsoleFlushDedup::kWindowTicks);
        CHECK(decision.shouldLog);
        CHECK(decision.repeatedCount == 2);
    }

    TEST_CASE("distinct messages are tracked independently") {
        ConsoleFlushDedup dedup;
        dedup.recordAndDecide("foo", 0);
        auto decision = dedup.recordAndDecide("bar", 1); // different text, same window
        CHECK(decision.shouldLog);
        CHECK(decision.repeatedCount == 0);
    }

    TEST_CASE("the suppressed count resets after being reported") {
        ConsoleFlushDedup dedup;
        dedup.recordAndDecide("hello", 0);
        dedup.recordAndDecide("hello", 1); // suppressed, count -> 1
        auto reported = dedup.recordAndDecide("hello", ConsoleFlushDedup::kWindowTicks);
        CHECK(reported.shouldLog);
        CHECK(reported.repeatedCount == 1);

        // Immediately re-suppressed at the same tick: the count should have
        // started over at 0, not kept accumulating from the previous window.
        auto decision = dedup.recordAndDecide("hello", ConsoleFlushDedup::kWindowTicks);
        CHECK_FALSE(decision.shouldLog);
        auto reportedAgain = dedup.recordAndDecide("hello", ConsoleFlushDedup::kWindowTicks * 2);
        CHECK(reportedAgain.shouldLog);
        CHECK(reportedAgain.repeatedCount == 1);
    }
    TEST_CASE("the map stays bounded when every message is distinct") {
        ConsoleFlushDedup dedup;
        for (size_t i = 0; i < ConsoleFlushDedup::kMaxEntries * 3; ++i) {
            dedup.recordAndDecide("t=" + std::to_string(i), static_cast<int64_t>(i));
            REQUIRE(dedup.size() <= ConsoleFlushDedup::kMaxEntries);
        }
    }

    TEST_CASE("the map stays bounded when every message lands in one tick") {
        ConsoleFlushDedup dedup;
        for (size_t i = 0; i < ConsoleFlushDedup::kMaxEntries * 3; ++i) {
            dedup.recordAndDecide("m" + std::to_string(i), 0);
            REQUIRE(dedup.size() <= ConsoleFlushDedup::kMaxEntries);
        }
    }

    TEST_CASE("a pending repeat count survives unrelated inserts below the cap") {
        ConsoleFlushDedup dedup;
        dedup.recordAndDecide("hello", 0);
        dedup.recordAndDecide("hello", 1); // suppressed, count -> 1
        for (int i = 0; i < 10; ++i) dedup.recordAndDecide("other" + std::to_string(i), 2);
        auto decision = dedup.recordAndDecide("hello", ConsoleFlushDedup::kWindowTicks);
        CHECK(decision.shouldLog);
        CHECK(decision.repeatedCount == 1);
    }

    TEST_CASE("a message forgotten at overflow logs again as fresh") {
        ConsoleFlushDedup dedup;
        dedup.recordAndDecide("first", 0);
        for (size_t i = 0; i < ConsoleFlushDedup::kMaxEntries * 2; ++i)
            dedup.recordAndDecide("m" + std::to_string(i), 1);
        auto decision = dedup.recordAndDecide("first", 2);
        CHECK(decision.shouldLog);
        CHECK(decision.repeatedCount == 0);
    }

    TEST_CASE("mirrored objects with offset tick counters do not defeat suppression") {
        // Two SceneObjects share the map; one started well over a window
        // later than the other, so their counters differ by more than the
        // window. The message must still log only once per window.
        ConsoleFlushDedup dedup;
        const int64_t     offset = ConsoleFlushDedup::kWindowTicks * 2;
        int               logged = 0;
        for (int64_t t = 1000; t < 1000 + 100; ++t) {
            if (dedup.recordAndDecide("hello", t).shouldLog) ++logged;
            if (dedup.recordAndDecide("hello", t - offset).shouldLog) ++logged;
        }
        CHECK(logged == 1);
    }

    TEST_CASE("expired entries are pruned at overflow, live pending counts kept") {
        using D = ConsoleFlushDedup;
        D             dedup;
        const int64_t t0 = 1000;
        // Old entries, all past their window by the overflow tick.
        for (size_t i = 0; i < D::kMaxEntries - 1; ++i)
            dedup.recordAndDecide("old" + std::to_string(i), t0 - D::kWindowTicks);
        dedup.recordAndDecide("pending", t0 + 1);
        dedup.recordAndDecide("pending", t0 + 2); // suppressed, count -> 1
        REQUIRE(dedup.size() == D::kMaxEntries);

        // Overflow: old entries sit exactly kWindowTicks back and are pruned;
        // "pending" is inside its window and must survive.
        dedup.recordAndDecide("new", t0);
        CHECK(dedup.size() == 2);

        auto decision = dedup.recordAndDecide("pending", t0 + 1 + D::kWindowTicks);
        CHECK(decision.shouldLog);
        CHECK(decision.repeatedCount == 1);
    }

    TEST_CASE("an entry one tick short of its window is kept at overflow") {
        using D = ConsoleFlushDedup;
        D             dedup;
        const int64_t t0 = 1000;
        for (size_t i = 0; i < D::kMaxEntries - 1; ++i)
            dedup.recordAndDecide("old" + std::to_string(i), t0 - D::kWindowTicks);
        dedup.recordAndDecide("edge", t0 - D::kWindowTicks + 1);
        dedup.recordAndDecide("new", t0);
        CHECK(dedup.size() == 2); // "edge" and "new"
        CHECK_FALSE(dedup.recordAndDecide("edge", t0).shouldLog);
    }
}

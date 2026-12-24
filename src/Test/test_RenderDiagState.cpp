#include <doctest.h>

#include "VulkanRender/RenderDiagState.hpp"

using namespace wallpaper::vulkan;

TEST_SUITE("RenderDiagState") {
    TEST_CASE("two counter sets do not share state") {
        PassDiagCounters a, b;
        a.cache_hits++;
        a.cache_misses += 2;
        a.invisible_skips += 3;
        a.exec_pass = 4;
        CHECK(b.cache_hits == 0);
        CHECK(b.cache_misses == 0);
        CHECK(b.invisible_skips == 0);
        CHECK(b.exec_pass == 0);
        CHECK(b.exec_frame == 0);
        a.resetWindow();
        CHECK(a.cache_hits == 0);
        CHECK(a.cache_misses == 0);
        CHECK(a.invisible_skips == 0);
    }

    TEST_CASE("resetWindow keeps the exec trace position") {
        PassDiagCounters c;
        c.exec_pass  = 5;
        c.exec_frame = 2;
        c.cache_hits = 9;
        c.resetWindow();
        CHECK(c.exec_pass == 5);
        CHECK(c.exec_frame == 2);
    }

    TEST_CASE("counter sets add into a window total") {
        PassDiagCounters a, b, total;
        a.cache_hits      = 2;
        a.cache_misses    = 3;
        b.cache_hits      = 5;
        b.cache_misses    = 4;
        b.invisible_skips = 1;
        total += a;
        total += b;
        CHECK(total.cache_hits == 7);
        CHECK(total.cache_misses == 7);
        CHECK(total.invisible_skips == 1);
    }

    TEST_CASE("frame time windows accumulate independently") {
        FrameTimeWindow a, b;
        a.add(10.0);
        a.add(30.0);
        CHECK(a.avg() == doctest::Approx(20.0));
        CHECK(a.max_ms == doctest::Approx(30.0));
        CHECK(b.count == 0);
        CHECK(b.avg() == 0.0);
        a.reset();
        CHECK(a.count == 0);
        CHECK(a.max_ms == 0.0);
    }

    TEST_CASE("first-frame dump fires once per instance and again after reset") {
        FirstFrameDump a, b;
        CHECK(a.takeDump());
        CHECK_FALSE(a.takeDump());
        CHECK(b.takeDump());
        a.frame = 7;
        a.reset();
        CHECK(a.frame == 0);
        CHECK(a.takeDump());
    }
}

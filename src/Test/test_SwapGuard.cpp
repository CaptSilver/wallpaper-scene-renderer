#include <doctest.h>

#include <atomic>
#include <chrono>
#include <future>
#include <memory>
#include <thread>

#include "Utils/SwapGuard.hpp"

using wallpaper::SwapGuard;

namespace
{
struct Probe {
    explicit Probe(std::atomic<int>& live): live(live) { ++live; }
    ~Probe() { --live; }
    std::atomic<int>& live;
    int               value { 7 };
};
struct Initable {
    bool ready;
    bool inited() const { return ready; }
};
} // namespace

TEST_SUITE("SwapGuard") {
    TEST_CASE("needsFreshInit builds only when nothing initialised is held") {
        SwapGuard<Initable> empty;
        CHECK(wallpaper::needsFreshInit(empty));
        SwapGuard<Initable> failed(std::make_unique<Initable>(Initable { false }));
        CHECK(wallpaper::needsFreshInit(failed));
        SwapGuard<Initable> working(std::make_unique<Initable>(Initable { true }));
        CHECK_FALSE(wallpaper::needsFreshInit(working));
    }

    TEST_CASE("with on an empty guard skips the callback") {
        SwapGuard<int> g;
        bool           called = false;
        CHECK_FALSE(g.with([&](int&) {
            called = true;
        }));
        CHECK_FALSE(called);
        CHECK_FALSE(static_cast<bool>(g));
    }

    TEST_CASE("holdsMatching is false when empty and follows the predicate otherwise") {
        SwapGuard<int> empty;
        CHECK_FALSE(empty.holdsMatching([](int&) {
            return true;
        }));
        SwapGuard<int> g(std::make_unique<int>(5));
        CHECK(g.holdsMatching([](int& v) {
            return v == 5;
        }));
        CHECK_FALSE(g.holdsMatching([](int& v) {
            return v == 6;
        }));
    }

    TEST_CASE("with runs the callback on the held object") {
        SwapGuard<int> g(std::make_unique<int>(41));
        int            seen = 0;
        CHECK(g.with([&](int& v) {
            seen = v + 1;
        }));
        CHECK(seen == 42);
        CHECK(*g == 41);
    }

    TEST_CASE("replace runs retire on the old object, then destroys it") {
        std::atomic<int> live { 0 };
        SwapGuard<Probe> g(std::make_unique<Probe>(live));
        int              retired = 0;
        g.replace(std::make_unique<Probe>(live), [&](Probe& old) {
            retired = old.value;
        });
        CHECK(retired == 7);
        CHECK(live == 1);
        g.replace(nullptr);
        CHECK(live == 0);
    }

    TEST_CASE("replace on an empty guard installs the object without retiring") {
        std::atomic<int> live { 0 };
        SwapGuard<Probe> g;
        int              retired = 0;
        g.replace(std::make_unique<Probe>(live), [&](Probe&) {
            ++retired;
        });
        CHECK(retired == 0);
        CHECK(static_cast<bool>(g));
        CHECK(live == 1);
    }

    TEST_CASE("replace waits for a callback in flight before destroying the object") {
        std::atomic<int> live { 0 };
        SwapGuard<Probe> g(std::make_unique<Probe>(live));

        std::promise<void> writer_started;
        std::promise<void> retired;
        auto               retired_f = retired.get_future();
        std::atomic<int>   live_in_callback { -1 };
        std::future_status retired_status = std::future_status::ready;
        std::thread        writer;

        g.with([&](Probe&) {
            writer = std::thread([&] {
                auto next = std::make_unique<Probe>(live);
                writer_started.set_value();
                g.replace(std::move(next), [&](Probe&) {
                    retired.set_value();
                });
            });
            writer_started.get_future().wait();
            // The writer is about to call (or is inside) replace(); give it a
            // bounded window to retire the old object. With the lock held it must not.
            retired_status   = retired_f.wait_for(std::chrono::milliseconds(200));
            live_in_callback = live.load();
        });
        writer.join();

        CHECK(retired_status == std::future_status::timeout);
        // The writer built its replacement but the old object was still alive.
        CHECK(live_in_callback == 2);
        CHECK(retired_f.wait_for(std::chrono::seconds(0)) == std::future_status::ready);
        CHECK(live == 1);
    }

    TEST_CASE("a borrower never sees a destroyed object while the owner swaps") {
        std::atomic<int>  live { 0 };
        SwapGuard<Probe>  g(std::make_unique<Probe>(live));
        std::atomic<bool> stop { false };
        std::atomic<int>  bad { 0 };

        std::thread reader([&] {
            while (! stop.load()) {
                g.with([&](Probe& p) {
                    if (p.value != 7 || live.load() < 1) ++bad;
                });
            }
        });
        for (int i = 0; i < 2000; ++i) {
            g.replace(std::make_unique<Probe>(live), [](Probe& old) {
                old.value = -1;
            });
        }
        stop = true;
        reader.join();
        CHECK(bad == 0);
    }
}

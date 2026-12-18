#include <doctest.h>

#include <initializer_list>

#if __has_include(<pulse/def.h>)
#    include "Audio/PulseContextWait.hpp"
#    include "Audio/PulseQueryWait.hpp"

using wallpaper::audio::WaitForContextReady;
using wallpaper::audio::WaitForQueryDone;

namespace
{
// A wait that fails the test instead of hanging when the loop would never end.
constexpr int kMaxWaits = 50;
} // namespace

TEST_SUITE("AudioCapture.WaitForQueryDone") {
    TEST_CASE("an already completed query returns without waiting") {
        bool done  = true;
        int  waits = 0;
        CHECK(WaitForQueryDone(
            done,
            [] {
                return PA_OPERATION_RUNNING;
            },
            [&] {
                REQUIRE(++waits < kMaxWaits);
            }));
        CHECK(waits == 0);
    }

    TEST_CASE("waits until the callback marks the query done") {
        bool done  = false;
        int  waits = 0;
        CHECK(WaitForQueryDone(
            done,
            [] {
                return PA_OPERATION_RUNNING;
            },
            [&] {
                REQUIRE(++waits < kMaxWaits);
                if (waits == 2) done = true;
            }));
        CHECK(waits == 2);
    }

    TEST_CASE("a cancelled operation ends the wait with the query unanswered") {
        // The context died: the operation is cancelled, the callback never runs, and the
        // one wake the state callback gives is all the waiter will get.
        bool                 done      = false;
        pa_operation_state_t state     = PA_OPERATION_RUNNING;
        int                  waits     = 0;
        bool                 completed = WaitForQueryDone(
            done,
            [&] {
                return state;
            },
            [&] {
                state = PA_OPERATION_CANCELLED;
                REQUIRE(++waits < kMaxWaits);
            });
        CHECK_FALSE(completed);
        CHECK(waits == 1);
    }

    TEST_CASE("an operation that is already cancelled or done is not waited on") {
        for (pa_operation_state_t st : { PA_OPERATION_CANCELLED, PA_OPERATION_DONE }) {
            bool done  = false;
            int  waits = 0;
            CHECK_FALSE(WaitForQueryDone(
                done,
                [st] {
                    return st;
                },
                [&] {
                    REQUIRE(++waits < kMaxWaits);
                }));
            CHECK(waits == 0);
        }
    }
}

TEST_SUITE("AudioCapture.WaitForContextReady") {
    TEST_CASE("a context that is already ready is not waited on") {
        int waits = 0;
        CHECK(WaitForContextReady(
            [] {
                return PA_CONTEXT_READY;
            },
            [&] {
                REQUIRE(++waits < kMaxWaits);
            }));
        CHECK(waits == 0);
    }

    TEST_CASE("waits through the connecting states until ready") {
        pa_context_state_t state = PA_CONTEXT_CONNECTING;
        int                waits = 0;
        CHECK(WaitForContextReady(
            [&] {
                return state;
            },
            [&] {
                REQUIRE(++waits < kMaxWaits);
                state = waits == 1 ? PA_CONTEXT_AUTHORIZING : PA_CONTEXT_READY;
            }));
        CHECK(waits == 2);
    }

    TEST_CASE("a context that fails or terminates ends the wait unready") {
        for (pa_context_state_t dead : { PA_CONTEXT_FAILED, PA_CONTEXT_TERMINATED }) {
            pa_context_state_t state = PA_CONTEXT_CONNECTING;
            int                waits = 0;
            CHECK_FALSE(WaitForContextReady(
                [&] {
                    return state;
                },
                [&] {
                    REQUIRE(++waits < kMaxWaits);
                    state = dead;
                }));
            CHECK(waits == 1);
        }
    }
}
#endif

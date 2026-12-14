#include <doctest.h>

#include "BackgroundReleaser.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

// BackgroundReleaser takes the last reference to a torn-down scene off the Qt
// render thread (see BackgroundReleaser.hpp).  These pin what TextureNode
// relies on: the object dies on another thread, the caller does not wait for
// it, nothing is dropped at shutdown, and objects die in hand-over order.
TEST_SUITE("BackgroundReleaser") {
    using wek::qml_helper::BackgroundReleaser;

    struct Probe {
        std::thread::id*   diedOn;
        std::atomic<bool>* dead;
        ~Probe() {
            *diedOn = std::this_thread::get_id();
            dead->store(true);
        }
    };

    template<typename Pred>
    bool waitFor(Pred pred) {
        for (int i = 0; i < 2000 && ! pred(); i++)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        return pred();
    }

    TEST_CASE("the last reference is dropped on the background thread") {
        BackgroundReleaser<Probe> releaser("test:releaser");
        std::thread::id           diedOn;
        std::atomic<bool>         dead { false };
        releaser.release(std::make_shared<Probe>(&diedOn, &dead));
        REQUIRE(waitFor([&] {
            return dead.load();
        }));
        CHECK(diedOn != std::this_thread::get_id());
    }

    TEST_CASE("release does not wait for a slow destructor") {
        struct Slow {
            std::atomic<bool>* done;
            ~Slow() {
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
                done->store(true);
            }
        };
        BackgroundReleaser<Slow> releaser;
        std::atomic<bool>        done { false };
        const auto               t0 = std::chrono::steady_clock::now();
        releaser.release(std::make_shared<Slow>(&done));
        const auto spent = std::chrono::steady_clock::now() - t0;
        CHECK(spent < std::chrono::milliseconds(100));
        CHECK(waitFor([&] {
            return done.load();
        }));
    }

    TEST_CASE("a reference still held elsewhere keeps the object alive") {
        BackgroundReleaser<Probe> releaser;
        std::thread::id           diedOn;
        std::atomic<bool>         dead { false };
        auto                      obj  = std::make_shared<Probe>(&diedOn, &dead);
        auto                      copy = obj;
        releaser.release(std::move(obj));
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        CHECK_FALSE(dead.load());
        copy.reset(); // last reference now dies here, on this thread
        CHECK(dead.load());
        CHECK(diedOn == std::this_thread::get_id());
    }

    TEST_CASE("destruction drains everything handed over, in order") {
        std::mutex       m;
        std::vector<int> order;
        struct Tagged {
            int               tag;
            std::mutex*       m;
            std::vector<int>* order;
            ~Tagged() {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
                std::lock_guard<std::mutex> lock(*m);
                order->push_back(tag);
            }
        };
        {
            BackgroundReleaser<Tagged> releaser;
            for (int i = 0; i < 20; i++) releaser.release(std::make_shared<Tagged>(i, &m, &order));
        } // ~BackgroundReleaser joins only after the queue is empty
        REQUIRE(order.size() == 20);
        for (int i = 0; i < 20; i++) CHECK(order[i] == i);
    }

    TEST_CASE("null is ignored") {
        BackgroundReleaser<Probe> releaser;
        releaser.release(nullptr);
    }

    // A one-shot gate.  Fakes hold it through a shared_ptr so a teardown
    // thread that outlives its test case never touches a dead stack frame.
    struct Latch {
        std::mutex              m;
        std::condition_variable cv;
        bool                    open { false };
        void                    release() {
            {
                std::lock_guard<std::mutex> lock(m);
                open = true;
            }
            cv.notify_all();
        }
        void wait() {
            std::unique_lock<std::mutex> lock(m);
            cv.wait(lock, [this] {
                return open;
            });
        }
    };

    // Opens the latch on scope exit.  Declare it after the releaser so it is
    // destroyed first: the latch opens before the releaser's destructor starts
    // draining, so a failed assertion still lets every blocked destructor finish.
    struct OpenOnExit {
        std::shared_ptr<Latch> latch;
        ~OpenOnExit() { latch->release(); }
    };

    using Flag = std::shared_ptr<std::atomic<bool>>;
    Flag newFlag() { return std::make_shared<std::atomic<bool>>(false); }

    struct Stuck {
        std::shared_ptr<Latch> latch;
        Flag                   finished;
        ~Stuck() {
            latch->wait();
            finished->store(true);
        }
    };

    struct Flagged {
        Flag dead;
        ~Flagged() { dead->store(true); }
    };

    using Opts = BackgroundReleaser<Stuck>::Options;

    TEST_CASE("a teardown thread that cannot be created still destroys the object") {
        std::atomic<int>  spawnAttempts { 0 };
        std::thread::id   diedOn;
        std::atomic<bool> dead { false };
        std::thread::id   secondDiedOn;
        std::atomic<bool> secondDead { false };
        {
            BackgroundReleaser<Probe>::Options o;
            o.threadName = "test:nospawn";
            // First teardown cannot get a thread; the second can.
            o.spawnThread = [&](std::function<void()> body) {
                if (spawnAttempts.fetch_add(1) == 0)
                    throw std::system_error(
                        std::make_error_code(std::errc::resource_unavailable_try_again));
                return std::thread(std::move(body));
            };
            BackgroundReleaser<Probe> releaser(std::move(o));
            releaser.release(std::make_shared<Probe>(Probe { &diedOn, &dead }));
            REQUIRE(waitFor([&] {
                return dead.load();
            }));
            releaser.release(std::make_shared<Probe>(Probe { &secondDiedOn, &secondDead }));
            REQUIRE(waitFor([&] {
                return secondDead.load();
            }));
            CHECK(releaser.overdueCount() == 0);
        }
        CHECK(spawnAttempts.load() == 2);
        // Inline fallback runs on the reaper, never on the caller.
        CHECK(diedOn != std::this_thread::get_id());
        CHECK(secondDiedOn != std::this_thread::get_id());
    }

    TEST_CASE("a teardown that never returns does not hold up the next object") {
        auto             latch = std::make_shared<Latch>();
        auto             fin   = newFlag();
        std::atomic<int> overdueCalls { 0 };
        {
            Opts o;
            o.teardownTimeout = std::chrono::milliseconds(50);
            o.onOverdue       = [&] {
                overdueCalls++;
            };
            BackgroundReleaser<Stuck> releaser(o);
            OpenOnExit                guard { latch }; // after the releaser: opens first
            releaser.release(std::make_shared<Stuck>(latch, fin));
            // Same releaser, different type would not compile; use a second
            // Stuck with an already-open latch as the "next object".
            auto openLatch = std::make_shared<Latch>();
            openLatch->release();
            auto next = newFlag();
            releaser.release(std::make_shared<Stuck>(openLatch, next));
            CHECK(waitFor([&] {
                return next->load();
            }));
            CHECK(releaser.overdueCount() == 1);
            CHECK(overdueCalls.load() == 1);
            CHECK_FALSE(fin->load());
            latch->release();
            CHECK(waitFor([&] {
                return fin->load();
            }));
        }
    }

    TEST_CASE("destroying the releaser does not wait for a stuck teardown") {
        auto       latch = std::make_shared<Latch>();
        auto       fin   = newFlag();
        auto       done  = newFlag();
        OpenOnExit guard { latch };
        Opts       o;
        o.teardownTimeout = std::chrono::milliseconds(50);
        o.shutdownTimeout = std::chrono::milliseconds(50);
        auto releaser     = std::make_unique<BackgroundReleaser<Stuck>>(o);
        releaser->release(std::make_shared<Stuck>(latch, fin));
        std::thread helper([&] {
            releaser.reset();
            done->store(true);
        });
        const bool  returned = waitFor([&] {
            return done->load();
        });
        CHECK(returned);
        CHECK_FALSE(fin->load());
        latch->release();
        CHECK(waitFor([&] {
            return fin->load();
        }));
        helper.join();
    }

    TEST_CASE("a teardown that finishes inside the limit is not reported") {
        struct Brief {
            Flag dead;
            ~Brief() {
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
                dead->store(true);
            }
        };
        BackgroundReleaser<Brief>::Options o;
        o.teardownTimeout = std::chrono::seconds(2);
        std::atomic<int> overdueCalls { 0 };
        o.onOverdue = [&] {
            overdueCalls++;
        };
        BackgroundReleaser<Brief> releaser(o);
        auto                      dead = newFlag();
        releaser.release(std::make_shared<Brief>(dead));
        REQUIRE(waitFor([&] {
            return dead->load();
        }));
        CHECK(releaser.overdueCount() == 0);
        CHECK(overdueCalls.load() == 0);
    }

    TEST_CASE("an object nobody else holds is quiesced before release returns") {
        auto            latch = std::make_shared<Latch>();
        auto            fin   = newFlag();
        Opts            o;
        int             calls = 0;
        std::thread::id calledOn;
        bool            deadAtCall = true;
        o.onSoleOwner              = [&](Stuck& s) {
            calls++;
            calledOn   = std::this_thread::get_id();
            deadAtCall = s.finished->load();
        };
        BackgroundReleaser<Stuck> releaser(o);
        OpenOnExit                guard { latch }; // after the releaser: opens first
        releaser.release(std::make_shared<Stuck>(latch, fin));
        CHECK(calls == 1);
        CHECK(calledOn == std::this_thread::get_id());
        CHECK_FALSE(deadAtCall);
    }

    TEST_CASE("an object still held elsewhere is not quiesced") {
        auto latch = std::make_shared<Latch>();
        latch->release();
        auto fin = newFlag();
        Opts o;
        int  calls    = 0;
        o.onSoleOwner = [&](Stuck&) {
            calls++;
        };
        BackgroundReleaser<Stuck> releaser(o);
        auto                      obj  = std::make_shared<Stuck>(latch, fin);
        auto                      copy = obj;
        releaser.release(std::move(obj));
        CHECK(calls == 0);
        copy.reset();
    }

    TEST_CASE("null is not quiesced") {
        Opts o;
        int  calls    = 0;
        o.onSoleOwner = [&](Stuck&) {
            calls++;
        };
        BackgroundReleaser<Stuck> releaser(o);
        releaser.release(nullptr);
        CHECK(calls == 0);
    }

    TEST_CASE("objects behind a stuck teardown still die in hand-over order") {
        auto latch = std::make_shared<Latch>();
        // Shared with every object: the stuck one outlives the releaser until
        // the latch opens, and must not write into a dead stack frame.
        struct Log {
            std::mutex       m;
            std::vector<int> order;
            void             push(int tag) {
                std::lock_guard<std::mutex> lock(m);
                order.push_back(tag);
            }
            std::vector<int> snapshot() {
                std::lock_guard<std::mutex> lock(m);
                return order;
            }
        };
        auto log = std::make_shared<Log>();
        struct Tagged {
            int                  tag;
            std::shared_ptr<Log> log;
            // Built in place: copying from a temporary would run a destructor
            // on the test thread and log the tag before the releaser ever got
            // the object.
            Tagged(int t, std::shared_ptr<Log> l): tag(t), log(std::move(l)) {}
            ~Tagged() { log->push(tag); }
        };
        // Stuck and Tagged are different types, so a stuck Tagged is modelled
        // by one whose destructor blocks on the latch.
        struct StuckTagged : Tagged {
            std::shared_ptr<Latch> latch;
            StuckTagged(int t, std::shared_ptr<Log> l, std::shared_ptr<Latch> lt)
                : Tagged(t, std::move(l)), latch(std::move(lt)) {}
            ~StuckTagged() { latch->wait(); }
        };
        struct Any {
            std::shared_ptr<void> held;
        };
        BackgroundReleaser<Any>::Options o;
        o.teardownTimeout = std::chrono::milliseconds(50);
        BackgroundReleaser<Any> releaser(o);
        OpenOnExit              guard { latch }; // after the releaser: opens first
        releaser.release(
            std::make_shared<Any>(Any { std::make_shared<StuckTagged>(-1, log, latch) }));
        for (int i = 0; i < 10; i++)
            releaser.release(std::make_shared<Any>(Any { std::make_shared<Tagged>(i, log) }));
        REQUIRE(waitFor([&] {
            return log->snapshot().size() == 10;
        }));
        // The stuck object (-1) is still parked on the latch.
        const auto behind = log->snapshot();
        for (std::size_t i = 0; i < behind.size(); i++) CHECK(behind[i] == static_cast<int>(i));
        latch->release();
        CHECK(waitFor([&] {
            return log->snapshot().size() == 11;
        }));
    }
}

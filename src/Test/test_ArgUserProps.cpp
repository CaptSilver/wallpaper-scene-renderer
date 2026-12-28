#include <doctest.h>

#include <nlohmann/json.hpp>

#include "../../standalone_view/arg.hpp"
#include "../../standalone_view/screenshot_clock.hpp"
#include "../../standalone_view/screenshot_poller.hpp"

#include <atomic>
#include <chrono>
#include <limits>
#include <map>
#include <memory>
#include <sstream>
#include <thread>

TEST_SUITE("standalone_view::arg user-props JSON") {
    TEST_CASE("empty base and empty sets produce an empty object") {
        CHECK(MergeUserPropsJson("", {}) == "{}");
    }

    TEST_CASE("base JSON body and --set pairs merge, base first") {
        CHECK(MergeUserPropsJson(R"({"a":1})", { "b=true" }) == R"({"a":1,"b":true})");
    }

    TEST_CASE("--set pairs are typed bool / number / string and comma-joined in order") {
        CHECK(MergeUserPropsJson("", { "blurfront=false", "lucyrescue=6", "accent=1 0.5 0" }) ==
              R"({"blurfront":false,"lucyrescue":6,"accent":"1 0.5 0"})");
    }

    TEST_CASE("a malformed pair (no '=') is skipped, not fatal") {
        CHECK(MergeUserPropsJson("", { "noequals" }) == "{}");
    }

    TEST_CASE("BuildRuntimeUserPropsJson is empty for no pairs") {
        CHECK(BuildRuntimeUserPropsJson({}).empty());
    }

    TEST_CASE("BuildRuntimeUserPropsJson wraps a delta -- no base merge") {
        CHECK(BuildRuntimeUserPropsJson({ "blurfront=false" }) == R"({"blurfront":false})");
    }

    TEST_CASE("non-JSON numeric forms are quoted so the object stays valid JSON") {
        for (const std::string& v : { ".5",
                                      "5.",
                                      "+1",
                                      "007",
                                      "-007",
                                      "0x10",
                                      "nan",
                                      "NaN",
                                      "inf",
                                      "-inf",
                                      "infinity",
                                      " 1",
                                      "1e" }) {
            CAPTURE(v);
            const std::string out = MergeUserPropsJson("", { "a=" + v, "b=false" });
            nlohmann::json    j;
            REQUIRE_NOTHROW(j = nlohmann::json::parse(out));
            CHECK(j["b"] == false);
            CHECK(j["a"].is_string());
            CHECK(j["a"].get<std::string>() == v);
        }

        const std::string delta = BuildRuntimeUserPropsJson({ "opacity=.5" });
        nlohmann::json    dj;
        REQUIRE_NOTHROW(dj = nlohmann::json::parse(delta));
        CHECK(dj["opacity"].is_string());
        CHECK(dj["opacity"].get<std::string>() == ".5");
    }

    TEST_CASE("valid JSON numbers stay unquoted numbers") {
        for (const std::string& v : { "0", "-0", "0.5", "-1", "1e3", "1E-3", "-12.34e+5" }) {
            CAPTURE(v);
            const std::string out = MergeUserPropsJson("", { "a=" + v });
            nlohmann::json    j;
            REQUIRE_NOTHROW(j = nlohmann::json::parse(out));
            CHECK(j["a"].is_number());
        }
    }

    TEST_CASE("control characters below 0x20 are escaped and UTF-8 passes through") {
        const std::string withCtrl = std::string("a\rb\nc\td\x01\x1f") + std::string("\0z", 2);
        const std::string out =
            MergeUserPropsJson("", { std::string("k\r1=") + withCtrl, "utf8=caf\xc3\xa9" });
        nlohmann::json j;
        REQUIRE_NOTHROW(j = nlohmann::json::parse(out));
        CHECK(j["k\r1"].get<std::string>() == withCtrl);
        CHECK(j["utf8"].get<std::string>() == "caf\xc3\xa9");
    }
}

TEST_SUITE("standalone_view::arg help text") {
    TEST_CASE("the cache-path help names the on-disk default, not an in-memory one") {
        argparse::ArgumentParser arg("viewer");
        char                     prog[]   = "viewer";
        char                     assets[] = "assets";
        char                     scene[]  = "scene.pkg";
        char*                    argv[]   = { prog, assets, scene };
        setAndParseArg(arg, 3, argv);

        std::ostringstream help;
        help << arg;
        const std::string text = help.str();
        CHECK(text.find("in-memory") == std::string::npos);
        CHECK(text.find("wescene-renderer") != std::string::npos);
    }
}

TEST_SUITE("standalone_view::arg flags the GLFW viewer ignores") {
    static std::vector<std::string> ignoredFor(std::vector<std::string> extra) {
        std::vector<std::string> store { "viewer", "assets", "scene.pkg" };
        store.insert(store.end(), extra.begin(), extra.end());
        std::vector<char*> argv;
        for (auto& s : store) argv.push_back(s.data());
        argparse::ArgumentParser arg("viewer");
        setAndParseArg(arg, (int)argv.size(), argv.data());
        return GlfwIgnoredFlags(arg);
    }

    TEST_CASE("no script-only flag given reports nothing") { CHECK(ignoredFor({}).empty()); }

    TEST_CASE("script-only flags that were given are reported in a stable order") {
        auto got = ignoredFor({ "--media-interval",
                                "4",
                                "--js-eval-delay",
                                "1",
                                "--set-runtime",
                                "a=1",
                                "--dump-passes-dir",
                                "d",
                                "--click",
                                "1,2",
                                "--postprocessing",
                                "ultra",
                                "--cursor",
                                "3,4",
                                "--drag",
                                "1,1:2,2",
                                "--click-delay",
                                "2",
                                "--dump-passes-delay",
                                "1",
                                "--set-runtime-delay",
                                "1",
                                "--set-runtime-at",
                                "1:a=1",
                                "--shot-after-set",
                                "d",
                                "--js-eval",
                                "x=1",
                                "--media-thumbnail",
                                "a.png",
                                "--media-properties",
                                "t|a|b",
                                "--media-playback",
                                "1",
                                "--media-delay",
                                "1" });
        CHECK(got == std::vector<std::string> { "--postprocessing",
                                                "--cursor",
                                                "--click",
                                                "--drag",
                                                "--click-delay",
                                                "--dump-passes-dir",
                                                "--dump-passes-delay",
                                                "--set-runtime",
                                                "--set-runtime-delay",
                                                "--set-runtime-at",
                                                "--shot-after-set",
                                                "--js-eval",
                                                "--js-eval-delay",
                                                "--media-thumbnail",
                                                "--media-properties",
                                                "--media-playback",
                                                "--media-delay",
                                                "--media-interval" });
    }

    TEST_CASE("flags the GLFW viewer does read are not reported") {
        CHECK(ignoredFor({ "--fps", "30", "--hdr" }).empty());
    }

    TEST_CASE("help marks every ignored flag as script-only") {
        argparse::ArgumentParser arg("viewer");
        char                     prog[]   = "viewer";
        char                     assets[] = "assets";
        char                     scene[]  = "scene.pkg";
        char*                    argv[]   = { prog, assets, scene };
        setAndParseArg(arg, 3, argv);
        std::ostringstream help;
        help << arg;
        // One line per option: the flag name first, then padding, then the help text.
        std::map<std::string, std::string> lineFor;
        std::istringstream                 lines(help.str());
        for (std::string line; std::getline(lines, line);) {
            const auto end = line.find_first_of(" \t");
            if (end != std::string::npos) lineFor[line.substr(0, end)] = line;
        }
        for (const char* flag : { "--postprocessing",
                                  "--cursor",
                                  "--click",
                                  "--drag",
                                  "--click-delay",
                                  "--dump-passes-dir",
                                  "--dump-passes-delay",
                                  "--set-runtime",
                                  "--set-runtime-delay",
                                  "--set-runtime-at",
                                  "--shot-after-set",
                                  "--js-eval",
                                  "--js-eval-delay",
                                  "--media-thumbnail",
                                  "--media-properties",
                                  "--media-playback",
                                  "--media-delay",
                                  "--media-interval" }) {
            REQUIRE(lineFor.count(flag) == 1);
            CHECK_MESSAGE(lineFor[flag].find("(sceneviewer-script only)") != std::string::npos,
                          flag);
        }
    }
}

TEST_SUITE("standalone_view::arg runtime stepping") {
    TEST_CASE("SEC:key=value splits at the first colon") {
        auto r = ParseRuntimeSetAt("12.5:time=3");
        REQUIRE(r.has_value());
        CHECK(r->delay_s == doctest::Approx(12.5));
        CHECK(r->set == "time=3");
        CHECK_FALSE(ParseRuntimeSetAt("time=3").has_value());
        CHECK_FALSE(ParseRuntimeSetAt("x:time=3").has_value());
        CHECK_FALSE(ParseRuntimeSetAt("5:").has_value());
    }
    TEST_CASE("delays that cannot become a timer interval are rejected") {
        CHECK_FALSE(ParseRuntimeSetAt("nan:k=v").has_value());
        CHECK_FALSE(ParseRuntimeSetAt("inf:k=v").has_value());
        CHECK_FALSE(ParseRuntimeSetAt("1e300:k=v").has_value());
        CHECK_FALSE(ParseRuntimeSetAt("86401:k=v").has_value());
        CHECK_FALSE(ParseRuntimeSetAt("-1:k=v").has_value());
        CHECK(ParseRuntimeSetAt("0:k=v").has_value());
        CHECK(ParseRuntimeSetAt("86400:k=v").has_value());
    }
    TEST_CASE("the burst covers the frames right after a change and one well after") {
        auto f = CaptureBurstFrames(100);
        CHECK(f.front() == 101);
        CHECK(f[7] == 108);
        CHECK(f.back() == 160);
        CHECK(f.size() == 9);
    }
    TEST_CASE(
        "capture paths name the change and the frame, with no path separators from the value") {
        CHECK(ShotAfterSetPath("/out", "time=3", 101) == "/out/time=3_f000101.ppm");
        CHECK(ShotAfterSetPath("/out", "a/b=c", 7) == "/out/a_b=c_f000007.ppm");
    }
}

TEST_SUITE("standalone_view::arg delay validation") {
    TEST_CASE("an in-range delay becomes milliseconds, boundaries included") {
        CHECK(DelayMs(0.0, 2.0) == 0);
        CHECK(DelayMs(1.5, 2.0) == 1500);
        CHECK(DelayMs(86400.0, 2.0) == 86400000);
    }
    TEST_CASE("a negative, non-finite or absurd delay uses the fallback instead of overflowing") {
        CHECK(DelayMs(-0.1, 2.0) == 2000);
        CHECK(DelayMs(std::numeric_limits<double>::quiet_NaN(), 1.5) == 1500);
        CHECK(DelayMs(std::numeric_limits<double>::infinity(), 1.5) == 1500);
        CHECK(DelayMs(86400.001, 2.0) == 2000);
        CHECK(DelayMs(1e300, 2.0) == 2000);
    }
}

TEST_SUITE("standalone_view::arg media interval") {
    TEST_CASE("zero and positive intervals within a day are accepted") {
        CHECK(MediaIntervalOk(0.0));
        CHECK(MediaIntervalOk(0.5));
        CHECK(MediaIntervalOk(86400.0));
    }
    TEST_CASE("a negative, non-finite or over-long interval is rejected") {
        CHECK_FALSE(MediaIntervalOk(-0.001));
        CHECK_FALSE(MediaIntervalOk(std::numeric_limits<double>::quiet_NaN()));
        CHECK_FALSE(MediaIntervalOk(std::numeric_limits<double>::infinity()));
        CHECK_FALSE(MediaIntervalOk(86400.5));
    }
}

TEST_SUITE("standalone_view::arg media schedule") {
    TEST_CASE("a schedule whose last entry lands within a day is accepted") {
        CHECK(MediaScheduleOk(2.0, 1.0, 3));
        CHECK(MediaScheduleOk(0.0, 0.0, 5));
        CHECK(MediaScheduleOk(86400.0, 5.0, 1));
        CHECK(MediaScheduleOk(86000.0, 200.0, 3)); // last at exactly 86400
        CHECK(MediaScheduleOk(5.0, 5.0, 0));
    }
    TEST_CASE("a bad delay, bad interval or last entry past a day is rejected") {
        CHECK_FALSE(MediaScheduleOk(-1.0, 1.0, 2));
        CHECK_FALSE(MediaScheduleOk(std::numeric_limits<double>::quiet_NaN(), 1.0, 2));
        CHECK_FALSE(MediaScheduleOk(86401.0, 0.0, 1));
        CHECK_FALSE(MediaScheduleOk(1.0, -1.0, 2));
        CHECK_FALSE(MediaScheduleOk(86000.0, 201.0, 3));
    }
}

TEST_SUITE("standalone_view::screenshot_clock") {
    TEST_CASE("the clock reads zero elapsed until the first frame starts it") {
        IntervalClock c;
        CHECK_FALSE(c.started());
        // Seconds of scene load before the first frame must not count.
        CHECK(c.ElapsedMs(9000) == 0);
    }

    TEST_CASE("elapsed time is measured from the first frame") {
        IntervalClock c;
        CHECK(c.Start(9000));
        CHECK(c.ElapsedMs(9000) == 0);
        CHECK(c.ElapsedMs(11500) == 2500);
    }

    TEST_CASE("a repeated start does not rewind the clock") {
        IntervalClock c;
        CHECK(c.Start(1000));
        CHECK_FALSE(c.Start(5000));
        CHECK(c.ElapsedMs(6000) == 5000);
    }

    TEST_CASE("a start at epoch zero still counts as started") {
        IntervalClock c;
        CHECK(c.Start(0));
        CHECK(c.started());
        CHECK_FALSE(c.Start(7));
    }

    TEST_CASE("a clock reading before the start clamps to zero") {
        IntervalClock c;
        c.Start(100);
        CHECK(c.ElapsedMs(50) == 0);
    }

    TEST_CASE("unset max time defaults to ten intervals") {
        CHECK(IntervalMaxTimeS(2.0, 0.0) == doctest::Approx(20.0));
        CHECK(IntervalMaxTimeS(2.0, -1.0) == doctest::Approx(20.0));
        CHECK(IntervalMaxTimeS(2.0, 7.5) == doctest::Approx(7.5));
    }

    TEST_CASE("the capture window ends at max time on the first-frame clock") {
        CHECK_FALSE(IntervalWindowDone(0, 10.0));
        CHECK_FALSE(IntervalWindowDone(9999, 10.0));
        CHECK(IntervalWindowDone(10000, 10.0));
    }

    TEST_CASE("a clock that never started gives up after the load deadline") {
        IntervalClock c;
        CHECK_FALSE(IntervalNoFrameGiveUp(c, 29999, kIntervalFirstFrameDeadlineS));
        CHECK(IntervalNoFrameGiveUp(c, 30000, kIntervalFirstFrameDeadlineS));
        CHECK(IntervalNoFrameGiveUp(c, 90000, kIntervalFirstFrameDeadlineS));
    }

    TEST_CASE("a started clock never gives up on the load deadline") {
        IntervalClock c;
        c.Start(1000);
        CHECK_FALSE(IntervalNoFrameGiveUp(c, 90000, kIntervalFirstFrameDeadlineS));
    }

    TEST_CASE("the deadline timer's own expiry gives up without re-reading the clock") {
        // A coarse Qt timer can fire up to 5% early, so the callback must not
        // re-check elapsed time; the timer already measured the deadline.
        IntervalClock c;
        CHECK(IntervalNoFrameDeadlineExpired(c));
        c.Start(1000);
        CHECK_FALSE(IntervalNoFrameDeadlineExpired(c));
    }

    TEST_CASE("waiting on a latch nobody signals times out and reports false") {
        FirstFrameLatch l;
        CHECK_FALSE(l.fired());
        CHECK_FALSE(l.WaitFor(0.02));
        CHECK_FALSE(l.fired());
    }

    TEST_CASE("a signalled latch returns at once and stays fired") {
        FirstFrameLatch l;
        l.Signal();
        CHECK(l.fired());
        CHECK(l.WaitFor(0.0));
        l.Signal();
        CHECK(l.WaitFor(0.0));
    }

    TEST_CASE("a signal from another thread wakes a waiter before its deadline") {
        auto        l = std::make_shared<FirstFrameLatch>();
        std::thread t([l]() {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            l->Signal();
        });
        auto        t0     = std::chrono::steady_clock::now();
        bool        woke   = l->WaitFor(30.0);
        auto        waited = std::chrono::steady_clock::now() - t0;
        t.join();
        CHECK(woke);
        // wait_for re-checks the predicate at the deadline, so a missing
        // notify still returns true, just after the full 30 s.
        CHECK(waited < std::chrono::seconds(5));
    }

    TEST_CASE("shot suffix is zero-padded to six digits") {
        CHECK(IntervalShotSuffix(0) == "_000000");
        CHECK(IntervalShotSuffix(2500) == "_002500");
        CHECK(IntervalShotSuffix(123456) == "_123456");
    }
}

TEST_SUITE("standalone_view::screenshot_poller") {
    using std::chrono::milliseconds;

    TEST_CASE("a stopped token makes WaitFor return at once") {
        StopToken token;
        token.Stop();
        auto t0 = std::chrono::steady_clock::now();
        CHECK(token.WaitFor(milliseconds(5000)));
        CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(2));
    }

    TEST_CASE("WaitFor times out when the token is never stopped") {
        StopToken token;
        CHECK_FALSE(token.WaitFor(milliseconds(20)));
    }

    TEST_CASE("a stopped token makes WaitUntil return at once") {
        StopToken token;
        token.Stop();
        auto t0 = std::chrono::steady_clock::now();
        CHECK(token.WaitUntil(t0 + std::chrono::seconds(5)));
        CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(2));
    }

    TEST_CASE("WaitUntil times out after the deadline when the token is never stopped") {
        StopToken token;
        auto      deadline = std::chrono::steady_clock::now() + milliseconds(20);
        CHECK_FALSE(token.WaitUntil(deadline));
        CHECK(std::chrono::steady_clock::now() >= deadline);
    }

    TEST_CASE("PollUntil with a never-true predicate wakes promptly on Stop") {
        StopToken         token;
        std::atomic<bool> result { true };
        auto              t0 = std::chrono::steady_clock::now();
        std::thread       poller([&] {
            result = PollUntil(
                [] {
                    return false;
                },
                3000,
                milliseconds(10),
                token);
        });
        std::this_thread::sleep_for(milliseconds(50));
        token.Stop();
        poller.join();
        CHECK_FALSE(result.load());
        // The uncancelled cap is 30 s.
        CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(5));
    }

    TEST_CASE("PollUntil does not call the predicate once stopped") {
        StopToken token;
        token.Stop();
        int calls = 0;
        CHECK_FALSE(PollUntil(
            [&] {
                ++calls;
                return true;
            },
            10,
            milliseconds(1),
            token));
        CHECK(calls == 0);
    }

    TEST_CASE("PollUntil returns true when the predicate is satisfied") {
        StopToken token;
        int       calls = 0;
        CHECK(PollUntil(
            [&] {
                return ++calls == 3;
            },
            10,
            milliseconds(1),
            token));
        CHECK(calls == 3);
        CHECK_FALSE(token.stopped());
    }

    TEST_CASE("PollUntil gives up after max_polls, waiting the interval between polls") {
        StopToken token;
        int       calls = 0;
        auto      t0    = std::chrono::steady_clock::now();
        CHECK_FALSE(PollUntil(
            [&] {
                ++calls;
                return false;
            },
            4,
            milliseconds(20),
            token));
        CHECK(calls == 4);
        // Four waits of 20 ms; the bound only goes one way, so a slow box cannot flake it.
        CHECK(std::chrono::steady_clock::now() - t0 >= milliseconds(60));
    }
}

TEST_SUITE("standalone_view::arg resolution and fps") {
    TEST_CASE("ParseResolution reads WxH") {
        const auto r = ParseResolution("640x360");
        CHECK(r.w == 640);
        CHECK(r.h == 360);
    }

    TEST_CASE("ParseResolution rejects values it cannot read exactly") {
        for (const char* bad : { "",
                                 "1920X1080",
                                 "1080p",
                                 "1920 x 1080",
                                 "0x0",
                                 "0x720",
                                 "1280x0",
                                 "99999999999x1080",
                                 "16385x720",
                                 "1280x16385" }) {
            CAPTURE(bad);
            CHECK_THROWS_AS(ParseResolution(bad), std::invalid_argument);
        }
    }

    TEST_CASE("ParseResolution error names the offending value") {
        try {
            ParseResolution("1080p");
            FAIL("expected a throw");
        } catch (const std::invalid_argument& e) {
            CHECK(std::string(e.what()).find("1080p") != std::string::npos);
        }
    }

    TEST_CASE("ParseResolution accepts the size cap") {
        const auto r = ParseResolution("16384x16384");
        CHECK(r.w == 16384);
        CHECK(r.h == 16384);
    }

    TEST_CASE("FpsOrDefault falls back to 60 below 5 and keeps anything else") {
        CHECK(FpsOrDefault(0) == 60);
        CHECK(FpsOrDefault(-3) == 60);
        CHECK(FpsOrDefault(4) == 60);
        CHECK(FpsOrDefault(5) == 5);
        CHECK(FpsOrDefault(30) == 30);
    }
}

#include <iostream>
#include <set>
#include <fstream>
#include <csignal>
#include <chrono>
#include <thread>

#define GLFW_INCLUDE_VULKAN
#include <GLFW/glfw3.h>
#include <atomic>
#include <memory>
#include "arg.hpp"
#include "pause_toggle.hpp"
#include "screenshot_clock.hpp"
#include "screenshot_poller.hpp"
#include "Timer/FramePacing.hpp"
#include "Vulkan/SwapchainPolicy.hpp"
#include "SceneWallpaper.hpp"
#include "SceneWallpaperSurface.hpp"

#include "Utils/Platform.hpp"
#include "Utils/SceneProfiler.h"

using namespace std;

atomic<GLFWwindow*> g_window { nullptr };

void sigint_handler(int) {
    if (GLFWwindow* win = g_window.load()) glfwSetWindowShouldClose(win, GLFW_TRUE);
}

struct UserData {
    wallpaper::SceneWallpaper* psw { nullptr };

    uint16_t width;
    uint16_t height;
};

extern "C" {
void framebuffer_size_callback(GLFWwindow*, [[maybe_unused]] int width,
                               [[maybe_unused]] int height) {}

// Track scene file + assets path so R can reload the current scene.
static std::string g_scene;
static std::string g_assets;
static bool        g_paused = false;

static void print_help_overlay() {
    std::cout << "\n=== sceneviewer keyboard shortcuts ===" << std::endl;
    std::cout << "  Space   Pause / resume rendering" << std::endl;
    std::cout << "  R       Reload current scene from disk" << std::endl;
    std::cout << "  P       Dump profiler aggregates (requires -DPROFILING=ON)" << std::endl;
    std::cout << "  Shift+P Reset profiler aggregates" << std::endl;
    std::cout << "  1-9     Set lucyrebecca user-prop to the digit "
              << "(Cyberpunk Lucy debug helper)" << std::endl;
    std::cout << "  H / ?   Show this help" << std::endl;
    std::cout << "  Q / Esc Quit" << std::endl << std::endl;
}

void key_callback(GLFWwindow* win, int key, [[maybe_unused]] int scancode, int action, int mods) {
    if (action != GLFW_PRESS) return;
    UserData* data = static_cast<UserData*>(glfwGetWindowUserPointer(win));
    // Number keys 1-9 → switch lucyrebecca to that value at runtime
    if (key >= GLFW_KEY_1 && key <= GLFW_KEY_9) {
        std::string val  = std::to_string(key - GLFW_KEY_0);
        std::string json = "{\"lucyrebecca\":\"" + val + "\"}";
        std::cout << "Runtime user prop change: " << json << std::endl;
        data->psw->setPropertyString(wallpaper::PROPERTY_USER_PROPS, json);
    }
    // P / Shift+P → dump / reset profiler aggregates.  No-ops unless the
    // build was configured with -DPROFILING=ON; the symbols still resolve
    // either way so we don't need to guard the call site.
    if (key == GLFW_KEY_P) {
        if (mods & GLFW_MOD_SHIFT) {
            ::wallpaper::profiler::Reset();
            std::cout << "[PROFILE] reset" << std::endl;
        } else {
            ::wallpaper::profiler::DumpToStderr();
        }
    }
    // Space → pause/resume the frame timer, so a frame can be held for inspection.
    if (key == GLFW_KEY_SPACE) {
        g_paused = TogglePause(*data->psw, g_paused);
        std::cout << (g_paused ? "[PAUSED]" : "[RESUMED]") << std::endl;
    }
    // R → reload current scene from disk. Useful when iterating on a
    // wallpaper's project.json / shader files without restarting the
    // viewer.
    if (key == GLFW_KEY_R) {
        if (! g_scene.empty() && ! g_assets.empty()) {
            std::cout << "[RELOAD] " << g_scene << std::endl;
            data->psw->setPropertyString(wallpaper::PROPERTY_SOURCE, g_scene);
        } else {
            std::cout << "[RELOAD] no scene/assets recorded — skipping" << std::endl;
        }
    }
    // H / ? → help overlay (printed to stdout). Easier to discover than
    // grep'ing the source for the per-key behaviors.
    if (key == GLFW_KEY_H || key == GLFW_KEY_SLASH) {
        print_help_overlay();
    }
    // Q / Esc → quit.
    if (key == GLFW_KEY_Q || key == GLFW_KEY_ESCAPE) {
        glfwSetWindowShouldClose(win, GLFW_TRUE);
    }
}

void cursor_position_callback(GLFWwindow* win, double xpos, double ypos) {
    UserData* data = static_cast<UserData*>(glfwGetWindowUserPointer(win));
    data->psw->mouseInput(xpos / data->width, ypos / data->height);
}
}

int main(int argc, char** argv) {
    argparse::ArgumentParser program("sceneviewer");
    setAndParseArg(program, argc, argv);
    for (const auto& flag : GlfwIgnoredFlags(program))
        std::cerr << flag << " is only honoured by sceneviewer-script; ignored" << std::endl;
    auto [w_width, w_height] = program.get<Resolution>(OPT_RESOLUTION);
    // Checked before any window or Vulkan device exists.
    const auto present_mode = program.get<int32_t>(OPT_PRESENT_MODE);
    if (! wallpaper::vulkan::IsValidPresentModePolicy(present_mode)) {
        std::cerr << "--present-mode must be 0..4, got " << present_mode << std::endl;
        return -1;
    }

    glfwInit();
    glfwWindowHint(GLFW_CLIENT_API, GLFW_NO_API);
    GLFWwindow* window = glfwCreateWindow(w_width, w_height, "WP", nullptr, nullptr);
    g_window           = window;
    // Joined by main before the wallpaper and window are destroyed.
    auto        stop_token = std::make_shared<StopToken>();
    std::thread screenshot_thread;
    std::signal(SIGINT, sigint_handler);
    std::signal(SIGTERM, sigint_handler);

    UserData data;
    data.width  = w_width;
    data.height = w_height;

    wallpaper::RenderInitInfo info;
    info.enable_valid_layer = program.get<bool>(OPT_VALID_LAYER);
    info.hdr_content        = program.get<bool>(OPT_HDR);
    info.deterministic      = program.get<bool>(OPT_DETERMINISTIC);
    info.width              = w_width;
    info.height             = w_height;

    auto& sf_info = info.surface_info;
    {
        uint32_t glfwExtCount = 0;
        auto     exts         = glfwGetRequiredInstanceExtensions(&glfwExtCount);
        for (int i = 0; i < glfwExtCount; i++) {
            sf_info.instanceExts.emplace_back(exts[i]);
        }

        sf_info.createSurfaceOp = [window](VkInstance inst, VkSurfaceKHR* surface) {
            return glfwCreateWindowSurface(inst, window, NULL, surface);
        };
    }

    if (window == nullptr) {
        std::cout << "Failed to create GLFW window" << std::endl;
        glfwTerminate();
        return -1;
    }

    auto* psw = new wallpaper::SceneWallpaper();
    data.psw  = psw;

    psw->init();
    psw->initVulkan(info);
    // Stash assets + scene paths so the R key can reload from disk later
    // without re-parsing argv.
    g_assets = program.get<std::string>(ARG_ASSETS);
    g_scene  = program.get<std::string>(ARG_SCENE);
    // Raised on the first rendered frame; the interval screenshot thread
    // starts its clock from it.
    auto first_frame = std::make_shared<FirstFrameLatch>();
    psw->setPropertyObject(wallpaper::PROPERTY_FIRST_FRAME_CALLBACK,
                           std::make_shared<wallpaper::FirstFrameCallback>([first_frame]() {
                               first_frame->Signal();
                           }));
    psw->setPropertyString(wallpaper::PROPERTY_ASSETS, g_assets);
    psw->setPropertyString(wallpaper::PROPERTY_SOURCE, g_scene);
    // Print a one-line discoverability hint so new users find the help
    // overlay without spelunking the source.
    std::cout << "sceneviewer running — press H for keyboard shortcuts." << std::endl;
    psw->setPropertyBool(wallpaper::PROPERTY_GRAPHIVZ, program.get<bool>(OPT_GRAPHVIZ));
    const auto fps_val = FpsOrDefault(program.get<int32_t>(OPT_FPS));
    psw->setPropertyInt32(wallpaper::PROPERTY_FPS, fps_val);

    // GLFW reports whole Hz only, so --refresh-mhz is the only way to feed a
    // fractional rate (59.94) to the snap-to-refresh grid.  This is the one
    // binary with a real swapchain, so it is also the only place the
    // present-mode picker actually runs.
    {
        unsigned detected = 0;
        if (GLFWmonitor* mon = glfwGetPrimaryMonitor()) {
            if (const GLFWvidmode* mode = glfwGetVideoMode(mon)) {
                detected = static_cast<unsigned>(mode->refreshRate) * 1000u;
            }
        }
        const auto mhz =
            wallpaper::pacing::ResolveRefreshMhz(detected, program.get<int32_t>(OPT_REFRESH_MHZ));
        std::cout << "output refresh: " << mhz << " mHz (detected " << detected << ")" << std::endl;
        psw->setPropertyInt32(wallpaper::PROPERTY_OUTPUT_REFRESH_MHZ, static_cast<int32_t>(mhz));
    }
    psw->setPropertyInt32(wallpaper::PROPERTY_PRESENT_MODE, present_mode);

    std::string cache_path = program.get<std::string>(OPT_CACHE_PATH);
    if (cache_path.empty())
        cache_path = wallpaper::platform::GetCachePath(wallpaper::platform::kRendererCacheDir);
    psw->setPropertyString(wallpaper::PROPERTY_CACHE_PATH, cache_path);

    std::string user_props = BuildUserPropsJson(program);
    if (! user_props.empty()) {
        std::cout << "user props: " << user_props << std::endl;
        psw->setPropertyString(wallpaper::PROPERTY_USER_PROPS, user_props);
    }

    // --hide-pattern goes in before scene-load so WPSceneParser sees it
    // while building the scene graph.
    std::string hide_pattern = program.get<std::string>("--hide-pattern");
    if (! hide_pattern.empty()) {
        std::cout << "--hide-pattern: " << hide_pattern << std::endl;
        psw->setHidePattern(hide_pattern);
    }

    glfwSetWindowUserPointer(window, &data);

    glfwSetFramebufferSizeCallback(window, framebuffer_size_callback);
    glfwSetKeyCallback(window, key_callback);
    glfwSetCursorPosCallback(window, cursor_position_callback);

    // Start the render loop (frame timer)
    psw->play();

    // Screenshot capture mode: render N frames, request screenshot, wait for
    // it to be written, then exit.  Keeps iteration fast when iterating on
    // rendering bugs — no window interaction needed.
    //
    // Two sub-modes, mirroring qmlviewer:
    //   --screenshot PATH                         → single shot, then quit
    //   --screenshot PATH --screenshot-interval S → time-lapse; one file every
    //                                               S seconds, up to
    //                                               --screenshot-max-time.
    //                                               Files are <base>_<ms>.ppm
    //                                               so `ls` sorts chronologically.
    std::string screenshot_path = program.get<std::string>(OPT_SCREENSHOT);
    double      interval_s      = program.get<double>(OPT_SCREENSHOT_INTERVAL);
    double      max_time_s      = program.get<double>(OPT_SCREENSHOT_MAX_TIME);
    auto        exit_code       = std::make_shared<std::atomic<int>>(0);

    if (! screenshot_path.empty() && interval_s > 0.0) {
        max_time_s = IntervalMaxTimeS(interval_s, max_time_s);

        // Strip any trailing .ppm so suffixed filenames still end with .ppm.
        std::string base = screenshot_path;
        std::string ext  = ".ppm";
        if (base.size() > 4 && base.compare(base.size() - 4, 4, ".ppm") == 0) {
            base = base.substr(0, base.size() - 4);
        }

        screenshot_thread = std::thread(
            [psw, first_frame, stop_token, exit_code, base, ext, interval_s, max_time_s]() {
                // A slow load or an authored fade-in would otherwise be captured
                // as black, so the clock starts at the first rendered frame.
                if (! first_frame->WaitFor(kIntervalFirstFrameDeadlineS)) {
                    if (stop_token->stopped()) return;
                    std::cerr << "no first frame within " << kIntervalFirstFrameDeadlineS
                              << "s; giving up on interval screenshots" << std::endl;
                    exit_code->store(1, std::memory_order_release);
                    if (GLFWwindow* win = g_window.load()) glfwSetWindowShouldClose(win, GLFW_TRUE);
                    glfwPostEmptyEvent();
                    return;
                }
                if (stop_token->stopped()) return;
                std::cout << "interval screenshot clock started at first frame" << std::endl;
                auto start   = std::chrono::steady_clock::now();
                auto next_at = start;
                while (true) {
                    double      elapsed_ms = std::chrono::duration<double, std::milli>(
                                                 std::chrono::steady_clock::now() - start)
                                                 .count();
                    std::string path       = base + IntervalShotSuffix((int64_t)elapsed_ms) + ext;
                    std::cout << "interval screenshot @ " << (elapsed_ms / 1000.0) << "s -> "
                              << path << std::endl;
                    psw->requestScreenshot(path);
                    // Wait for the backend to write it out before scheduling the
                    // next one, so two requests never collide.
                    const bool finished = PollUntil(
                        [psw] {
                            return psw->screenshotDone();
                        },
                        500,
                        std::chrono::milliseconds(10),
                        *stop_token);
                    if (stop_token->stopped()) return;
                    if (! finished) {
                        std::cerr << "interval screenshot timed out: " << path << std::endl;
                        exit_code->store(1, std::memory_order_release);
                    } else if (! psw->screenshotOk()) {
                        std::cerr << "interval screenshot failed: " << path << std::endl;
                        exit_code->store(1, std::memory_order_release);
                    }
                    if (IntervalWindowDone((int64_t)elapsed_ms, max_time_s)) break;
                    next_at += std::chrono::milliseconds((int64_t)(interval_s * 1000.0));
                    if (stop_token->WaitUntil(next_at)) return;
                }
                if (GLFWwindow* win = g_window.load()) glfwSetWindowShouldClose(win, GLFW_TRUE);
                glfwPostEmptyEvent();
            });
    } else if (! screenshot_path.empty()) {
        int32_t at_frame  = program.get<int32_t>(OPT_SCREENSHOT_AT_FRAME);
        screenshot_thread =
            std::thread([psw, stop_token, exit_code, screenshot_path, &program, at_frame]() {
                if (at_frame > 0) {
                    // Frame-exact capture: the render thread fires the readback when
                    // its monotonic frame counter reaches `at_frame`.  Deterministic
                    // and race-free, so a slow cold run and a fast warm run capture
                    // the SAME scene-frame regardless of wall-clock / shader compile
                    // time — the byte-identical warm==cold prerequisite.
                    psw->requestScreenshotAtFrame(screenshot_path, (uint64_t)at_frame);
                } else {
                    int32_t frames_to_wait = program.get<int32_t>(OPT_SCREENSHOT_FRAMES);
                    if (frames_to_wait < 1) frames_to_wait = 30;
                    // A simple wall-clock wait tied to --fps gives enough frames
                    // without a frame counter hook.  At default 60fps, 30 frames
                    // ~ 0.5s.  (Not reproducible run-to-run — use --screenshot-at-frame
                    // with --deterministic for that.)
                    const int32_t fps          = FpsOrDefault(program.get<int32_t>(OPT_FPS));
                    double        wait_seconds = (double)frames_to_wait / (double)fps + 0.3;
                    if (stop_token->WaitFor(
                            std::chrono::milliseconds((int64_t)(wait_seconds * 1000))))
                        return;
                    psw->requestScreenshot(screenshot_path);
                }
                // Poll for completion.  Frame-exact mode may legitimately wait a
                // long time for a high target frame after a slow cold compile, so
                // give it a longer cap (30s) than the wall-clock path (5s).
                int        max_polls = at_frame > 0 ? 3000 : 500; // *10ms
                const bool finished  = PollUntil(
                    [psw] {
                        return psw->screenshotDone();
                    },
                    max_polls,
                    std::chrono::milliseconds(10),
                    *stop_token);
                if (stop_token->stopped()) return;
                if (! finished) {
                    std::cerr << "screenshot timed out: " << screenshot_path << std::endl;
                    exit_code->store(1, std::memory_order_release);
                } else if (! psw->screenshotOk()) {
                    std::cerr << "screenshot failed: " << screenshot_path << std::endl;
                    exit_code->store(1, std::memory_order_release);
                }
                if (GLFWwindow* win = g_window.load()) glfwSetWindowShouldClose(win, GLFW_TRUE);
                glfwPostEmptyEvent();
            });
    }

    while (! glfwWindowShouldClose(window)) {
        // Block instead of spinning a core.  Screenshot threads wake the wait
        // with glfwPostEmptyEvent; the timeout is for SIGINT/SIGTERM, whose
        // handler can only set the close flag because glfwPostEmptyEvent is
        // not async-signal-safe.
        glfwWaitEventsTimeout(0.1);
    }
    // The screenshot thread talks to psw and the window, so it must be gone
    // before either is destroyed.  The first-frame latch is signalled so a
    // thread still waiting for the first frame wakes too.
    g_window = nullptr;
    stop_token->Stop();
    first_frame->Signal();
    if (screenshot_thread.joinable()) screenshot_thread.join();
    delete psw;
    // wgl.Clear();
    glfwDestroyWindow(window);
    glfwTerminate();
    return exit_code->load(std::memory_order_acquire);
}

#include <doctest.h>

#include "HWVideoTextureDecoder.hpp"
#include "Utils/Logging.h"

#include <EGL/egl.h>

#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

#include "test_scratch.hpp"

using namespace wallpaper;
namespace fs = std::filesystem;

// ──────────────────────────────────────────────────────────────────────────────
// HWVideoTextureDecoder::initEGL diagnostics + outError contract
//
// The WEK_HW_DECODE_DRI_PATH env override (see HWVideoTextureDecoder.cpp)
// lets us redirect the per-node probe at a tempdir of fake renderD* files so
// the failure paths are exercisable without a real GPU.  On lavapipe the
// regular /dev/dri also returns false (GBM init fails) so the override is a
// convenience for asserting against a controlled fixture.
// ──────────────────────────────────────────────────────────────────────────────

namespace
{
fs::path makeTempDir(const char* tag) {
    // Under this process's own scratch dir, so copies of the binary running at
    // once (Mull) cannot both claim the same name; the counter keeps repeated
    // tags in one process apart.
    const fs::path base = wallpaper::test::ScratchDir("hwdec", (int)::getpid());
    fs::path       tmp  = base / tag;
    int            n    = 0;
    while (fs::exists(tmp)) tmp = base / (std::string(tag) + "-" + std::to_string(++n));
    fs::create_directories(tmp);
    return tmp;
}
} // namespace

TEST_SUITE("HWVideoTextureDecoder::initEGL diagnostics") {
    TEST_CASE("WEK_HW_DECODE_DRI_PATH empty dir → 'no working GPU render node'") {
        // Override the probe at a tempdir with zero renderD* entries.  The
        // for-loop never enters; the final LOG_ERROR fires and outError is
        // populated.
        fs::path tmp = makeTempDir("empty");
        setenv("WEK_HW_DECODE_DRI_PATH", tmp.c_str(), 1);

        HWVideoTextureDecoder dec(64, 64);
        std::string           err;
        const bool            ok = dec.open("/var/empty/x.mp4", &err);
        CHECK(ok == false);
        CHECK(err.find("no working GPU render node") != std::string::npos);

        unsetenv("WEK_HW_DECODE_DRI_PATH");
        fs::remove_all(tmp);
    }

    TEST_CASE("WEK_HW_DECODE_DRI_PATH with fake renderD128 → gbm_create_device skip path") {
        // Plain file named renderD128: ::open() succeeds, gbm_create_device()
        // fails on the non-DRI fd, the per-node LOG_INFO fires.  Final
        // outcome is still "no working GPU render node" + outError populated.
        fs::path tmp = makeTempDir("fakedri");
        {
            std::ofstream(tmp / "renderD128") << "fake";
        }
        setenv("WEK_HW_DECODE_DRI_PATH", tmp.c_str(), 1);

        HWVideoTextureDecoder dec(64, 64);
        std::string           err;
        CHECK(dec.open("/var/empty/x.mp4", &err) == false);
        CHECK(err.find("no working GPU render node") != std::string::npos);

        unsetenv("WEK_HW_DECODE_DRI_PATH");
        fs::remove_all(tmp);
    }

    TEST_CASE("WEK_HW_DECODE_DRI_PATH at a non-existent path → 'no working GPU render node'") {
        // Defensive: directory_iterator on a missing path throws.  The new
        // is_directory guard short-circuits and the same error surface fires.
        fs::path tmp = makeTempDir("missing");
        fs::remove_all(tmp); // ensure it doesn't exist
        setenv("WEK_HW_DECODE_DRI_PATH", tmp.c_str(), 1);

        HWVideoTextureDecoder dec(64, 64);
        std::string           err;
        CHECK(dec.open("/var/empty/x.mp4", &err) == false);
        CHECK(err.find("no working GPU render node") != std::string::npos);

        unsetenv("WEK_HW_DECODE_DRI_PATH");
    }

    TEST_CASE("open(path, nullptr) preserves the legacy bool-only API") {
        // Default-arg overload: legacy bool-only call sites still work.
        fs::path tmp = makeTempDir("nullptrarg");
        setenv("WEK_HW_DECODE_DRI_PATH", tmp.c_str(), 1);

        HWVideoTextureDecoder dec(64, 64);
        CHECK(dec.open("/var/empty/x.mp4") == false); // no outError, must compile

        unsetenv("WEK_HW_DECODE_DRI_PATH");
        fs::remove_all(tmp);
    }
}

// ──────────────────────────────────────────────────────────────────────────────
// GPU buffer lifetime
//
// Needs a working render node, so it degrades to a MESSAGE on a machine
// without one (lavapipe, containers with no /dev/dri).  Where it does run it
// is the only check that the decoder hands back the GPU memory it took.
// ──────────────────────────────────────────────────────────────────────────────

namespace
{
// The kernel names a descriptor pointing at a dma-buf "/dmabuf:" in
// /proc/self/fd, which tells it apart from the DRI render node and from
// libmpv's own descriptors.  Counting only those keeps the assertion immune to
// unrelated fd churn inside mpv.  Returns -1 if /proc is unreadable.
int countDmaBufFds() {
    DIR* d = ::opendir("/proc/self/fd");
    if (! d) return -1;
    int n = 0;
    while (const dirent* e = ::readdir(d)) {
        if (e->d_name[0] == '.') continue;
        const std::string link = std::string("/proc/self/fd/") + e->d_name;
        char              target[256];
        const ssize_t     len = ::readlink(link.c_str(), target, sizeof(target) - 1);
        if (len <= 0) continue;
        target[len] = '\0';
        if (std::strncmp(target, "/dmabuf:", 8) == 0) ++n;
    }
    ::closedir(d);
    return n;
}

int countDriRenderFds() {
    DIR* d = ::opendir("/proc/self/fd");
    if (! d) return -1;
    int n = 0;
    while (const dirent* e = ::readdir(d)) {
        if (e->d_name[0] == '.') continue;
        const std::string link = std::string("/proc/self/fd/") + e->d_name;
        char              target[256];
        const ssize_t     len = ::readlink(link.c_str(), target, sizeof(target) - 1);
        if (len <= 0) continue;
        target[len] = '\0';
        if (std::strncmp(target, "/dev/dri/renderD", 16) == 0) ++n;
    }
    ::closedir(d);
    return n;
}

int countMesaDriverThreads() {
    DIR* d = ::opendir("/proc/self/task");
    if (! d) return -1;
    int n = 0;
    while (const dirent* e = ::readdir(d)) {
        if (e->d_name[0] == '.') continue;
        std::ifstream f(std::string("/proc/self/task/") + e->d_name + "/comm");
        std::string   comm;
        if (! std::getline(f, comm)) continue;
        if (comm.find(":gdrv") != std::string::npos || comm.find(":gl0") != std::string::npos ||
            comm.find(":cs0") != std::string::npos)
            ++n;
    }
    ::closedir(d);
    return n;
}

// renderFrame() normally runs only when libmpv signals a new frame; drive it
// directly so the test doesn't wait on decode timing.
struct RenderProbe : HWVideoTextureDecoder {
    RenderProbe(int w, int h): HWVideoTextureDecoder(w, h) {}
    void renderOnce() {
        m_needsRender.store(true);
        renderFrame();
    }
};

std::mutex                g_hwLogMutex;
std::vector<std::string>* g_hwErrorLogs = nullptr;

void captureHwErrorSink(int level, const char* msg) {
    if (level != LOGLEVEL_ERROR || ! msg) return;
    std::lock_guard<std::mutex> lock(g_hwLogMutex);
    if (g_hwErrorLogs) g_hwErrorLogs->emplace_back(msg);
}

struct ScopedHwErrorLogCapture {
    std::vector<std::string> errors;

    ScopedHwErrorLogCapture() {
        {
            std::lock_guard<std::mutex> lock(g_hwLogMutex);
            g_hwErrorLogs = &errors;
        }
        wallpaper_log_test::setSink(&captureHwErrorSink);
    }

    ~ScopedHwErrorLogCapture() {
        wallpaper_log_test::setSink(nullptr);
        std::lock_guard<std::mutex> lock(g_hwLogMutex);
        g_hwErrorLogs = nullptr;
    }
};
} // namespace

TEST_SUITE("HWVideoTextureDecoder GPU buffer lifetime") {
    TEST_CASE("a destroyed decoder holds no dma-buf from the frames it rendered") {
        // Probe the real render node, not the fake-DRI fixture the diagnostics
        // cases install.
        ::unsetenv("WEK_HW_DECODE_DRI_PATH");

        const int before = countDmaBufFds();
        REQUIRE(before >= 0);

        bool opened = false;
        {
            RenderProbe dec(64, 64);
            // The path never resolves, and it doesn't need to: open() only
            // needs EGL, the GL FBO and an mpv render context — mpv reports the
            // missing file asynchronously.  A blank frame still renders, which
            // is all the GPU-side resource handling depends on.
            opened = dec.open("/var/empty/wek-no-such-video.mp4");
            if (opened) dec.renderOnce();
        }

        if (! opened) {
            MESSAGE("skipped: no usable GPU render node (EGL/GBM init failed)");
            return;
        }
        CHECK(countDmaBufFds() == before);
    }

    TEST_CASE("open, renderFrame, and destroy across three threads leave no bound context or "
              "leaked DRI fds") {
        ::unsetenv("WEK_HW_DECODE_DRI_PATH");

        const int driBefore     = countDriRenderFds();
        const int dmabufBefore  = countDmaBufFds();
        const int threadsBefore = countMesaDriverThreads();
        REQUIRE(driBefore >= 0);
        REQUIRE(dmabufBefore >= 0);
        REQUIRE(threadsBefore >= 0);

        std::unique_ptr<RenderProbe> dec;
        bool                         opened          = false;
        EGLContext                   ctxAfterOpen    = EGL_NO_CONTEXT;
        EGLContext                   ctxAfterRender  = EGL_NO_CONTEXT;
        EGLContext                   ctxAfterDestroy = EGL_NO_CONTEXT;

        // Thread 1 (simulates wek:main): open() must unbind before returning.
        std::thread([&] {
            dec          = std::make_unique<RenderProbe>(64, 64);
            opened       = dec->open("/var/empty/wek-no-such-video.mp4");
            ctxAfterOpen = eglGetCurrentContext();
        }).join();

        if (! opened) {
            dec.reset();
            MESSAGE("skipped: no usable GPU render node (EGL/GBM init failed)");
            return;
        }

        // Thread 2 (simulates wek:render): renderFrame() must bind cleanly and
        // unbind before returning.
        std::thread([&] {
            dec->renderOnce();
            ctxAfterRender = eglGetCurrentContext();
        }).join();

        // Thread 3 (simulates wek:reaper): ~HWVideoTextureDecoder() must bind,
        // tear down mpv + GL + EGL cleanly, and leave nothing bound.
        std::thread([&] {
            dec.reset();
            ctxAfterDestroy = eglGetCurrentContext();
        }).join();

        CHECK(ctxAfterOpen == EGL_NO_CONTEXT);
        CHECK(ctxAfterRender == EGL_NO_CONTEXT);
        CHECK(ctxAfterDestroy == EGL_NO_CONTEXT);
        CHECK(countDriRenderFds() == driBefore);
        CHECK(countDmaBufFds() == dmabufBefore);
        CHECK(countMesaDriverThreads() == threadsBefore);
    }

    TEST_CASE("open does not emit spurious drmprime-overlay DRM resource errors") {
        ::unsetenv("WEK_HW_DECODE_DRI_PATH");

        ScopedHwErrorLogCapture logs;
        bool                    opened = false;
        {
            RenderProbe dec(64, 64);
            opened = dec.open("/var/empty/wek-no-such-video.mp4");
            if (opened) (void)dec.hasNewFrame(); // drains mpv's queued log events
        }

        if (! opened) {
            MESSAGE("skipped: no usable GPU render node (EGL/GBM init failed)");
            return;
        }

        for (const auto& line : logs.errors) {
            CAPTURE(line);
            CHECK(line.find("drmprime-overlay") == std::string::npos);
            CHECK(line.find("Cannot retrieve DRM resources") == std::string::npos);
            CHECK(line.find("Failed to retrieve DRM atomic context") == std::string::npos);
        }
    }
}

TEST_SUITE("HWVideoTextureDecoder EGL lifecycle") {
    TEST_CASE("ScopedEglContext binds on construction and unbinds on scope exit") {
        auto* const fakeDpy = reinterpret_cast<EGLDisplay>(static_cast<std::uintptr_t>(0x100));
        auto* const fakeCtx = reinterpret_cast<EGLContext>(static_cast<std::uintptr_t>(0x200));

        std::vector<std::pair<EGLDisplay, EGLContext>> calls;
        auto makeCurrent = [&](EGLDisplay d, EGLContext c) {
            calls.emplace_back(d, c);
            return true;
        };

        {
            ScopedEglContext guard(fakeDpy, fakeCtx, makeCurrent);
            CHECK(guard.bound());
            REQUIRE(calls.size() == 1);
            CHECK(calls[0].first == fakeDpy);
            CHECK(calls[0].second == fakeCtx);
        }

        REQUIRE(calls.size() == 2);
        CHECK(calls[1].first == fakeDpy);
        CHECK(calls[1].second == nullptr);
    }

    TEST_CASE("ScopedEglContext unbinds on early return") {
        auto* const fakeDpy = reinterpret_cast<EGLDisplay>(static_cast<std::uintptr_t>(0x100));
        auto* const fakeCtx = reinterpret_cast<EGLContext>(static_cast<std::uintptr_t>(0x200));

        std::vector<std::pair<EGLDisplay, EGLContext>> calls;
        auto makeCurrent = [&](EGLDisplay d, EGLContext c) {
            calls.emplace_back(d, c);
            return true;
        };

        auto earlyExit = [&]() -> bool {
            ScopedEglContext guard(fakeDpy, fakeCtx, makeCurrent);
            if (guard.bound()) return false;
            return true;
        };

        CHECK_FALSE(earlyExit());
        REQUIRE(calls.size() == 2);
        CHECK(calls[0].second == fakeCtx);
        CHECK(calls[1].second == nullptr);
    }

    TEST_CASE("ScopedEglContext release() unbinds once and destructor does not double-unbind") {
        auto* const fakeDpy = reinterpret_cast<EGLDisplay>(static_cast<std::uintptr_t>(0x100));
        auto* const fakeCtx = reinterpret_cast<EGLContext>(static_cast<std::uintptr_t>(0x200));

        std::vector<std::pair<EGLDisplay, EGLContext>> calls;
        auto makeCurrent = [&](EGLDisplay d, EGLContext c) {
            calls.emplace_back(d, c);
            return true;
        };

        {
            ScopedEglContext guard(fakeDpy, fakeCtx, makeCurrent);
            REQUIRE(guard.bound());
            guard.release();
            CHECK_FALSE(guard.bound());
            CHECK(calls.size() == 2);
            guard.release();
            CHECK(calls.size() == 2);
        }

        CHECK(calls.size() == 2);
    }

    TEST_CASE("ScopedEglContext does not unbind when initial makeCurrent fails") {
        auto* const fakeDpy = reinterpret_cast<EGLDisplay>(static_cast<std::uintptr_t>(0x100));
        auto* const fakeCtx = reinterpret_cast<EGLContext>(static_cast<std::uintptr_t>(0x200));

        std::vector<std::pair<EGLDisplay, EGLContext>> calls;
        auto makeCurrent = [&](EGLDisplay d, EGLContext c) {
            calls.emplace_back(d, c);
            return false;
        };

        {
            ScopedEglContext guard(fakeDpy, fakeCtx, makeCurrent);
            CHECK_FALSE(guard.bound());
        }

        REQUIRE(calls.size() == 1);
        CHECK(calls[0].second == fakeCtx);
    }

    TEST_CASE("ScopedEglContext is a no-op when display or context is null") {
        auto* const fakeDpy = reinterpret_cast<EGLDisplay>(static_cast<std::uintptr_t>(0x100));
        auto* const fakeCtx = reinterpret_cast<EGLContext>(static_cast<std::uintptr_t>(0x200));

        int  callCount   = 0;
        auto makeCurrent = [&](EGLDisplay, EGLContext) {
            ++callCount;
            return true;
        };

        {
            ScopedEglContext g1(nullptr, fakeCtx, makeCurrent);
            ScopedEglContext g2(fakeDpy, nullptr, makeCurrent);
            ScopedEglContext g3(nullptr, nullptr, makeCurrent);
            CHECK_FALSE(g1.bound());
            CHECK_FALSE(g2.bound());
            CHECK_FALSE(g3.bound());
        }

        CHECK(callCount == 0);
    }

    TEST_CASE("teardownHwVideoDecoder binds EGL before mpv_render_context_free and tears down in "
              "order") {
        auto* fakeDpy = reinterpret_cast<EGLDisplay>(static_cast<std::uintptr_t>(0x100));
        auto* fakeCtx = reinterpret_cast<EGLContext>(static_cast<std::uintptr_t>(0x200));

        std::vector<std::string> log;
        HwVideoTeardownOps       ops;
        ops.makeCurrent = [&](EGLDisplay d, EGLContext c) {
            CHECK(d == fakeDpy);
            log.push_back(c != nullptr ? "bind" : "unbind");
            return true;
        };
        ops.freeMpvRenderCtx = [&] {
            log.push_back("freeMpvRenderCtx");
        };
        ops.cleanupGL = [&] {
            log.push_back("cleanupGL");
        };
        ops.terminateMpv = [&] {
            log.push_back("terminateMpv");
        };
        ops.destroyContext = [&](EGLDisplay d, EGLContext c) {
            CHECK(d == fakeDpy);
            CHECK(c == fakeCtx);
            log.push_back("destroyContext");
        };
        ops.terminateDisplay = [&](EGLDisplay d) {
            CHECK(d == fakeDpy);
            log.push_back("terminateDisplay");
        };
        ops.releaseThread = [&] {
            log.push_back("releaseThread");
        };
        ops.destroyGbm = [&] {
            log.push_back("destroyGbm");
        };
        ops.closeFds = [&] {
            log.push_back("closeFds");
        };

        teardownHwVideoDecoder(fakeDpy, fakeCtx, ops);

        const std::vector<std::string> expected {
            "bind",           "freeMpvRenderCtx", "cleanupGL",     "unbind",     "terminateMpv",
            "destroyContext", "terminateDisplay", "releaseThread", "destroyGbm", "closeFds",
        };
        CHECK(log == expected);
        CHECK(fakeDpy == nullptr);
        CHECK(fakeCtx == nullptr);
    }

    TEST_CASE("teardownHwVideoDecoder skips cleanupGL and unbind when bind fails, still tears "
              "down") {
        auto* fakeDpy = reinterpret_cast<EGLDisplay>(static_cast<std::uintptr_t>(0x100));
        auto* fakeCtx = reinterpret_cast<EGLContext>(static_cast<std::uintptr_t>(0x200));

        std::vector<std::string> log;
        HwVideoTeardownOps       ops;
        ops.makeCurrent = [&](EGLDisplay, EGLContext c) {
            log.push_back(c != nullptr ? "bind_failed" : "unexpected_unbind");
            return false;
        };
        ops.freeMpvRenderCtx = [&] {
            log.push_back("freeMpvRenderCtx");
        };
        ops.cleanupGL = [&] {
            log.push_back("cleanupGL");
        };
        ops.terminateMpv = [&] {
            log.push_back("terminateMpv");
        };
        ops.destroyContext = [&](EGLDisplay, EGLContext) {
            log.push_back("destroyContext");
        };
        ops.terminateDisplay = [&](EGLDisplay) {
            log.push_back("terminateDisplay");
        };
        ops.releaseThread = [&] {
            log.push_back("releaseThread");
        };
        ops.destroyGbm = [&] {
            log.push_back("destroyGbm");
        };
        ops.closeFds = [&] {
            log.push_back("closeFds");
        };

        teardownHwVideoDecoder(fakeDpy, fakeCtx, ops);

        const std::vector<std::string> expected {
            "bind_failed",      "freeMpvRenderCtx", "terminateMpv", "destroyContext",
            "terminateDisplay", "releaseThread",    "destroyGbm",   "closeFds",
        };
        CHECK(log == expected);
        CHECK(fakeDpy == nullptr);
        CHECK(fakeCtx == nullptr);
    }

    TEST_CASE("teardownHwVideoDecoder with no EGL display skips EGL calls and frees remaining "
              "resources") {
        EGLDisplay fakeDpy = nullptr;
        EGLContext fakeCtx = nullptr;

        std::vector<std::string> log;
        HwVideoTeardownOps       ops;
        ops.makeCurrent = [&](EGLDisplay, EGLContext) {
            log.push_back("unexpected_makeCurrent");
            return true;
        };
        ops.freeMpvRenderCtx = [&] {
            log.push_back("freeMpvRenderCtx");
        };
        ops.cleanupGL = [&] {
            log.push_back("cleanupGL");
        };
        ops.terminateMpv = [&] {
            log.push_back("terminateMpv");
        };
        ops.destroyContext = [&](EGLDisplay, EGLContext) {
            log.push_back("destroyContext");
        };
        ops.terminateDisplay = [&](EGLDisplay) {
            log.push_back("terminateDisplay");
        };
        ops.releaseThread = [&] {
            log.push_back("releaseThread");
        };
        ops.destroyGbm = [&] {
            log.push_back("destroyGbm");
        };
        ops.closeFds = [&] {
            log.push_back("closeFds");
        };

        teardownHwVideoDecoder(fakeDpy, fakeCtx, ops);

        const std::vector<std::string> expected {
            "freeMpvRenderCtx",
            "terminateMpv",
            "destroyGbm",
            "closeFds",
        };
        CHECK(log == expected);
    }

    TEST_CASE("hwDecodeInteropFor and hwDecodeUsesDrmRenderNode match the node kernel driver") {
        CHECK(std::string(hwDecodeInteropFor("nvidia")) == "cuda");
        CHECK_FALSE(hwDecodeUsesDrmRenderNode("nvidia"));

        for (const char* drv : { "amdgpu", "i915", "xe", "" }) {
            CAPTURE(drv);
            CHECK(std::string(hwDecodeInteropFor(drv)) == "vaapi");
            CHECK(hwDecodeUsesDrmRenderNode(drv));
        }
    }
}

// ─────────────────────────────────────────────────────────────────────────────
// Render node order
//
// initEGL takes the first node that brings up EGL.  Which one that is decides
// whether hardware decoding works at all: on a laptop with an integrated GPU
// and an NVIDIA card the directory can list the NVIDIA node first, where
// VA-API never initializes.
// ─────────────────────────────────────────────────────────────────────────────

TEST_SUITE("HWVideoTextureDecoder render node order") {
    TEST_CASE("the NVIDIA node goes after one that can do VA-API") {
        std::vector<HwDecodeRenderNode> nodes {
            { "/dev/dri/renderD128", "nvidia" },
            { "/dev/dri/renderD129", "i915" },
        };
        sortHwDecodeRenderNodes(nodes);
        REQUIRE(nodes.size() == 2);
        CHECK(nodes[0].driver == "i915");
        CHECK(nodes[1].driver == "nvidia");
    }

    TEST_CASE("nodes are tried by name, not in the order the directory lists them") {
        std::vector<HwDecodeRenderNode> nodes {
            { "/dev/dri/renderD130", "amdgpu" },
            { "/dev/dri/renderD128", "i915" },
            { "/dev/dri/renderD129", "" },
        };
        sortHwDecodeRenderNodes(nodes);
        REQUIRE(nodes.size() == 3);
        CHECK(nodes[0].path.filename() == "renderD128");
        CHECK(nodes[1].path.filename() == "renderD129");
        CHECK(nodes[2].path.filename() == "renderD130");
    }

    TEST_CASE("a node with an unknown driver still goes before NVIDIA") {
        std::vector<HwDecodeRenderNode> nodes {
            { "/dev/dri/renderD128", "nvidia" },
            { "/dev/dri/renderD129", "" },
        };
        sortHwDecodeRenderNodes(nodes);
        CHECK(nodes[0].path.filename() == "renderD129");
        CHECK(nodes[1].path.filename() == "renderD128");
    }

    TEST_CASE("NVIDIA alone is still tried") {
        std::vector<HwDecodeRenderNode> nodes { { "/dev/dri/renderD128", "nvidia" } };
        sortHwDecodeRenderNodes(nodes);
        REQUIRE(nodes.size() == 1);
        CHECK(nodes[0].driver == "nvidia");
    }

    TEST_CASE("hwDecodeKernelDriver reads the driver link under sysfs") {
        fs::path sys    = makeTempDir("sys");
        fs::path device = sys / "dev" / "char" / "226:129" / "device";
        fs::create_directories(device);
        // The link target need not exist; only its last component is read.
        fs::create_symlink("../../../bus/pci/drivers/nvidia", device / "driver");

        CHECK(hwDecodeKernelDriver(226, 129, sys) == "nvidia");
        CHECK(hwDecodeKernelDriver(226, 128, sys).empty());

        fs::remove_all(sys);
    }

    TEST_CASE("listHwDecodeRenderNodes keeps renderD* only, in name order") {
        fs::path tmp = makeTempDir("list");
        for (const char* name : { "renderD129", "card0", "renderD128", "by-path" }) {
            std::ofstream f(tmp / name);
            f << "fake";
        }

        const auto nodes = listHwDecodeRenderNodes(tmp);
        REQUIRE(nodes.size() == 2);
        CHECK(nodes[0].path.filename() == "renderD128");
        CHECK(nodes[1].path.filename() == "renderD129");
        // Plain files, not device nodes: no driver to report.
        CHECK(nodes[0].driver.empty());
        CHECK(nodes[1].driver.empty());

        fs::remove_all(tmp);
    }

    TEST_CASE("listHwDecodeRenderNodes on a missing directory is empty") {
        CHECK(listHwDecodeRenderNodes("/var/empty/wekde-no-such-dri").empty());
    }

    TEST_CASE("the NVIDIA driver decodes through nvdec, every other driver through VA-API") {
        CHECK(std::string(hwDecodeHwdecFor("nvidia")) == "nvdec");
        CHECK(std::string(hwDecodeHwdecFor("i915")) == "vaapi");
        CHECK(std::string(hwDecodeHwdecFor("xe")) == "vaapi");
        CHECK(std::string(hwDecodeHwdecFor("amdgpu")) == "vaapi");
        // Unknown driver (no sysfs entry): VA-API, never a fall-through to nvdec.
        CHECK(std::string(hwDecodeHwdecFor("")) == "vaapi");
    }
}

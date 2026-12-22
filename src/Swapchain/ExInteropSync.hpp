#pragma once
#include "TripleSwapchain.hpp"

#include <string_view>

namespace wallpaper
{

// The semaphore traffic of one submit that renders into an exported
// ex-swapchain image.  See TripleSwapchain for what each semaphore orders.
struct ExSubmitSync {
    bool wait_release { false };
    bool wait_render_done { false };
    bool signal_render_done { false };
    // Publish the image only once this submit has finished on the GPU.  A submit
    // that drains render-done also signals it again.  The consumer waits on that
    // same semaphore as soon as it gets the image, and nothing orders its wait
    // behind the drain: if it runs first it takes the signal the drain is waiting
    // for, the submit never finishes, and everything behind it on either side
    // hangs (a binary semaphore may have only one queue waiting on it at a time).
    bool finish_before_publish { false };
};

inline ExSubmitSync PlanExSubmitSync(ExInprogressWait wait, bool interop_sync) {
    if (! interop_sync) return {};
    return ExSubmitSync {
        .wait_release          = wait == ExInprogressWait::Release,
        .wait_render_done      = wait == ExInprogressWait::DrainRenderDone,
        .signal_render_done    = true,
        .finish_before_publish = wait == ExInprogressWait::DrainRenderDone,
    };
}

// Whether the ex-swapchain hands images over with semaphores.  The GL side
// decides, since it has to import them: without GL_EXT_semaphore_fd the render
// thread would wait on releases nobody can signal.  WEKDE_INTEROP_SYNC=0 turns
// it off, to tell a synchronisation fault from anything else on a given driver.
inline bool InteropSyncEnabled(bool gl_can_import_semaphores, const char* env) {
    return gl_can_import_semaphores && ! (env && std::string_view(env) == "0");
}

// Whether an image's imported semaphores can be used.  An fd that was held
// must have imported to a nonzero GL semaphore; an fd never exported (an
// unsynchronised swapchain) needs nothing.  With one half missing the pair is
// half synchronised: a missing release import leaves the renderer waiting on a
// release nobody signals, a missing render-done import leaves it signalling
// render-done twice with nothing consuming the first.
inline bool ExSemaphoreImportsUsable(bool render_done_held, unsigned render_done_sem,
                                     bool release_held, unsigned release_sem) {
    return (! render_done_held || render_done_sem != 0) && (! release_held || release_sem != 0);
}

// How the consumer turns interop sync off for a swapchain that already handed
// out semaphores.  Once off, the renderer stops waiting on and signalling them,
// and the consumer must stop too: it asks interopSyncDisabled() before using
// any of that swapchain's semaphores.
class InteropSyncControl {
public:
    virtual ~InteropSyncControl()            = default;
    virtual void disableInteropSync()        = 0;
    virtual bool interopSyncDisabled() const = 0;
};

} // namespace wallpaper

#pragma once
#include <pulse/def.h>

namespace wallpaper
{
namespace audio
{

// Waits for a PulseAudio context that is still connecting to settle.
// Returns true once it is READY and false once it is FAILED or TERMINATED.
// The caller owns the dead context in the false case: nothing else will ever
// release it, and the threaded mainloop started for it has to be stopped too.
//
// `ctxState` reports pa_context_get_state; `waitOnce` blocks until the next
// signal (pa_threaded_mainloop_wait).
template<class CtxState, class WaitOnce>
bool WaitForContextReady(CtxState ctxState, WaitOnce waitOnce) {
    while (true) {
        const pa_context_state_t st = ctxState();
        if (st == PA_CONTEXT_READY) return true;
        if (st == PA_CONTEXT_FAILED || st == PA_CONTEXT_TERMINATED) return false;
        waitOnce();
    }
}

} // namespace audio
} // namespace wallpaper

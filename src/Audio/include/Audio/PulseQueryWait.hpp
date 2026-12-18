#pragma once
#include <pulse/def.h>

namespace wallpaper
{
namespace audio
{

// Waits for a PulseAudio query callback to report completion, giving up when
// the operation is no longer running.  When the context dies mid-query,
// libpulse cancels the pending operation without ever calling its callback,
// so `done` stays false for good; the context-state callback still wakes the
// waiter once, and this is what lets it notice and leave instead of parking
// again.
//
// `opState` reports the operation's state (pa_operation_get_state); only
// PA_OPERATION_RUNNING keeps the wait going.  `waitOnce` blocks until the next
// signal (pa_threaded_mainloop_wait).  Returns whether the callback ran.
template<class OpState, class WaitOnce>
bool WaitForQueryDone(const bool& done, OpState opState, WaitOnce waitOnce) {
    while (! done && opState() == PA_OPERATION_RUNNING) waitOnce();
    return done;
}

} // namespace audio
} // namespace wallpaper

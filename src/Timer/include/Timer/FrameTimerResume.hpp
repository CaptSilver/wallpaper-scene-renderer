#pragma once

namespace wallpaper
{

// A renderer rebuild wraps itself in Stop()/Run().  An unconditional Run()
// restarts a scene that was paused while the rebuild was queued, and nothing
// pauses it again.  play() restarts a paused scene instead.
template<typename Timer>
void RunUnlessStopped(Timer& timer, bool stopped) {
    if (! stopped) timer.Run();
}

} // namespace wallpaper

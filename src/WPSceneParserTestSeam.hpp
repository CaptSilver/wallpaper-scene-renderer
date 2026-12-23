#pragma once

#include <atomic>

// Test seam for WPSceneParser::Parse's exception boundary.  Misshapen JSON can
// only reach the throws that sit before the process-global subsystems come up,
// so the release path needs a way to throw after init and after release, and to
// count how many times the subsystems were released.  releaseCount is atomic
// because every screen parses on its own thread.
namespace wallpaper
{
struct ParseTestSeam {
    void (*afterSubsystemsUp)() = nullptr;
    void (*afterRelease)()      = nullptr;
    std::atomic<int> releaseCount { 0 };
};
extern ParseTestSeam g_parseTestSeam;
} // namespace wallpaper

#pragma once

// Flips the paused state and drives the target's frame timer to match.
// Kept out of key_callback so it can be tested without a GLFW window.
template<typename Target>
bool TogglePause(Target& target, bool paused) {
    const bool now_paused = ! paused;
    if (now_paused)
        target.pause();
    else
        target.play();
    return now_paused;
}

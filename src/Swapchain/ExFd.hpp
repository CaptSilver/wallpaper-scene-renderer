#pragma once
#include "ExSwapchain.hpp"

#include <unistd.h>

namespace wallpaper
{

// The fds of an exported image (its memory and its two semaphores) have one
// owner at a time, and -1 means that holder has none.  0 is a real fd.

inline bool HoldsFd(int fd) { return fd >= 0; }

// Closes `fd` if it is held and leaves -1, for a holder giving up an fd that
// nobody took over.
inline void CloseHeldFd(int& fd) {
    if (HoldsFd(fd)) close(fd);
    fd = -1;
}

// Whether GL can import the handle's memory: it needs the fd and its size.
inline bool ExHandleImportable(const ExHandle& handle) {
    return HoldsFd(handle.fd) && handle.size != 0;
}

// After glImportMemoryFdEXT: whether the fd is still the caller's to close.
// Only a validation error (INVALID_VALUE / INVALID_OPERATION) is raised before
// GL takes the fd.  Anything later, a driver-level rejection included, has
// already consumed it, so closing then would close an unrelated reused fd.
// INVALID_ENUM is a spurious error NVIDIA raises on a good import.
inline bool ImportLeavesFdWithCaller(unsigned glError) {
    constexpr unsigned kInvalidValue     = 0x0501;
    constexpr unsigned kInvalidOperation = 0x0502;
    return glError == kInvalidValue || glError == kInvalidOperation;
}

// Importing takes a handle's fds, so a handle that still holds one under an id
// that is already imported is a new image: the renderer rebuilt its swapchain
// (device-lost recovery, an HDR switch) and reused the id.  The old import then
// refers to the replaced swapchain and has to go.
inline bool ReplacesImportedImage(bool id_imported, const ExHandle& handle) {
    return id_imported && HoldsFd(handle.fd);
}

inline bool ReplacesImportedSemaphores(bool id_imported, const ExHandle& handle) {
    return id_imported && (HoldsFd(handle.render_done_fd) || HoldsFd(handle.release_fd));
}

} // namespace wallpaper

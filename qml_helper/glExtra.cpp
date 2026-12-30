#include "glExtra.hpp"
#include "Swapchain/ExFd.hpp"
#include <glad/glad.h>
#include <unordered_map>
#include <vector>
#include "Utils/Logging.h"

#include <QtGui/QOpenGLContext>
#include <QtGui/QOffscreenSurface>
#include <QtGui/QSurfaceFormat>

using namespace wallpaper;

#define CHECK_GL_ERROR_IF_DEBUG() CheckGlError(__SHORT_FILE__, __FUNCTION__, __LINE__);

namespace
{
inline char const* GLErrorToStr(GLenum const err) noexcept {
#define Enum_GLError(glerr) \
    case glerr: return #glerr;

    switch (err) {
        // opengl 2
        Enum_GLError(GL_NO_ERROR);
        Enum_GLError(GL_INVALID_ENUM);
        Enum_GLError(GL_INVALID_VALUE);
        Enum_GLError(GL_INVALID_OPERATION);
        Enum_GLError(GL_OUT_OF_MEMORY);
        // opengl 3 errors (1)
        Enum_GLError(GL_INVALID_FRAMEBUFFER_OPERATION);
    default: return "Unknown GLError";
    }
#undef Enum_GLError
}

inline void drainGlErrors() {
    while (glGetError() != GL_NO_ERROR) {
    }
}

inline void CheckGlError(const char* file, const char* func, int line) {
    int err = glGetError();
    if (err != 0) {
        WallpaperLog(LOGLEVEL_ERROR, file, line, "%s(%d) at %s", GLErrorToStr(err), err, func);
    }
}
} // namespace

class GlExtra::impl {
public:
    bool                                       test;
    std::array<std::uint8_t, GL_UUID_SIZE_EXT> uuid;
    // Memory object backing each texture made by genExTexture().  It keeps the imported Vulkan
    // allocation alive even after the texture is gone, so deleteTexture() frees it as well.
    std::unordered_map<uint, uint> tex_memory;
};

GlExtra::GlExtra(): pImpl(std::make_unique<impl>()) {}
GlExtra::~GlExtra() {
    delete m_surface;
    delete m_shared_ctx;
}

static std::array<std::uint8_t, GL_UUID_SIZE_EXT> getUUID() {
    int32_t num_device = 0;
    glGetIntegerv(GL_NUM_DEVICE_UUIDS_EXT, &num_device);

    GLubyte uuid[GL_UUID_SIZE_EXT] = { 0 };
    glGetUnsignedBytei_vEXT(GL_DEVICE_UUID_EXT, 0, uuid);
    std::array<std::uint8_t, GL_UUID_SIZE_EXT> result;
    std::copy(std::begin(uuid), std::end(uuid), result.begin());
    return result;
}

bool GlExtra::init(void* get_proc_address(const char*)) {
    do {
        if (inited) break;
        if (! gladLoadGLLoader((GLADloadproc)get_proc_address)) {
            LOG_ERROR("gl: Failed to initialize GLAD");
            break;
        }
        LOG_INFO("gl: OpenGL version %d.%d loaded", GLVersion.major, GLVersion.minor);
        if (! (GLAD_GL_EXT_memory_object && GLAD_GL_EXT_semaphore)) {
            LOG_ERROR("gl: EXT_memory_object not available");
            break;
        }
        bool is_low_gl = ! GLAD_GL_VERSION_4_2 && ! GLAD_GL_ES_VERSION_3_0;
        if (is_low_gl) {
            LOG_INFO("gl: Context is GL %d.%d, attempting shared GL 4.2 context",
                     GLVersion.major,
                     GLVersion.minor);

            // Try to create a shared GL 4.2+ context for external memory operations
            QOpenGLContext* current = QOpenGLContext::currentContext();
            if (current) {
                auto* ctx = new QOpenGLContext();
                // Use the parent context's format as base, just bump version
                QSurfaceFormat fmt = current->format();
                fmt.setVersion(4, 2);
                ctx->setFormat(fmt);
                ctx->setShareContext(current);
                if (ctx->create()) {
                    auto actual = ctx->format();
                    LOG_INFO("gl: Shared context created: GL %d.%d",
                             actual.majorVersion(),
                             actual.minorVersion());

                    auto* surface = new QOffscreenSurface();
                    surface->setFormat(actual);
                    surface->create();

                    // Switch to new context to re-init GLAD with 4.2+ functions
                    if (ctx->makeCurrent(surface)) {
                        if (gladLoadGLLoader((GLADloadproc)get_proc_address)) {
                            LOG_INFO("gl: GLAD reloaded with GL %d.%d",
                                     GLVersion.major,
                                     GLVersion.minor);
                            m_shared_ctx     = ctx;
                            m_surface        = surface;
                            m_use_shared_ctx = true;
                            is_low_gl        = false;
                        } else {
                            LOG_ERROR("gl: Failed to reload GLAD on shared context");
                        }
                        // Switch back to Plasma context
                        current->makeCurrent(current->surface());
                    } else {
                        LOG_ERROR("gl: Failed to makeCurrent on shared context");
                    }

                    if (! m_use_shared_ctx) {
                        delete surface;
                        delete ctx;
                    }
                } else {
                    LOG_INFO("gl: Shared GL 4.2 context not available, using fallback");
                    delete ctx;
                }
            }
        }

        m_is_low_gl = is_low_gl;
        pImpl->uuid = getUUID();

        std::string gl_verdor_name { (const char*)glGetString(GL_VENDOR) };
        LOG_INFO("gl: OpenGL vendor string: %s", gl_verdor_name.c_str());

        if (! is_low_gl) {
            int              num { 0 };
            std::vector<int> tex_tilings;
            glGetInternalformativ(GL_TEXTURE_2D, GL_RGBA8, GL_NUM_TILING_TYPES_EXT, 1, &num);
            if (num <= 0) {
                LOG_ERROR("gl: can't get texture tiling support info");
                break;
            }
            num = std::min(num, 2);
            tex_tilings.resize(num);

            glGetInternalformativ(GL_TEXTURE_2D,
                                  GL_RGBA8,
                                  GL_TILING_TYPES_EXT,
                                  tex_tilings.size(),
                                  tex_tilings.data());
            CHECK_GL_ERROR_IF_DEBUG();

            bool support_optimal { false }, support_linear { false };
            for (auto& tiling : tex_tilings) {
                if (tiling == GL_OPTIMAL_TILING_EXT) {
                    support_optimal = true;
                } else if (tiling == GL_LINEAR_TILING_EXT) {
                    support_linear = true;
                }
            }
            if (! support_optimal && ! support_linear) {
                LOG_ERROR("gl: no supported tiling mode");
                break;
            }

            if (support_optimal) {
                m_tiling = wallpaper::TexTiling::OPTIMAL;
            } else if (support_linear) {
                m_tiling = wallpaper::TexTiling::LINEAR;
            }

            // linear, fix for amd
            // https://gitlab.freedesktop.org/mesa/mesa/-/issues/2456
            if (support_linear && gl_verdor_name.find("AMD") != std::string::npos) {
                m_tiling = wallpaper::TexTiling::LINEAR;
            }
        }
        if (m_tiling == wallpaper::TexTiling::OPTIMAL) {
            LOG_INFO("gl: external tex using optimal tiling");
        } else {
            LOG_INFO("gl: external tex using linear tiling");
        }

        inited = true;
    } while (false);

    // If we used the shared context for init, switch back to Plasma context
    if (m_use_shared_ctx) {
        QOpenGLContext* current = QOpenGLContext::currentContext();
        if (current != m_shared_ctx) {
            // Already on Plasma context
        } else if (auto* share = m_shared_ctx->shareContext()) {
            share->makeCurrent(share->surface());
        }
    }

    return inited;
}

std::span<const std::uint8_t> GlExtra::uuid() const { return pImpl->uuid; }

TexTiling GlExtra::tiling() const { return m_tiling; }

uint GlExtra::genExTexture(ExHandle& handle) {
    if (! wallpaper::ExHandleImportable(handle)) {
        LOG_ERROR("gl: invalid ExHandle (fd=%d, size=%zu)", handle.fd, handle.size);
        // Still ours, and the caller cannot tell it from one GL took.
        wallpaper::CloseHeldFd(handle.fd);
        return 0;
    }

    QOpenGLContext* prev_ctx     = nullptr;
    QSurface*       prev_surface = nullptr;

    // Switch to shared 4.2 context if available
    auto restore_context = [&] {
        if (prev_ctx && prev_surface) prev_ctx->makeCurrent(prev_surface);
    };
    if (m_use_shared_ctx && m_shared_ctx) {
        prev_ctx     = QOpenGLContext::currentContext();
        prev_surface = prev_ctx ? prev_ctx->surface() : nullptr;
        if (! m_shared_ctx->makeCurrent(m_surface)) {
            LOG_ERROR("gl: cannot make the shared context current for an external texture");
            wallpaper::CloseHeldFd(handle.fd);
            // A failed makeCurrent can leave this thread with no current context.
            restore_context();
            return 0;
        }
    }

    // Only this import's error counts, not one left from earlier calls.
    drainGlErrors();
    uint memobject, tex;
    glCreateMemoryObjectsEXT(1, &memobject);
    glImportMemoryFdEXT(memobject, handle.size, GL_HANDLE_TYPE_OPAQUE_FD_EXT, handle.fd);
    // NVIDIA generates a spurious GL_INVALID_ENUM here on both GL 3.2 and 4.x contexts, so
    // the error only decides who owns the fd, not whether the import worked.
    const GLenum import_err = glGetError();
    if (wallpaper::ImportLeavesFdWithCaller(import_err)) wallpaper::CloseHeldFd(handle.fd);
    // Otherwise GL took the fd, even if the driver then rejected the memory.
    handle.fd = -1;

    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);

    // GL_TEXTURE_TILING_EXT requires GL 4.2+ — skip on low GL to avoid GL_INVALID_ENUM
    if (! m_is_low_gl) {
        glTexParameteri(
            GL_TEXTURE_2D,
            GL_TEXTURE_TILING_EXT,
            (m_tiling == TexTiling::OPTIMAL ? GL_OPTIMAL_TILING_EXT : GL_LINEAR_TILING_EXT));
        CHECK_GL_ERROR_IF_DEBUG()
    }

    GLenum gl_fmt = handle.gl_format ? handle.gl_format : GL_RGBA8;
    glTexStorageMem2DEXT(GL_TEXTURE_2D, 1, gl_fmt, handle.width, handle.height, memobject, 0);
    const GLenum storage_err = glGetError();
    glBindTexture(GL_TEXTURE_2D, 0);

    if (storage_err != GL_NO_ERROR || ! glIsTexture(tex)) {
        LOG_ERROR("gl: importing the external texture failed (import: %s, storage: %s)",
                  GLErrorToStr(import_err),
                  GLErrorToStr(storage_err));
        glDeleteTextures(1, &tex);
        glDeleteMemoryObjectsEXT(1, &memobject);
        restore_context();
        return 0;
    }
    pImpl->tex_memory[tex] = memobject;

    restore_context();
    return tex;
}

bool GlExtra::hasSemaphoreFd() const { return inited && GLAD_GL_EXT_semaphore_fd; }

uint GlExtra::importSemaphore(int& fd) {
    if (! wallpaper::HoldsFd(fd)) return 0;
    // Only this import's error counts, not one left from earlier calls.
    drainGlErrors();
    uint sem { 0 };
    glGenSemaphoresEXT(1, &sem);
    glImportSemaphoreFdEXT(sem, GL_HANDLE_TYPE_OPAQUE_FD_EXT, fd);
    if (glGetError() != GL_NO_ERROR || ! glIsSemaphoreEXT(sem)) {
        LOG_ERROR("gl: importing a renderer semaphore failed");
        glDeleteSemaphoresEXT(1, &sem);
        // Only a successful import hands the fd to GL (EXT_external_objects_fd),
        // so after a failed one it is still ours to close.
        wallpaper::CloseHeldFd(fd);
        return 0;
    }
    fd = -1; // GL owns it now
    return sem;
}

// The renderer leaves exported images in VK_IMAGE_LAYOUT_GENERAL (FinPass).
void GlExtra::waitSemaphore(uint sem, uint tex) {
    // Only this semaphore op's error counts, not one left from earlier Qt Quick calls.
    drainGlErrors();
    const GLenum  layout = GL_LAYOUT_GENERAL_EXT;
    const GLuint  count  = tex ? 1u : 0u;
    const GLuint* texPtr = tex ? &tex : nullptr;
    const GLenum* layPtr = tex ? &layout : nullptr;
    glWaitSemaphoreEXT(sem, 0, nullptr, count, texPtr, layPtr);
    CHECK_GL_ERROR_IF_DEBUG();
}

void GlExtra::signalSemaphore(uint sem, uint tex) {
    // Only this semaphore op's error counts, not one left from earlier Qt Quick calls.
    drainGlErrors();
    const GLenum  layout = GL_LAYOUT_GENERAL_EXT;
    const GLuint  count  = tex ? 1u : 0u;
    const GLuint* texPtr = tex ? &tex : nullptr;
    const GLenum* layPtr = tex ? &layout : nullptr;
    glSignalSemaphoreEXT(sem, 0, nullptr, count, texPtr, layPtr);
    glFlush();
    CHECK_GL_ERROR_IF_DEBUG();
}

void GlExtra::deleteSemaphore(uint sem) {
    if (sem) glDeleteSemaphoresEXT(1, &sem);
}

void GlExtra::deleteTexture(uint tex) {
    glDeleteTextures(1, &tex);
    CHECK_GL_ERROR_IF_DEBUG();

    // Texture first, then its memory object: EXT_memory_object does not promise that a
    // texture's storage outlives the memory object it was created from.
    if (auto it = pImpl->tex_memory.find(tex); it != pImpl->tex_memory.end()) {
        glDeleteMemoryObjectsEXT(1, &it->second);
        CHECK_GL_ERROR_IF_DEBUG();
        pImpl->tex_memory.erase(it);
    }
}

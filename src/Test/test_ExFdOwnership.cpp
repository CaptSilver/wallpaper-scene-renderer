#include <doctest.h>

#include "glExtra.hpp"
#include "Utils/Logging.h"

#include <glad/glad.h>

#include <cerrno>
#include <deque>
#include <fcntl.h>
#include <string>
#include <unistd.h>
#include <vector>

using wallpaper::ExHandle;

namespace
{

// A real fd to hand around; the other end of the pipe is closed straight away.
int makeFd() {
    int p[2];
    REQUIRE(pipe(p) == 0);
    close(p[1]);
    return p[0];
}

bool isOpen(int fd) { return fcntl(fd, F_GETFD) != -1 || errno != EBADF; }

struct FakeGladSemaphoreState {
    std::deque<GLenum> errors;
    GLenum             errorToEmitOnCall { GL_NO_ERROR };
    bool               waitCalled { false };
    bool               signalCalled { false };
    bool               flushCalled { false };
    std::size_t        errorsRemainingAtCall { 999 };
    GLuint             sem { 0 };
    GLuint             numBufs { 999 };
    const GLuint*      bufsPtr { nullptr };
    GLuint             numTex { 999 };
    const GLuint*      texPtr { nullptr };
    GLuint             texValue { 0 };
    const GLenum*      layoutPtr { nullptr };
    GLenum             layoutValue { 0 };
};

FakeGladSemaphoreState* g_fakeGlad = nullptr;

GLenum APIENTRY fakeGlGetError() {
    if (! g_fakeGlad || g_fakeGlad->errors.empty()) return GL_NO_ERROR;
    const GLenum err = g_fakeGlad->errors.front();
    g_fakeGlad->errors.pop_front();
    return err;
}

void APIENTRY fakeGlWaitSemaphoreEXT(GLuint semaphore, GLuint numBufferBarriers,
                                     const GLuint* buffers, GLuint numTextureBarriers,
                                     const GLuint* textures, const GLenum* srcLayouts) {
    if (! g_fakeGlad) return;
    g_fakeGlad->waitCalled            = true;
    g_fakeGlad->errorsRemainingAtCall = g_fakeGlad->errors.size();
    g_fakeGlad->sem                   = semaphore;
    g_fakeGlad->numBufs               = numBufferBarriers;
    g_fakeGlad->bufsPtr               = buffers;
    g_fakeGlad->numTex                = numTextureBarriers;
    g_fakeGlad->texPtr                = textures;
    g_fakeGlad->texValue              = textures ? *textures : 0;
    g_fakeGlad->layoutPtr             = srcLayouts;
    g_fakeGlad->layoutValue           = srcLayouts ? *srcLayouts : 0;
    if (g_fakeGlad->errorToEmitOnCall != GL_NO_ERROR)
        g_fakeGlad->errors.push_back(g_fakeGlad->errorToEmitOnCall);
}

void APIENTRY fakeGlSignalSemaphoreEXT(GLuint semaphore, GLuint numBufferBarriers,
                                       const GLuint* buffers, GLuint numTextureBarriers,
                                       const GLuint* textures, const GLenum* dstLayouts) {
    if (! g_fakeGlad) return;
    g_fakeGlad->signalCalled          = true;
    g_fakeGlad->errorsRemainingAtCall = g_fakeGlad->errors.size();
    g_fakeGlad->sem                   = semaphore;
    g_fakeGlad->numBufs               = numBufferBarriers;
    g_fakeGlad->bufsPtr               = buffers;
    g_fakeGlad->numTex                = numTextureBarriers;
    g_fakeGlad->texPtr                = textures;
    g_fakeGlad->texValue              = textures ? *textures : 0;
    g_fakeGlad->layoutPtr             = dstLayouts;
    g_fakeGlad->layoutValue           = dstLayouts ? *dstLayouts : 0;
    if (g_fakeGlad->errorToEmitOnCall != GL_NO_ERROR)
        g_fakeGlad->errors.push_back(g_fakeGlad->errorToEmitOnCall);
}

void APIENTRY fakeGlFlush() {
    if (g_fakeGlad) g_fakeGlad->flushCalled = true;
}

struct ScopedFakeGladSemaphores {
    FakeGladSemaphoreState      state;
    PFNGLGETERRORPROC           savedGetError;
    PFNGLWAITSEMAPHOREEXTPROC   savedWait;
    PFNGLSIGNALSEMAPHOREEXTPROC savedSignal;
    PFNGLFLUSHPROC              savedFlush;

    ScopedFakeGladSemaphores()
        : savedGetError(glad_glGetError),
          savedWait(glad_glWaitSemaphoreEXT),
          savedSignal(glad_glSignalSemaphoreEXT),
          savedFlush(glad_glFlush) {
        g_fakeGlad                = &state;
        glad_glGetError           = &fakeGlGetError;
        glad_glWaitSemaphoreEXT   = &fakeGlWaitSemaphoreEXT;
        glad_glSignalSemaphoreEXT = &fakeGlSignalSemaphoreEXT;
        glad_glFlush              = &fakeGlFlush;
    }

    ~ScopedFakeGladSemaphores() {
        glad_glGetError           = savedGetError;
        glad_glWaitSemaphoreEXT   = savedWait;
        glad_glSignalSemaphoreEXT = savedSignal;
        glad_glFlush              = savedFlush;
        g_fakeGlad                = nullptr;
    }
};

std::vector<std::string>* g_errorLogs = nullptr;

void captureErrorSink(int level, const char* msg) {
    if (g_errorLogs && level == LOGLEVEL_ERROR && msg) g_errorLogs->emplace_back(msg);
}

struct ScopedErrorLogCapture {
    std::vector<std::string> errors;

    ScopedErrorLogCapture() {
        g_errorLogs = &errors;
        wallpaper_log_test::setSink(&captureErrorSink);
    }

    ~ScopedErrorLogCapture() {
        wallpaper_log_test::setSink(nullptr);
        g_errorLogs = nullptr;
    }
};

} // namespace

TEST_SUITE("genExTexture fd ownership") {
    // GL takes ownership of an fd it imports, so the caller must not close it
    // afterwards; one genExTexture cannot import is still the caller's, and
    // genExTexture closes it rather than leaving it to a caller that can no
    // longer tell the two apart.
    TEST_CASE("genExTexture closes an fd it cannot import") {
        GlExtra  glex;
        ExHandle handle;
        handle.fd    = makeFd();
        handle.size  = 0; // not importable
        const int fd = handle.fd;

        CHECK(glex.genExTexture(handle) == 0);
        CHECK(handle.fd == -1);
        CHECK_FALSE(isOpen(fd));
    }
}

TEST_SUITE("GlExtra semaphore sync") {
    TEST_CASE("waitSemaphore drains pre-existing GL errors before waiting and logs nothing") {
        ScopedFakeGladSemaphores gl;
        ScopedErrorLogCapture    logs;
        gl.state.errors = { GL_INVALID_ENUM, GL_INVALID_VALUE };

        GlExtra glex;
        glex.waitSemaphore(7, 42);

        CHECK(gl.state.waitCalled);
        CHECK(gl.state.errorsRemainingAtCall == 0);
        CHECK(gl.state.sem == 7);
        CHECK(gl.state.numBufs == 0);
        CHECK(gl.state.bufsPtr == nullptr);
        CHECK(gl.state.numTex == 1);
        REQUIRE(gl.state.texPtr != nullptr);
        CHECK(gl.state.texValue == 42);
        REQUIRE(gl.state.layoutPtr != nullptr);
        CHECK(gl.state.layoutValue == GL_LAYOUT_GENERAL_EXT);
        CHECK(logs.errors.empty());
    }

    TEST_CASE("signalSemaphore drains pre-existing GL errors before signaling, flushes, and logs "
              "nothing") {
        ScopedFakeGladSemaphores gl;
        ScopedErrorLogCapture    logs;
        gl.state.errors = { GL_INVALID_ENUM, GL_INVALID_VALUE };

        GlExtra glex;
        glex.signalSemaphore(9, 42);

        CHECK(gl.state.signalCalled);
        CHECK(gl.state.flushCalled);
        CHECK(gl.state.errorsRemainingAtCall == 0);
        CHECK(gl.state.sem == 9);
        CHECK(gl.state.numBufs == 0);
        CHECK(gl.state.bufsPtr == nullptr);
        CHECK(gl.state.numTex == 1);
        REQUIRE(gl.state.texPtr != nullptr);
        CHECK(gl.state.texValue == 42);
        REQUIRE(gl.state.layoutPtr != nullptr);
        CHECK(gl.state.layoutValue == GL_LAYOUT_GENERAL_EXT);
        CHECK(logs.errors.empty());
    }

    TEST_CASE("waitSemaphore and signalSemaphore still log errors emitted by the semaphore call "
              "itself") {
        ScopedFakeGladSemaphores gl;
        ScopedErrorLogCapture    logs;
        gl.state.errorToEmitOnCall = GL_INVALID_OPERATION;

        GlExtra glex;
        glex.waitSemaphore(7, 42);
        REQUIRE(logs.errors.size() == 1);
        CHECK(logs.errors[0].find("GL_INVALID_OPERATION") != std::string::npos);
        CHECK(logs.errors[0].find("waitSemaphore") != std::string::npos);

        logs.errors.clear();
        glex.signalSemaphore(9, 42);
        REQUIRE(logs.errors.size() == 1);
        CHECK(logs.errors[0].find("GL_INVALID_OPERATION") != std::string::npos);
        CHECK(logs.errors[0].find("signalSemaphore") != std::string::npos);
    }

    TEST_CASE("tex == 0 passes null textures and null layouts to glWaitSemaphoreEXT and "
              "glSignalSemaphoreEXT") {
        ScopedFakeGladSemaphores gl;
        ScopedErrorLogCapture    logs;

        GlExtra glex;
        glex.waitSemaphore(7, 0);
        CHECK(gl.state.waitCalled);
        CHECK(gl.state.numTex == 0);
        CHECK(gl.state.texPtr == nullptr);
        CHECK(gl.state.layoutPtr == nullptr);

        gl.state = {};
        glex.signalSemaphore(9, 0);
        CHECK(gl.state.signalCalled);
        CHECK(gl.state.flushCalled);
        CHECK(gl.state.numTex == 0);
        CHECK(gl.state.texPtr == nullptr);
        CHECK(gl.state.layoutPtr == nullptr);
        CHECK(logs.errors.empty());
    }
}

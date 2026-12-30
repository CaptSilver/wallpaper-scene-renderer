#include <doctest.h>

#include "SceneBackend.hpp"
#include "SceneGraphApi.hpp"

#include <QtGui/QColor>
#include <QtGui/QImage>

using scenebackend::CanShareFramesWith;
using scenebackend::createPlaceholderTexture;
using scenebackend::createPlaceholderTextureImpl;
using scenebackend::makePlaceholderTextureImage;

namespace
{
struct FakeQuickWindow {
    mutable int                                calls { 0 };
    mutable QImage                             lastImage;
    mutable QQuickWindow::CreateTextureOptions lastOptions {};
    QSGTexture*                                result { nullptr };

    QSGTexture* createTextureFromImage(const QImage&                      image,
                                       QQuickWindow::CreateTextureOptions options) const {
        ++calls;
        lastImage   = image;
        lastOptions = options;
        return result;
    }
};
} // namespace

TEST_SUITE("SceneGraphApi") {
    TEST_CASE("frames reach Qt Quick only through an OpenGL scene graph") {
        // The renderer hands each frame over as an OpenGL texture imported
        // from Vulkan memory; any other Qt Quick backend has nothing to wrap it.
        CHECK(CanShareFramesWith(QSGRendererInterface::OpenGL));
        CHECK_FALSE(CanShareFramesWith(QSGRendererInterface::Vulkan));
        CHECK_FALSE(CanShareFramesWith(QSGRendererInterface::Software));
        CHECK_FALSE(CanShareFramesWith(QSGRendererInterface::Direct3D11));
        CHECK_FALSE(CanShareFramesWith(QSGRendererInterface::Unknown));
    }
}

TEST_SUITE("TextureNode placeholder texture") {
    TEST_CASE("makePlaceholderTextureImage builds a 1x1 transparent image with alpha") {
        const QImage img = makePlaceholderTextureImage();
        REQUIRE_FALSE(img.isNull());
        CHECK(img.size() == QSize(1, 1));
        CHECK(img.hasAlphaChannel());
        const QColor px = img.pixelColor(0, 0);
        CHECK(px.red() == 0);
        CHECK(px.green() == 0);
        CHECK(px.blue() == 0);
        CHECK(px.alpha() == 0);
    }

    TEST_CASE("createPlaceholderTexture returns nullptr for a null window") {
        CHECK(createPlaceholderTexture(nullptr) == nullptr);
    }

    TEST_CASE("createPlaceholderTextureImpl creates a standalone alpha texture from the 1x1 "
              "transparent image") {
        // Non-null sentinel pointer (never dereferenced) to check passthrough.
        auto* sentinel = reinterpret_cast<QSGTexture*>(static_cast<std::uintptr_t>(0x1000));

        FakeQuickWindow win;
        win.result = sentinel;

        CHECK(createPlaceholderTextureImpl<FakeQuickWindow>(nullptr) == nullptr);

        QSGTexture* tex = createPlaceholderTextureImpl(&win);
        CHECK(tex == sentinel);
        CHECK(win.calls == 1);
        CHECK(win.lastImage.size() == QSize(1, 1));
        CHECK(win.lastImage.hasAlphaChannel());
        CHECK(win.lastImage.pixelColor(0, 0) == QColor(0, 0, 0, 0));
        CHECK(win.lastOptions == QQuickWindow::TextureHasAlphaChannel);
    }
}

#include "app/GraphicsStartup.h"
#include "platform/PlatformStartup.h"
#include "player/RenderTargetProfile.h"

#include <QByteArray>

using namespace Spool;

int main(int argc, char **argv)
{
    if (argc != 2)
        return 2;
    const QByteArray test(argv[1]);
    if (test == "platform") {
        qunsetenv("QT_QPA_PLATFORM");
        configurePlatformEnvironment({});
        if (qgetenv("QT_QPA_PLATFORM") != "wayland;xcb")
            return 1;
        qputenv("QT_QPA_PLATFORM", "xcb");
        configurePlatformEnvironment({});
        return qgetenv("QT_QPA_PLATFORM") != "xcb";
    }
    if (test == "graphics") {
        qputenv("VK_DRIVER_FILES", "/dev/null");
        qunsetenv("SPOOL_RENDER_API");
        if (GraphicsStartup::configureBeforeApplication(false) != QSGRendererInterface::OpenGL)
            return 1;
        RenderTargetPolicy::rememberGraphicsApi(RenderTargetPolicy::GraphicsApiPreference::Vulkan);
        if (GraphicsStartup::configureBeforeApplication(false) != QSGRendererInterface::Vulkan)
            return 1;
        qputenv("SPOOL_RENDER_API", "opengl");
        if (GraphicsStartup::configureBeforeApplication(false) != QSGRendererInterface::OpenGL)
            return 1;
        qputenv("SPOOL_RENDER_API", "vulkan");
        return GraphicsStartup::configureBeforeApplication(false) != QSGRendererInterface::Vulkan;
    }
    if (test == "vulkan")
        return GraphicsStartup::configureBeforeApplication(false) != QSGRendererInterface::Vulkan;
    return 2;
}

#include "app/GraphicsStartup.h"
#include "platform/PlatformStartup.h"
#include "player/RenderTargetProfile.h"

#include "platform/CredentialStore.h"
#include <QByteArray>
#include <QCoreApplication>
#include <QDBusConnectionInterface>

using namespace Spool;

int main(int argc, char **argv)
{
    if (argc != 2)
        return 2;
    const QByteArray test(argv[1]);
    if (test == "credentials") {
        QCoreApplication app(argc, argv);
        auto *bus = QDBusConnection::sessionBus().interface();
        const auto owner = qEnvironmentVariableIntValue("SPOOL_TEST_SECRET_SERVICE");
        if (!bus || owner <= 0 || bus->servicePid(QStringLiteral("org.freedesktop.secrets")).value() != uint(owner))
            return 2;
        qunsetenv("SPOOL_CREDENTIAL_STORE_DIR");
        const auto id = QStringLiteral("fixture");
        if (CredentialStore::load(id) != QStringLiteral("original"))
            return 3;
        const QString large(12000, u'x');
        if (!CredentialStore::save(id, large) || CredentialStore::load(id) != large)
            return 4;
        return CredentialStore::save(id, QStringLiteral("corrupt")) ? 5 : 0;
    }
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

#include "app/GraphicsStartup.h"
#include "platform/PlatformStartup.h"
#include "player/RenderTargetProfile.h"

#include "app/RouterController.h"
#include "platform/CredentialStore.h"
#include "platform/NativeAppWindow.h"
#include "platform/PlatformApplicationServices.h"
#include "platform/ScreenSaverInhibitor.h"
#include "player/PlayQueueController.h"
#include "player/PlayerController.h"
#include <QByteArray>
#include <QCoreApplication>
#include <QDBusConnectionInterface>
#include <QElapsedTimer>
#include <QGuiApplication>
#include <QSettings>
#include <QSocketNotifier>
#include <QTemporaryDir>
#include <QTest>
#include <QThreadPool>
#include <QWindow>
#include <csignal>

using namespace Spool;

int main(int argc, char **argv)
{
    if (argc != 2)
        return 2;
    const QByteArray test(argv[1]);
    if (test == "screen") {
        QGuiApplication app(argc, argv);
        QWindow window;
        window.show();
        if (!QTest::qWaitForWindowExposed(&window))
            return 2;
        ScreenSaverInhibitor inhibitor;
        for (int i = 0; i < 2; ++i) {
            inhibitor.setInhibited(true);
            if (!inhibitor.inhibited())
                return 1;
            inhibitor.setInhibited(false);
            if (inhibitor.inhibited())
                return 1;
        }
        return 0;
    }
    if (test == "audio") {
        QGuiApplication app(argc, argv);
        NativeAppWindow window(QStringLiteral("test"));
        PlayerController player(&window, nullptr, nullptr, {});
        PlayQueueController queue(nullptr);
        ApplicationHooks hooks;
        hooks.player = &player;
        hooks.playQueue = &queue;
        RouterController router;
        PlatformApplicationServices services(app, window, hooks, router);
        services.start();
        for (auto name : { "first", "", "second" }) {
            const auto output
                = *name ? AudioFilters::outputKey(QStringLiteral("pulse/") + QLatin1String(name)) : QString();
            if (!QTest::qWaitFor([&] { return player.audioFilterOutput() == output; }, 15000))
                return 1;
            puts("ready");
            fflush(stdout);
        }
        return 0;
    }
    if (qEnvironmentVariableIsSet("SPOOL_TEST_SECRET_SERVICE")) {
        QCoreApplication app(argc, argv);
        auto *bus = QDBusConnection::sessionBus().interface();
        const auto owner = qEnvironmentVariableIntValue("SPOOL_TEST_SECRET_SERVICE");
        const auto service = QStringLiteral("org.freedesktop.secrets");
        if (!bus || owner <= 0 || bus->servicePid(QStringLiteral("org.spool.Fixture")).value() != uint(owner)
            || (test == "late" ? bus->isServiceRegistered(service).value()
                               : bus->servicePid(service).value() != uint(owner)))
            return 2;
        qunsetenv("SPOOL_CREDENTIAL_STORE_DIR");
        const auto id = QStringLiteral("fixture");
        const auto next = [] {
            puts("next");
            fflush(stdout);
            return getchar() == 'y';
        };
        const auto save = [&] { return CredentialStore::save(id, QStringLiteral("saved")); };
        if (test == "restart" || test == "late") {
            const auto first = CredentialStore::load(id);
            if (first != (test == "late" ? QString() : QStringLiteral("original")) || !next())
                return 7;
            return CredentialStore::load(id) != QStringLiteral("original") || !save() || !CredentialStore::remove(id);
        }
        if (test == "after-quit" || test == "budget") {
            QTimer::singleShot(0, &app, &QCoreApplication::quit);
            app.exec();
            if (test == "budget") {
                for (int i = 0; i < 12; ++i)
                    if (save())
                        return 8;
                return 0;
            }
            QThread::msleep(750);
            return !save();
        }
        if (test == "retry")
            return save() || save() || !next() || !save();
        const auto missing = QStringLiteral("missing");
        if (test == "missing-first")
            return !CredentialStore::load(missing).isEmpty() || CredentialStore::load(id) != QStringLiteral("original");
        if (test == "missing-last")
            return CredentialStore::load(id) != QStringLiteral("original") || !CredentialStore::load(missing).isEmpty();
        if (test == "no-default" || test == "other-locked")
            return CredentialStore::load(id) != QStringLiteral("original");
        if (test == "manual")
            return !CredentialStore::load(missing).isEmpty() || !CredentialStore::load(id).isEmpty() || !next()
                || !CredentialStore::save(id, QStringLiteral("saved"), true);
        if (test == "empty")
            return !CredentialStore::load(id).isEmpty() || !CredentialStore::load(id).isEmpty();
        if (test == "undeletable")
            return !save() || CredentialStore::load(id) != QStringLiteral("saved");
        if (test == "duplicates")
            return CredentialStore::save(id, QStringLiteral("corrupt")) || !next() || !save()
                || CredentialStore::load(id) != QStringLiteral("saved");
        if (test == "shutdown") {
            QThreadPool pool;
            QSocketNotifier quit(0, QSocketNotifier::Read);
            QObject::connect(&quit, &QSocketNotifier::activated, &app, &QCoreApplication::quit);
            pool.start([id] { CredentialStore::load(id); });
            app.exec();
            return pool.waitForDone(5000) ? 0 : 6;
        }
        if (test == "dismiss")
            return !CredentialStore::load(id).isEmpty() || !CredentialStore::load(QStringLiteral("second")).isEmpty();
        if (CredentialStore::load(id) != QStringLiteral("original"))
            return 3;
        if (test == "slow")
            return 0;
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
    QTemporaryDir settings;
    if (!settings.isValid())
        return 2;
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, settings.path());
    if (test == "cache") {
        QElapsedTimer timer;
        timer.start();
        if (GraphicsStartup::configureBeforeApplication(false) != QSGRendererInterface::Vulkan)
            return 1;
        const auto first = timer.nsecsElapsed();
        timer.restart();
        if (GraphicsStartup::configureBeforeApplication(false) != QSGRendererInterface::Vulkan)
            return 1;
        printf("Vulkan selection in microseconds, first %lld, repeat %lld\n", static_cast<long long>(first / 1000),
            static_cast<long long>(timer.nsecsElapsed() / 1000));
        if (!QFileInfo::exists(qEnvironmentVariable("XDG_RUNTIME_DIR") + QStringLiteral("/spool-vulkan")))
            return 2;
    }
    if (test == "graphics" || test == "cache") {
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
    if (test == "opengl")
        return GraphicsStartup::configureBeforeApplication(false) != QSGRendererInterface::OpenGL;
    if (test == "ignored")
        signal(SIGCHLD, SIG_IGN);
    if (test == "vulkan" || test == "ignored")
        return GraphicsStartup::configureBeforeApplication(false) != QSGRendererInterface::Vulkan;
    return 2;
}

#include "TestMain.h"
#include "app/ArtworkService.h"
#include "app/ShortcutRegistry.h"
#include "app/TrickplayPreviewItem.h"
#include "diagnostics/InputLatencyMonitor.h"
#include "platform/PlatformCapabilities.h"

#include "ArtworkIntegration.h"
#include "ExtensionIntegration.h"

#include <QByteArray>
#include <QDir>
#include <QFontDatabase>
#include <QQmlEngine>
#include <QQmlPropertyMap>
#include <QSettings>
#include <QTemporaryDir>
#include <QtQuickTest/quicktest.h>
#include <vector>

class QmlTestSetup final : public QObject {
    Q_OBJECT

public slots:
    void qmlEngineAvailable(QQmlEngine *engine)
    {
        if (qEnvironmentVariableIsSet("SPOOL_EXTENSION_INTEGRATION")) {
            m_integration = new ExtensionIntegration(this);
            m_integration->expose(engine);
        }
        if (m_artwork)
            m_artwork->expose(engine);
    }

    void applicationAvailable()
    {
        const QDir fonts(SpoolTests::fixturePath("qml/fonts"));
        for (const auto& file : fonts.entryList({ "*.ttf", "*.otf" }, QDir::Files))
            if (QFontDatabase::addApplicationFont(fonts.filePath(file)) < 0)
                qFatal("test font registration failed");
        QSettings::setDefaultFormat(QSettings::IniFormat);
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, m_settings.path());
        QSettings::setPath(QSettings::IniFormat, QSettings::SystemScope, m_settings.path());
        m_latency = new Spool::InputLatencyMonitor(this);
        qmlRegisterSingletonInstance("Spool", 1, 0, "InputLatency", m_latency);
        const auto& capabilities = Spool::platformCapabilities();
        m_platform->insert(QStringLiteral("isTV"), capabilities.isTV);
        m_platform->insert(QStringLiteral("isWebOS"), capabilities.isWebOS);
        m_platform->insert(QStringLiteral("isAndroid"), capabilities.isAndroid);
        m_platform->insert(QStringLiteral("isMobile"), capabilities.isMobile);
        m_platform->insert(QStringLiteral("hasSystemFonts"), capabilities.hasSystemFonts);
        m_platform->insert(QStringLiteral("hasDesktopPointer"), capabilities.hasDesktopPointer);
        m_platform->insert(QStringLiteral("hasPointer"), capabilities.hasPointer);
        m_platform->insert(QStringLiteral("supportsMpvConfig"), capabilities.supportsMpvConfig);
        m_platform->insert(QStringLiteral("usesPerOutputAudioDelay"), capabilities.usesPerOutputAudioDelay);
        qmlRegisterSingletonInstance("Spool", 1, 0, "Platform", m_platform);
        qmlRegisterSingletonType<Spool::ShortcutRegistry>(
            "Spool", 1, 0, "Shortcuts", [](QQmlEngine *, QJSEngine *) { return new Spool::ShortcutRegistry; });
        qmlRegisterType<Spool::TrickplayPreviewItem>("Spool", 1, 0, "TrickplayPreviewItem");
        if (qEnvironmentVariableIsSet("SPOOL_ARTWORK_INTEGRATION"))
            m_artwork = std::make_unique<ArtworkIntegration>();
        else {
            m_componentArtwork = std::make_unique<Spool::ArtworkService>(m_settings.path(), 0, 1024 * 1024, 1, nullptr);
            qmlRegisterSingletonInstance("Spool", 1, 0, "Art", m_componentArtwork.get());
        }
    }

private:
    ExtensionIntegration *m_integration = nullptr;
    std::unique_ptr<ArtworkIntegration> m_artwork;
    std::unique_ptr<Spool::ArtworkService> m_componentArtwork;
    QQmlPropertyMap *m_platform = QQmlPropertyMap::create(this);
    QTemporaryDir m_settings;
    Spool::InputLatencyMonitor *m_latency = nullptr;
};

int spoolRunQml(int argc, char **argv, const char *input)
{
#ifdef Q_OS_WIN
    // Qt's plain stdout logger otherwise uses OutputDebugString when the
    // selector has no console. The supervisor retains stdout/stderr in its
    // private per-attempt log, so explicitly keep test results on that stream.
    qputenv("QT_FORCE_STDERR_LOGGING", "1");
#endif
    std::vector<char *> arguments;
    arguments.reserve(size_t(argc) + 5);
    arguments.insert(arguments.end(), argv, argv + argc);
    char logOption[] = "-o";
    char logOutput[] = "-,txt";
    // Normal supervised selectors have no QtTest arguments. Leave explicit
    // command-line logging/format choices intact for targeted invocations.
    if (argc == 1) {
        arguments.push_back(logOption);
        arguments.push_back(logOutput);
    }
    QByteArray option("-input");
    QByteArray path(input);
    arguments.push_back(option.data());
    arguments.push_back(path.data());
    const int count = int(arguments.size());
    arguments.push_back(nullptr);
    QmlTestSetup setup;
    const QByteArray sourceRoot = SpoolTests::fixturePath("").toUtf8();
    return quick_test_main_with_setup(count, arguments.data(), "spool", sourceRoot.constData(), &setup);
}

#include "QmlTestRunner.moc"

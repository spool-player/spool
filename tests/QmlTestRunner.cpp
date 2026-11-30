#include "TestMain.h"
#include "app/ArtworkService.h"
#include "app/TrickplayPreviewItem.h"
#include "diagnostics/InputLatencyMonitor.h"
#include "platform/PlatformCapabilities.h"

#include "ArtworkIntegration.h"
#include "ExtensionIntegration.h"

#include <QAccessible>
#include <QByteArray>
#include <QDir>
#include <QFile>
#include <QFontDatabase>
#include <QGuiApplication>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQmlPropertyMap>
#include <QSettings>
#include <QStyleHints>
#include <QTemporaryDir>
#include <QUrl>
#include <QtQuickTest/quicktest.h>
#include <vector>

// Real Loaders and temporary QML sources exercise synchronous failures,
// asynchronous incubation and repairs without starting the application's shell.
class RouteStackTestSupport final : public QObject {
    Q_OBJECT
public:
    explicit RouteStackTestSupport(QQmlEngine *engine)
        : QObject(engine)
        , m_engine(engine)
    {
    }

    Q_INVOKABLE QUrl source(const QString& name) const
    {
        return QUrl::fromLocalFile(m_sources.filePath(name + QStringLiteral(".qml")));
    }

    Q_INVOKABLE bool writePage(const QString& name, const QString& contents)
    {
        QFile file(source(name).toLocalFile());
        if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate))
            return false;
        const auto bytes = contents.toUtf8();
        const bool written = file.write(bytes) == bytes.size();
        file.close();
        m_engine->clearComponentCache();
        return written;
    }

    Q_INVOKABLE int beginUiTransition(const QString& name, const QString& from, const QString& to, const QString& cache)
    {
        m_transitions.append(QVariantMap { { "name", name }, { "from", from }, { "to", to }, { "cache", cache } });
        return m_transitions.size();
    }

    Q_INVOKABLE void mark(int token, const QString& stage)
    {
        m_marks[token].append(stage);
    }
    Q_INVOKABLE QVariantList transitions() const
    {
        return m_transitions;
    }
    Q_INVOKABLE QStringList marks(int token) const
    {
        return m_marks.value(token);
    }

private:
    QQmlEngine *m_engine;
    QTemporaryDir m_sources;
    QVariantList m_transitions;
    QHash<int, QStringList> m_marks;
};

// Observe the actual Qt accessibility output, including announcements that
// cannot be inspected through the QML attached properties alone.
class QmlAccessibilityProbe final : public QObject {
    Q_OBJECT

public:
    QmlAccessibilityProbe()
    {
        s_instance = this;
        m_previousHandler = QAccessible::installUpdateHandler(&record);
        QAccessible::setActive(true);
    }

    ~QmlAccessibilityProbe() override
    {
        QAccessible::installUpdateHandler(m_previousHandler);
        s_instance = nullptr;
    }

    Q_INVOKABLE QVariantMap inspect(QObject *object) const
    {
        const auto *iface = QAccessible::queryAccessibleInterface(object);
        if (!iface)
            return {};
        return { { "role", int(iface->role()) }, { "name", iface->text(QAccessible::Name) },
            { "description", iface->text(QAccessible::Description) }, { "focusable", bool(iface->state().focusable) },
            { "childCount", iface->childCount() } };
    }

signals:
    void announcement(QObject *source, const QString& message, int politeness);

private:
    static void record(QAccessibleEvent *event)
    {
        if (s_instance && event->type() == QAccessible::Announcement) {
            const auto *announcement = static_cast<QAccessibleAnnouncementEvent *>(event);
            emit s_instance->announcement(event->object(), announcement->message(), int(announcement->politeness()));
        }
    }

    inline static QmlAccessibilityProbe *s_instance = nullptr;
    QAccessible::UpdateHandler m_previousHandler = nullptr;
};

class QmlTestSetup final : public QObject {
    Q_OBJECT

public slots:
    void qmlEngineAvailable(QQmlEngine *engine)
    {
        if (qEnvironmentVariableIsSet("SPOOL_ROUTE_STACK_TEST")) {
            auto *support = new RouteStackTestSupport(engine);
            engine->rootContext()->setContextProperty("RouteStackTest", support);
            engine->rootContext()->setContextProperty("InputLatency", support);
            auto *nativeWindow = QQmlPropertyMap::create(engine);
            nativeWindow->insert("systemMemoryBytes", 0);
            engine->rootContext()->setContextProperty("NativeWindow", nativeWindow);
            auto *providers = QQmlPropertyMap::create(engine);
            providers->insert("hasAccounts", false);
            engine->rootContext()->setContextProperty("Providers", providers);
        }
        if (m_accessibility) {
            engine->rootContext()->setContextProperty("accessibilityProbe", m_accessibility.get());
            auto *providers = QQmlPropertyMap::create(engine);
            providers->insert(QStringLiteral("modules"), QVariantList {});
            engine->rootContext()->setContextProperty("Providers", providers);
        }
        if (qEnvironmentVariableIsSet("SPOOL_EXTENSION_INTEGRATION")) {
            m_integration = new ExtensionIntegration(this);
            m_integration->expose(engine);
        }
        if (m_artwork)
            m_artwork->expose(engine);
    }

    void applicationAvailable()
    {
        if (qEnvironmentVariableIsSet("SPOOL_ACCESSIBILITY_TEST")) {
            // Exercise the full tab order independently of the host keyboard setting.
            QGuiApplication::styleHints()->setTabFocusBehavior(Qt::TabFocusAllControls);
            m_accessibility = std::make_unique<QmlAccessibilityProbe>();
        }
        const QDir fonts(SpoolTests::fixturePath("qml/fonts"));
        for (const auto& file : fonts.entryList({ "*.ttf", "*.otf" }, QDir::Files))
            if (QFontDatabase::addApplicationFont(fonts.filePath(file)) < 0)
                qFatal("test font registration failed");
        QSettings::setDefaultFormat(QSettings::IniFormat);
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, m_settings.path());
        QSettings::setPath(QSettings::IniFormat, QSettings::SystemScope, m_settings.path());
        m_latency = new Spool::InputLatencyMonitor(this);
        // RouteStack's fixture records every transition even without a real
        // window attached to the input-latency monitor.
        if (!qEnvironmentVariableIsSet("SPOOL_ROUTE_STACK_TEST"))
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
        qmlRegisterType<Spool::TrickplayPreviewItem>("Spool", 1, 0, "TrickplayPreviewItem");
        if (qEnvironmentVariableIsSet("SPOOL_ARTWORK_INTEGRATION"))
            m_artwork = std::make_unique<ArtworkIntegration>();
        else {
            m_componentArtwork = std::make_unique<Spool::ArtworkService>(m_settings.path(), 0, 1024 * 1024, 1, nullptr);
            qmlRegisterSingletonInstance("Spool", 1, 0, "Art", m_componentArtwork.get());
        }
    }

private:
    std::unique_ptr<QmlAccessibilityProbe> m_accessibility;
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

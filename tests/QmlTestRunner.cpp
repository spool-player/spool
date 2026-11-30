#include "TestMain.h"
#include "app/ArtworkService.h"
#include "app/TrickplayPreviewItem.h"
#include "diagnostics/InputLatencyMonitor.h"
#include "media/MediaTypes.h"
#include "models/WatchHistoryModel.h"
#include "platform/PlatformCapabilities.h"

#include "ArtworkIntegration.h"
#include "ExtensionIntegration.h"
#include "HomeSearchFixture.h"

#include <QByteArray>
#include <QDir>
#include <QFontDatabase>
#include <QGuiApplication>
#include <QQmlEngine>
#include <QQmlPropertyMap>
#include <QSettings>
#include <QStyleHints>
#include <QTemporaryDir>
#include <QtQuickTest/quicktest.h>
#include <vector>

class WatchHistoryFixture final : public QObject {
    Q_OBJECT
    Q_PROPERTY(Spool::WatchHistoryModel *watchHistory READ model CONSTANT)

public:
    WatchHistoryFixture(const QString& path, QObject *parent)
        : QObject(parent)
        , m_model(path)
    {
    }
    Spool::WatchHistoryModel *model()
    {
        return &m_model;
    }

    Q_INVOKABLE void seed()
    {
        m_model.clearAll();
        const QSet<QString> accounts { QStringLiteral("profile:a"), QStringLiteral("profile:b") };
        m_model.setAccounts(accounts, accounts);
        m_model.setFilter(Spool::WatchHistoryModel::All);
        Spool::MovieItem item;
        item.id = QStringLiteral("c0ffee00:电影:2");
        item.title = QStringLiteral("The other title");
        const auto now = QDateTime::currentDateTimeUtc();
        m_model.record(QStringLiteral("profile:b"), item, 600'000'000, 600'000'000, true, now.addSecs(-10));
        item.id = QStringLiteral("f00dbeef:episode:1");
        item.title = QStringLiteral("The first episode");
        item.seriesName = QStringLiteral("A series");
        item.episodeLabel = QStringLiteral("S1 E1");
        m_model.record(QStringLiteral("profile:a"), item, 280'000'000, 600'000'000, false, now);
    }

    Q_INVOKABLE void playFromHistory(const QString& accountId, const QString& itemId)
    {
        emit historyPlayRequested(accountId, itemId);
    }

signals:
    void historyPlayRequested(const QString& accountId, const QString& itemId);

private:
    Spool::WatchHistoryModel m_model;
};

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
        if (qEnvironmentVariableIsSet("SPOOL_HOME_SEARCH_FIXTURE")) {
            m_homeSearch = std::make_unique<HomeSearchFixture>();
            m_homeSearch->expose(engine);
        }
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
        if (qEnvironmentVariableIsSet("SPOOL_WATCH_HISTORY_TEST")) {
            // Exercise the full native tab order even on hosts that only tab through text fields by default.
            QGuiApplication::styleHints()->setTabFocusBehavior(Qt::TabFocusAllControls);
            auto *history = new WatchHistoryFixture(m_settings.filePath(QStringLiteral("watch-history.json")), this);
            qmlRegisterSingletonInstance("Spool", 1, 0, "App", history);
            auto *window = QQmlPropertyMap::create(this);
            window->insert(QStringLiteral("systemMemoryBytes"), 0);
            qmlRegisterSingletonInstance("Spool", 1, 0, "NativeWindow", window);
            auto *providers = QQmlPropertyMap::create(this);
            providers->insert(QStringLiteral("hasAccounts"), false);
            qmlRegisterSingletonInstance("Spool", 1, 0, "Providers", providers);
        }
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
    ExtensionIntegration *m_integration = nullptr;
    std::unique_ptr<ArtworkIntegration> m_artwork;
    std::unique_ptr<HomeSearchFixture> m_homeSearch;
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

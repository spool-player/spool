#include "TestMain.h"
#include "TestRequire.h"
#include "app/ArtworkService.h"
#include "app/BrowseSessionController.h"
#include "app/DisplayFormat.h"
#include "app/PendingRowGuard.h"
#include "app/ReaderView.h"
#include "app/SearchController.h"
#include "app/ShortcutRegistry.h"
#include "app/SignIn.h"
#include "app/TouchSpeed.h"
#include "app/TrickplayPreviewItem.h"
#include "common/MediaKeys.h"
#include "diagnostics/InputLatencyMonitor.h"
#include "media/MediaTypes.h"
#include "models/WatchHistoryModel.h"
#include "platform/PlatformCapabilities.h"
#include "player/MpvVideoItem.h"
#include "player/PlayQueueController.h"

#include "ArtworkIntegration.h"
#include "ExtensionIntegration.h"
#include "HomeSearchFixture.h"
#include "providers/SearchFixture.h"

#include <QAccessible>
#include <QByteArray>
#include <QCoroFuture>
#include <QDir>
#include <QFile>
#include <QFontDatabase>
#include <QGuiApplication>
#include <QInputMethodEvent>
#include <QMetaProperty>
#include <QPromise>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQmlPropertyMap>
#include <QQuickItem>
#include <QQuickView>
#include <QSettings>
#include <QStyleHints>
#include <QTemporaryDir>
#include <QThread>
#include <QTimer>
#include <QUrl>
#include <QtQml/private/qabstractanimationjob_p.h>
#include <QtQuickTest/private/quicktest_p.h>
#include <QtQuickTest/private/quicktestresult_p.h>
#include <QtQuickTest/quicktest.h>
#include <map>
#include <stdexcept>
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

    Q_INVOKABLE bool scrollPage(QObject *item, bool forward) const
    {
        auto *iface = QAccessible::queryAccessibleInterface(item);
        auto *actions = iface ? iface->actionInterface() : nullptr;
        const auto action
            = forward ? QAccessibleActionInterface::increaseAction() : QAccessibleActionInterface::decreaseAction();
        if (!actions || !actions->actionNames().contains(action))
            return false;
        actions->doAction(action);
        return true;
    }

    Q_INVOKABLE void setReaderActive(bool enabled)
    {
        QAccessible::setActive(enabled);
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

    Q_INVOKABLE QStringList names(QObject *object) const
    {
        QStringList result;
        const auto visit = [&](auto& self, QAccessibleInterface *node) -> void {
            if (!node)
                return;
            result.append(node->text(QAccessible::Name));
            for (int i = 0; i < node->childCount(); ++i)
                self(self, node->child(i));
        };
        visit(visit, QAccessible::queryAccessibleInterface(object));
        return result;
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

    // `count` rows, newest first; only the first `inProgress` are unfinished.
    Q_INVOKABLE void seedMany(int count, int inProgress)
    {
        m_model.clearAll();
        const auto now = QDateTime::currentDateTimeUtc();
        for (int row = 0; row < count; ++row) {
            Spool::MovieItem item;
            item.id = QStringLiteral("f00dbeef:item:%1").arg(row);
            item.title = QStringLiteral("Title %1").arg(row);
            m_model.record(
                QStringLiteral("profile:a"), item, 280'000'000, 600'000'000, row >= inProgress, now.addSecs(-row));
        }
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

// These selectors exercise production QML with the real queue/outline and
// search/debounce controllers. Only the search transport and shell services
// are fixtures; nothing opens accounts, sockets, players or desktop windows.
class SurfaceSearchSource final : public Spool::SearchSource {
public:
    bool signedIn() const override
    {
        return true;
    }
    QCoro::Task<std::vector<Spool::MovieItem>> searchItems(QString query, int) override
    {
        auto pending = std::make_shared<QPromise<std::vector<Spool::MovieItem>>>();
        pending->start();
        requests.emplace(query, pending);
        if (requested)
            requested(query);
        auto future = pending->future();
        auto awaitable = qCoro(future);
        co_return co_await awaitable.takeResult();
    }
    QString searchSourceName(const QString&) const override
    {
        return QStringLiteral("Living Room");
    }
    QCoro::Task<void> searchProgressively(QString query, int limit, SearchUpdate update, bool, QString) override
    {
        Results result;
        result.value = co_await searchItems(query, limit);
        result.answered = true;
        if (query == "partial" || query == "expired") {
            result.unanswered.insert("source");
            if (query == "expired")
                result.signIn = result.unanswered;
        }
        update(std::move(result));
    }
    QCoro::Task<std::vector<Spool::MovieItem>> fetchSearchSuggestions(int) override
    {
        co_return std::vector<Spool::MovieItem> {};
    }
    std::multimap<QString, std::shared_ptr<QPromise<std::vector<Spool::MovieItem>>>> requests;
    std::function<void(const QString&)> requested;
};

class QmlSurfaceFixture final : public QObject {
    Q_OBJECT
public:
    explicit QmlSurfaceFixture(QQmlEngine *engine)
        : QObject(engine)
        , m_engine(engine)
        , m_search(&m_source, nullptr, nullptr)
    {
        m_source.requested = [this](const QString& query) { emit searchRequested(query); };
        install("SurfaceFixture", this);
        install("PlayQueue", &m_queue);
        install("Search", &m_search);
    }
    Q_INVOKABLE void install(const QString& name, QObject *object)
    {
        m_engine->rootContext()->setContextProperty(name, object);
    }
    Q_INVOKABLE bool systemMediaKey(int key) const
    {
        return Spool::acceptMediaKey(key);
    }
    Q_INVOKABLE void advanceAnimations(int milliseconds)
    {
        // QML queues new animations until the next event loop turn. Start them
        // now so the caller can sample a specific point before the first frame.
        auto *timer = QQmlAnimationTimer::instance();
        timer->startAnimations();
        timer->updateAnimationsTime(milliseconds);
    }
    Q_INVOKABLE void resetQueue(bool grouped = false, int count = 0)
    {
        m_queue.clear();
        m_queue.setShuffled(false);
        m_queue.setRepeatMode("RepeatNone");
        std::vector<Spool::MovieItem> items;
        for (int i = 0; i < (count > 0 ? count : grouped ? 9 : 4); ++i) {
            Spool::MovieItem item;
            item.id = QStringLiteral("fixture-%1").arg(i);
            item.title = QStringLiteral("Queue item %1").arg(i + 1);
            item.itemType = grouped ? "Episode" : "Movie";
            if (grouped) {
                item.seriesId = "fixture-series";
                item.seriesName = "Fixture series";
                item.seasonNumber = 1;
                item.episodeNumber = i + 1;
            }
            items.push_back(item);
        }
        m_queue.playNow(items, 0, !grouped);
    }
    Q_INVOKABLE void useSearchHub(const QString& state)
    {
        resetSearch();
        qputenv("SPOOL_CREDENTIAL_STORE_DIR", m_credentials.path().toUtf8());
        m_picture = std::make_unique<SpoolTests::SearchFixture>();
        if (state == "stopped") {
            const auto id = m_picture->add("Jo", "Study");
            m_picture->hub.removeSource(id);
        }
        if (state == "broken" || state == "partial")
            m_picture->add("Jo", "Living Room", { { "failureCode", "offline" } });
        if (state == "partial")
            m_picture->add("Alex", "Study");
        if (state == "clipped")
            m_picture->add("Jo", "Living Room", { { "searchItems", SpoolTests::SearchFixture::crowded() } });
        if (state == "limit" || state == "clipped")
            m_picture->add("Alex", "Study", { { "searchItems", SpoolTests::SearchFixture::crowded() } });
        if (state == "seeAll")
            m_picture->add("Alex", "Study",
                { { "searchItems", SpoolTests::SearchFixture::crowded() }, { "searchItemTypes", true } });
        install("Search", &m_picture->search);
    }
    Q_INVOKABLE void addOfflineSearchAccount()
    {
        m_picture->add("Pat", "Kitchen",
            { { "searchItemTypes", true },
                { "searchItems",
                    QVariantList {
                        QVariantMap { { "type", "Episode" }, { "id", "last" }, { "title", "Pilot 201" } } } },
                { "searchFailures", QVariantMap { { "episodes", "offline" } } } });
    }
    Q_INVOKABLE void installSearchGrid(QObject *app)
    {
        useSearchHub("seeAll");
        auto *grid = new Spool::BrowseSessionController(&m_picture->ledger, nullptr, &m_picture->search);
        install("Browse", grid);
        connect(dynamic_cast<ShellServices *>(app), &ShellServices::openSearchKind, grid,
            [this, grid](const QString& query, const QString& kind, const QString& title) {
                grid->enterSearch(&m_picture->hub, query, kind, title);
            });
    }
    Q_INVOKABLE void resetSearch()
    {
        if (m_picture) {
            install("Search", &m_search);
            m_picture.reset();
        }
        m_search.clear();
        m_search.reset();
        for (const auto& [query, pending] : m_source.requests) {
            pending->addResult(std::vector<Spool::MovieItem> {});
            pending->finish();
        }
        m_source.requests.clear();
    }
    Q_INVOKABLE bool finishSearch(const QString& query, const QString& result = "results")
    {
        auto request = m_source.requests.find(query);
        if (request == m_source.requests.end())
            return false;
        auto pending = request->second;
        m_source.requests.erase(request);
        if (result == "error")
            pending->setException(std::make_exception_ptr(std::runtime_error("fixture search failure")));
        else {
            std::vector<Spool::MovieItem> items;
            if (result != "empty") {
                for (const auto& type : { "Movie", "Series", "Episode", "Audio" }) {
                    Spool::MovieItem item;
                    item.id = query + type;
                    item.title = query + " " + type;
                    item.itemType = type;
                    items.push_back(item);
                }
            }
            pending->addResult(items);
        }
        pending->finish();
        return true;
    }
    // The item QML gets from a model, with the C++ rules it carries (what can
    // play, Play or Resume). `values` are its properties by name.
    Q_INVOKABLE Spool::MovieItem mediaItem(const QVariantMap& values) const
    {
        Spool::MovieItem item;
        const QMetaObject& meta = Spool::MovieItem::staticMetaObject;
        for (auto value = values.cbegin(); value != values.cend(); ++value) {
            const int index = meta.indexOfProperty(value.key().toUtf8().constData());
            if (index < 0 || !meta.property(index).writeOnGadget(&item, value.value()))
                qFatal("unknown media item property %s", qPrintable(value.key()));
        }
        return item;
    }
    // What an on-screen keyboard sends the focused field: an unfinished word
    // (preedit) and committed text, which may replace text before the cursor.
    Q_INVOKABLE bool compose(
        const QString& preedit, const QString& commit = {}, int replaceFrom = 0, int replaceLength = 0)
    {
        QObject *focus = QGuiApplication::focusObject();
        if (!focus)
            return false;
        QList<QInputMethodEvent::Attribute> attributes;
        if (!preedit.isEmpty())
            attributes.append({ QInputMethodEvent::Cursor, int(preedit.size()), 1 });
        QInputMethodEvent event(preedit, attributes);
        event.setCommitString(commit, replaceFrom, replaceLength);
        QCoreApplication::sendEvent(focus, &event);
        return true;
    }
signals:
    void searchRequested(const QString& query);

private:
    QQmlEngine *m_engine;
    QTemporaryDir m_credentials;
    std::unique_ptr<SpoolTests::SearchFixture> m_picture;
    SurfaceSearchSource m_source;
    Spool::SearchController m_search;
    Spool::PlayQueueController m_queue { nullptr };
};

// Qt prints this when one QML timer stops while another starts at the wrong
// moment in the same turn; both still work. It must not fail the tests that
// refuse every warning.
QtMessageHandler s_testLog = nullptr;
void logExceptQtTimerNoise(QtMsgType type, const QMessageLogContext& context, const QString& message)
{
    if (message != QLatin1String("QUnifiedTimer::stopAnimationDriver: driver is not running"))
        s_testLog(type, context, message);
}

class QmlTestSetup final : public QObject {
    Q_OBJECT

public slots:
    void qmlEngineAvailable(QQmlEngine *engine)
    {
        // A missing expose otherwise leaves when: windowShown tests idle,
        // or a pending grab waiting for its entire rendering deadline.
        m_firstExpose.setSingleShot(true);
        connect(
            &m_firstExpose, &QTimer::timeout, engine, [] { SpoolTests::require(false, "the window was never shown"); });

        // Ahead of the test log's own handler, so once that is in place.
        QuickTestResult().startLogging();
        s_testLog = qInstallMessageHandler(&logExceptQtTimerNoise);
        // tests/qml/ScreenshotUtils.js saves pictures here when it is set.
        engine->rootContext()->setContextProperty(
            "testScreenshotDirectory", qEnvironmentVariable("SPOOL_TEST_SCREENSHOT_DIR"));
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
        if (m_accessibility)
            engine->rootContext()->setContextProperty("accessibilityProbe", m_accessibility.get());
        if (m_accessibility || qEnvironmentVariableIsSet("SPOOL_PROVIDER_FORMS_TEST")) {
            auto *providers = QQmlPropertyMap::create(engine);
            providers->insert(QStringLiteral("modules"), QVariantList {});
            engine->rootContext()->setContextProperty("Providers", providers);
        }
        if (qEnvironmentVariableIsSet("SPOOL_SURFACE_TESTS"))
            new QmlSurfaceFixture(engine);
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
        Spool::ReaderView::install();
        if (qEnvironmentVariableIsSet("SPOOL_EXTENSION_INTEGRATION")
            || qEnvironmentVariableIsSet("SPOOL_SURFACE_TESTS"))
            qmlRegisterType<Spool::MpvVideoItem>("Spool", 1, 0, "MpvVideoItem");
        if (qEnvironmentVariableIsSet("SPOOL_EXTENSION_INTEGRATION")) {
            QCoreApplication::setOrganizationName(QStringLiteral("Spool Tests"));
            m_platform->insert("splashPixelsPerDp", 0);
            m_platform->insert("splashCoreWidthDp", 0);
            m_platform->insert("splashCoreWidthFraction", 0.5);
            m_platform->insert("splashCoreAspect", 1);
            m_platform->insert("splashImageUrl", QUrl());
        }
        // Quick Test creates its own view instead of Spool's NativeAppWindow.
        QGuiApplication::styleHints()->setTabFocusBehavior(Qt::TabFocusAllControls);
        if (qEnvironmentVariableIsSet("SPOOL_ACCESSIBILITY_TEST")
            || qEnvironmentVariableIsSet("SPOOL_EXTENSION_INTEGRATION"))
            m_accessibility = std::make_unique<QmlAccessibilityProbe>();
        qApp->installEventFilter(this);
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
        if (qEnvironmentVariableIsSet("SPOOL_WATCH_HISTORY_TEST")) {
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
        qmlRegisterSingletonInstance("Spool", 1, 0, "Platform", m_platform);
        if (!qEnvironmentVariableIsSet("SPOOL_EXTENSION_INTEGRATION")) {
            auto *clock = QQmlPropertyMap::create(this);
            clock->insert(QStringLiteral("shortTimeFormat"), QStringLiteral("HH:mm"));
            qmlRegisterSingletonInstance("Spool", 1, 0, "I18n", clock);
        }
        // Where TestScreenshot.qml saves review screenshots; empty, so inert, unless set.
        auto *screenshots = QQmlPropertyMap::create(this);
        screenshots->insert(QStringLiteral("directory"), qEnvironmentVariable("SPOOL_TEST_SCREENSHOT_DIR"));
        qmlRegisterSingletonInstance("Spool", 1, 0, "TestScreenshots", screenshots);
        qmlRegisterSingletonType<Spool::DisplayFormat>(
            "Spool", 1, 0, "Format", [](QQmlEngine *, QJSEngine *) { return new Spool::DisplayFormat; });
        qmlRegisterSingletonType<Spool::ShortcutRegistry>(
            "Spool", 1, 0, "Shortcuts", [](QQmlEngine *, QJSEngine *) { return new Spool::ShortcutRegistry; });
        qmlRegisterSingletonType<Spool::SignIn>(
            "Spool", 1, 0, "SignIn", [](QQmlEngine *, QJSEngine *) { return new Spool::SignIn; });
        qmlRegisterType<Spool::TrickplayPreviewItem>("Spool", 1, 0, "TrickplayPreviewItem");
        qmlRegisterType<Spool::PendingRowGuard>("Spool", 1, 0, "PendingRowGuard");
        qmlRegisterType<Spool::TouchSpeed>("Spool", 1, 0, "TouchSpeed");
        if (qEnvironmentVariableIsSet("SPOOL_ARTWORK_INTEGRATION"))
            m_artwork = std::make_unique<ArtworkIntegration>();
        else {
            m_componentArtwork = std::make_unique<Spool::ArtworkService>(m_settings.path(), 0, 1024 * 1024, 1, nullptr);
            qmlRegisterSingletonInstance("Spool", 1, 0, "Art", m_componentArtwork.get());
        }
    }

protected:
    // Qt starts a selector only if its window is exposed at one moment, and
    // Wayland withdraws that whenever a frame goes unanswered for 100 ms. Start
    // it when the window is back; no event loop runs before that moment.
    bool eventFilter(QObject *watched, QEvent *event) override
    {
        if (event->type() == QEvent::Show && qobject_cast<QQuickView *>(watched)
            && !QTestRootObject::instance()->windowShown())
            m_firstExpose.start(15000);
        // Windows keeps a window within the screen unless the window says how
        // large it may get, and a click beyond its edge reaches nothing.
        // GitHub's Windows machine has room for 1028x749.
        auto *shown = qobject_cast<QQuickView *>(watched);
        if (shown && shown->rootObject() && QGuiApplication::platformName() == QLatin1String("windows")) {
            const QSize wanted = shown->rootObject()->size().toSize();
            if (event->type() == QEvent::Show) {
                shown->setMaximumSize({ 8192, 8192 });
                shown->resize(wanted);
            } else if (event->type() == QEvent::Expose && shown->size() != wanted
                && !QTestRootObject::instance()->windowShown()) {
                qInfo() << "the test window is" << shown->size() << "instead of" << wanted;
            }
        }
        const auto *view = event->type() == QEvent::Expose ? qobject_cast<QQuickView *>(watched) : nullptr;
        if (view && view->isExposed()) {
            m_firstExpose.stop();
            if (QThread::currentThread()->loopLevel() > 0)
                QTimer::singleShot(0, [] {
                    if (auto *root = QTestRootObject::instance(); !root->windowShown())
                        root->setWindowShown(true);
                });
        }
        return QObject::eventFilter(watched, event);
    }

private:
    QTimer m_firstExpose;
    std::unique_ptr<QmlAccessibilityProbe> m_accessibility;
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

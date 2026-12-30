#include "provider/ProviderQmlCache.h"
#include "TestMain.h"
#include "TestRequire.h"
#include "TestWait.h"

#include <QDir>
#include <QFile>
#include <QGuiApplication>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlEngine>
#include <QTemporaryDir>
#include <QTimer>

#include <functional>
#include <memory>

namespace {
using SpoolTests::require;

void waitUntil(const std::function<bool()>& condition)
{
    // Mobile simulators compile QML slowly; keep the bound set for them.
    require(SpoolTests::waitForEvent(condition, 15000), "asynchronous QML compilation must finish");
}
}

SPOOL_TEST_MAIN("provider-qml-cache")
{
#if !defined(Q_OS_ANDROID) && !defined(SPOOL_APPLE_MOBILE)
    qputenv("QT_QPA_PLATFORM", "offscreen");
#endif
    QGuiApplication app(argc, argv);
    require(SpoolTests::waitForEvent([] { return true; }, 0), "an already-satisfied wait needs no events");
    bool queued = false;
    QTimer::singleShot(0, &app, [&] { queued = true; });
    require(SpoolTests::waitForEvent([&] { return queued; }), "a queued event wakes the waiter");
    require(!SpoolTests::waitForEvent([] { return false; }, 0), "an unmet predicate terminates at its deadline");
    bool passing = false;
    QTimer::singleShot(0, &app, [&] {
        passing = true;
        SpoolTests::turn(50); // An event loop inside this one, as while a page waits for an answer.
        passing = false;
    });
    SpoolTests::waitUntil([&] { return passing; }, "a state that has passed again still counts");
    QTemporaryDir directory;
    QTemporaryDir installedDirectory;
    require(directory.isValid() && installedDirectory.isValid(), "fixture directories created");
    require(QDir(directory.path()).mkpath("dynamic"), "nested helper directory created");
    const QUrl root = QUrl::fromLocalFile(directory.path() + '/');
    const QUrl installedRoot = QUrl::fromLocalFile(installedDirectory.path() + '/');
    const auto source = [](const QTemporaryDir& package, const QString& name, const QByteArray& bytes) {
        QFile file(package.filePath(name));
        require(file.open(QIODevice::WriteOnly), "fixture writable");
        require(file.write(bytes) == bytes.size(), "fixture written");
        return QUrl::fromLocalFile(file.fileName());
    };
    const QUrl a = source(directory, "A.qml",
        "import QtQml\nQtObject {"
        " property int value: { bindingProbe.objectName = 'evaluated'; return 42 }"
        " Component.onCompleted: probe.objectName = 'created' }");
    source(directory, "Broken.qml", "this is not QML");
    source(directory, "B.qml", "import QtQml\nQtObject { required property string label }");
    const QUrl helper = source(directory, "dynamic/Helper.qml", "import QtQml\nQtObject { property int value: 42 }");
    source(installedDirectory, "Installed.qml", "import QtQml\nQtObject { property int value: 42 }");
    QQmlEngine engine;
    QObject probe;
    QObject bindingProbe;
    engine.rootContext()->setContextProperty("probe", &probe);
    engine.rootContext()->setContextProperty("bindingProbe", &bindingProbe);
    Spool::ProviderQmlCache cache(&engine);
    // A source's page shares the app's engine, whose collector leaves dead
    // entries in weak collections: the next lookup would crash the app.
    for (const char *name : { "WeakSet", "WeakMap", "WeakRef", "FinalizationRegistry" }) {
        QQmlComponent page(&engine);
        page.setData(QByteArray("import QtQml\nQtObject {"
                                " readonly property var routes: [() => new NAME(), () => eval('new NAME()'),"
                                " () => new (Function('return this')().NAME)()]\n"
                                " readonly property int failed: routes.filter(build => {"
                                " try { build(); return false } catch (error) { return true } }).length }")
                         .replace("NAME", name),
            installedRoot);
        const std::unique_ptr<QObject> built(page.create());
        require(built && built->property("failed").toInt() == 3,
            "a page that builds a weak collection gets an error by every route");
    }
    {
        // The collector also frees what a suspended generator still holds.
        QQmlComponent page(&engine);
        page.setData("import QtQml\nQtObject {"
                     " function *steps() { yield 1 }\n"
                     " readonly property var routes: [() => steps().next(), () => [...steps()],"
                     " () => eval('(function*() { yield 1 })().next()')]\n"
                     " readonly property int failed: routes.filter(resume => {"
                     " try { resume(); return false } catch (error) { return true } }).length }",
            installedRoot);
        const std::unique_ptr<QObject> built(page.create());
        require(built && built->property("failed").toInt() == 3, "a page that resumes a generator gets an error");
    }
    int failures = 0;
    bool finished = false;
    QSet<QUrl> ready;
    QObject::connect(
        &cache, &Spool::ProviderQmlCache::componentReady, &app, [&](const QUrl& url) { ready.insert(url); });
    QObject::connect(&cache, &Spool::ProviderQmlCache::componentFailed, &app, [&](const QUrl&) { ++failures; });
    QObject::connect(&cache, &Spool::ProviderQmlCache::finished, &app, [&] { finished = true; });
    cache.setPackages({ root, root, QUrl("https://invalid.invalid/package/") });
    cache.start(30);
    require(cache.retainedCount() == 0, "warming waits for the launch delay");
    waitUntil([&] { return finished; });
    require(cache.retainedCount() == 3 && failures == 1, "unique valid provider components retained across failures");
    require(ready.contains(helper), "nested QML absent from manifest UI and imports is also warmed");
    require(probe.objectName().isEmpty() && bindingProbe.objectName().isEmpty(),
        "warming does not instantiate provider code or evaluate bindings");
    QQmlComponent activated(&engine, a, QQmlComponent::PreferSynchronous);
    std::unique_ptr<QObject> object(activated.create());
    require(object && probe.objectName() == "created", "retained component activates normally on demand");
    require(bindingProbe.objectName() == "evaluated", "bindings run only when the component is activated");
    finished = false;
    cache.setPackages({ root, installedRoot });
    waitUntil([&] { return finished; });
    require(cache.retainedCount() == 4 && failures == 1, "newly installed provider UI joins the retained cache");
    cache.setPackages({ installedRoot });
    require(cache.retainedCount() == 1, "obsolete package versions release their retained components");
    cache.clear();
    require(cache.retainedCount() == 0, "memory pressure releases retained components");
    cache.setPackages({ root });
    cache.start(0);
    QCoreApplication::processEvents();
    require(cache.retainedCount() == 0, "memory pressure does not restart idle warming");
    Spool::ProviderQmlCache cancelled(&engine);
    cancelled.setPackages({ installedRoot });
    cancelled.start(0);
    cancelled.clear();
    QCoreApplication::processEvents();
    require(cancelled.retainedCount() == 0, "shutdown before warmup cancels pending compilation");
    Spool::ProviderQmlCache replaced(&engine);
    bool replacedFinished = false;
    bool warmedObsolete = false;
    QObject::connect(&replaced, &Spool::ProviderQmlCache::finished, &app, [&] { replacedFinished = true; });
    QObject::connect(&replaced, &Spool::ProviderQmlCache::componentReady, &app,
        [&](const QUrl& url) { warmedObsolete |= root.isParentOf(url); });
    replaced.setPackages({ root });
    replaced.start(0);
    replaced.setPackages({ installedRoot });
    waitUntil([&] { return replacedFinished; });
    require(replaced.retainedCount() == 1 && !warmedObsolete,
        "replacing a package before enumeration never warms its obsolete version");
    return 0;
}

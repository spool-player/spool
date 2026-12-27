#include "app/CollectionEditingController.h"
#include "../providers/ProviderFixture.h"
#include "TestMain.h"
#include "TestRequire.h"
#include "cache/DatabaseManager.h"
#include "provider/ProviderRegistry.h"
#include "provider/SourceHub.h"

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QFile>
#include <QTemporaryDir>
#include <QThread>
#include <QTimer>
#include <cstdlib>
#include <functional>
#include <iostream>

using namespace Spool;
namespace {
using SpoolTests::require;
void waitUntil(const std::function<bool()>& condition, const char *message, int timeoutMs = 5000)
{
    QElapsedTimer timer;
    timer.start();
    while (!condition() && timer.elapsed() < timeoutMs) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
        QThread::msleep(1);
    }
    require(condition(), message);
}
QStringList entryIds(const CollectionEditingController& editor)
{
    QStringList result;
    for (const auto& value : editor.entries())
        result.append(value.toMap().value(QStringLiteral("entryId")).toString());
    return result;
}
}

SPOOL_TEST_MAIN("collection-editing")
{
    QCoreApplication app(argc, argv);
    QTemporaryDir directory;
    require(directory.isValid(), "temporary storage");
    qputenv("SPOOL_CREDENTIAL_STORE_DIR", directory.filePath(QStringLiteral("credentials")).toUtf8());
    DatabaseManager database;
    require(database.initialize(directory.filePath(QStringLiteral("cache.sqlite"))), "database opens");
    auto package = ProviderFixture::package(QStringLiteral("fixture.collections"));
    auto manifest = QJsonDocument::fromJson(package.files.value(QStringLiteral("manifest.json"))).object();
    manifest.insert(QStringLiteral("capabilities"),
        QJsonArray { QStringLiteral("collectionEditing"), QStringLiteral("itemActions") });
    package.files[QStringLiteral("manifest.json")] = QJsonDocument(manifest).toJson();
    package.manifest = *ProviderManifest::parse(package.files.value(QStringLiteral("manifest.json")));
    QFile script(SpoolTests::fixturePath("tests/providers/fixtures/collections.mjs"));
    require(script.open(QIODevice::ReadOnly), "collection fixture opens");
    package.files[QStringLiteral("logic/provider.mjs")] = script.readAll();
    const auto installs = directory.filePath(QStringLiteral("providers"));
    require(ProviderPackage::install(package, installs).has_value(), "collection fixture installs");
    ProviderRegistry registry(&database);
    QObject::connect(&registry, &ProviderRegistry::problem,
        [](const QString& message) { std::cerr << "provider startup: " << message.toStdString() << '\n'; });
    registry.setInstallDirectory(installs);
    registry.loadModules();
    SourceHub hub(&registry);
    QCoro::waitFor(registry.restore());
    const QString account = registry.finishSetup({},
        { { QStringLiteral("module"), QStringLiteral("fixture.collections") },
            { QStringLiteral("account"), QStringLiteral("one") },
            { QStringLiteral("label"), QStringLiteral("Collection account") },
            { QStringLiteral("configuration"), QVariantMap {} } });
    registry.useAccount(account);
    waitUntil([&] { return hub.source(account) != nullptr; }, "collection source starts", 30000);
    const QString container = hub.scoped(account, QStringLiteral("list"));
    CollectionEditingController editor(&hub);
    const auto setup = [&](const QString& mode = {}) {
        editor.close();
        QCoro::waitFor(hub.call(account, QStringLiteral("setup"), { { QStringLiteral("mode"), mode } }));
    };
    const auto open = [&] {
        editor.open(container, QStringLiteral("Playlist"));
        waitUntil([&] { return !editor.busy(); }, "collection loads");
    };
    const auto settled = [&] { waitUntil([&] { return !editor.busy(); }, "collection operation settles"); };
    const auto stats = [&] { return QCoro::waitFor(hub.call(account, QStringLiteral("stats"))); };

    setup();
    open();
    editor.selectEntry("second");
    QCoro::waitFor(hub.call(account, "setup", { { "mode", "missing" } }));
    editor.refresh();
    settled();
    require(!editor.problem().isEmpty() && entryIds(editor) == QStringList({ "first", "second" })
            && editor.selectedEntryId() == "second" && !editor.removable() && !editor.movable(),
        "a failed read keeps the selected occurrence visible but requires a refresh before editing");
    QCoro::waitFor(hub.call(account, "setup", { { "mode", "empty" } }));
    editor.refresh();
    settled();
    require(editor.problem().isEmpty() && editor.entries().isEmpty() && editor.selectedEntryId().isEmpty(),
        "a successful empty playlist replaces the retained entries");

    setup();
    open();
    QCoro::waitFor(hub.call(account, "setup", { { "mode", "missing" } }));
    editor.removeEntry("second");
    settled();
    require(!editor.problem().isEmpty() && editor.entries().isEmpty() && !editor.removable(),
        "a failed read after a mutation discards uncertain occurrence IDs");

    setup(QStringLiteral("slow"));
    open();
    require(entryIds(editor) == QStringList({ "first", "second" }) && editor.hasMore(),
        "first page retains both occurrences of the same media");
    require(editor.entries()[0].toMap().value("itemId") == editor.entries()[1].toMap().value("itemId")
            && editor.entries()[0].toMap().value("itemId").toString() == hub.scoped(account, "same"),
        "media identities are scoped without changing opaque occurrence IDs");
    editor.selectEntry(QStringLiteral("second"));
    editor.removeEntry(QStringLiteral("second"));
    require(editor.busy(), "a slow removal stays busy while awaiting the provider");
    editor.removeEntry(QStringLiteral("first"));
    editor.moveEntry(QStringLiteral("first"), 1);
    settled();
    require(entryIds(editor) == QStringList({ "first", "third" }) && editor.selectedEntryId() == QStringLiteral("third")
            && editor.selectedIndex() == 1,
        "removing the second duplicate retains the first and focuses its nearest surviving neighbor");
    require(stats().value("mutations").toList().size() == 1,
        "removal and movement are ignored while a mutation is pending");

    setup();
    open();
    editor.moveEntry(QStringLiteral("second"), 1);
    settled();
    require(editor.problem().isEmpty() && entryIds(editor) == QStringList({ "first", "third", "second", "fourth" })
            && editor.selectedEntryId() == QStringLiteral("second") && editor.selectedIndex() == 2,
        "moving across a page boundary loads the neighbor and retains occurrence focus");
    const auto boundary = stats();
    const auto movement = boundary.value("mutations").toList().first().toMap();
    require(movement.value("index").toInt() == 2 && movement.value("afterEntryId").toString() == "third",
        "move uses the same post-removal destination for index and anchor");
    require(!boundary.value("reads").toList().contains(QStringLiteral("p:4"))
            && boundary.value("reads").toList().contains(QStringLiteral("gap")),
        "an advancing empty page is traversed but the whole container is not fetched for an anchor");
    editor.moveEntry(QStringLiteral("second"), -1);
    settled();
    const auto upward = stats().value("mutations").toList().last().toMap();
    require(entryIds(editor) == QStringList({ "first", "second", "third", "fourth" })
            && upward.value("index").toInt() == 1 && upward.value("afterEntryId").toString() == "first",
        "moving upward uses the preceding post-removal occurrence, not the displaced row");

    setup(QStringLiteral("after"));
    open();
    editor.moveEntry(QStringLiteral("second"), -1);
    settled();
    const auto firstMove = stats().value("mutations").toList().first().toMap();
    require(entryIds(editor) == QStringList({ "second", "first" }) && firstMove.value("index").toInt() == 0
            && firstMove.contains("afterEntryId") && firstMove.value("afterEntryId").isNull(),
        "after-style moves to the first position carry an explicit null anchor");

    editor.moveEntry("second", 4);
    settled();
    require(editor.selectedIndex() == 4 && stats().value("mutations").toList().size() == 2
            && stats().value("mutations").toList().last().toMap().value("afterEntryId") == "fifth",
        "one move spans the remaining pages, including the empty one");
    editor.moveEntry("second", -4);
    settled();
    require(editor.selectedIndex() == 0 && stats().value("mutations").toList().size() == 3,
        "one move brings the same occurrence back to the top");
    setup(QStringLiteral("denied"));
    open();
    editor.moveEntry("first", 3);
    settled();
    require(editor.selectedIndex() == 0 && entryIds(editor) == QStringList({ "first", "second", "third", "fourth" })
            && editor.problem().contains(QStringLiteral("permission"))
            && stats().value("mutations").toList().size() == 1,
        "refused move restores the original row and explains why");
    setup();
    open();
    editor.moveToBottom("first");
    settled();
    require(editor.selectedIndex() == 4 && entryIds(editor).last() == "first" && !editor.hasMore()
            && stats().value("mutations").toList().size() == 1,
        "bottom is the end of the playlist, even before the last page loads");

    setup(QStringLiteral("unordered"));
    open();
    require(editor.removable() && !editor.movable(), "unordered collections permit removal but not movement");
    editor.moveEntry(QStringLiteral("first"), 1);
    require(stats().value("mutations").toList().isEmpty(), "unordered move is refused before provider dispatch");
    setup(QStringLiteral("smart"));
    open();
    require(!editor.removable() && !editor.movable(), "smart collections have no mutation controls");
    editor.removeEntry(QStringLiteral("first"));
    require(stats().value("mutations").toList().isEmpty(), "smart collection removal does not reach the provider");

    setup(QStringLiteral("uncertain"));
    open();
    editor.removeEntry(QStringLiteral("second"));
    settled();
    require(entryIds(editor) == QStringList({ "first", "third" }) && !editor.problem().isEmpty()
            && stats().value("mutations").toList().size() == 1,
        "a committed mutation with a lost response is refetched, not rolled back or repeated");
    setup(QStringLiteral("denied"));
    open();
    editor.removeEntry(QStringLiteral("second"));
    settled();
    require(entryIds(editor) == QStringList({ "first", "second" }) && !editor.removable()
            && editor.problem().contains(QStringLiteral("does not have permission")),
        "permission failure reloads policy and preserves authoritative entries");
    setup(QStringLiteral("forbidden"));
    open();
    editor.removeEntry(QStringLiteral("second"));
    settled();
    require(entryIds(editor) == QStringList({ "first", "second" }) && !editor.removable()
            && editor.problem().contains(QStringLiteral("does not have permission")),
        "forbidden counts as a permission refusal in the collection editor");

    for (const auto& mode :
        { QStringLiteral("missing"), QStringLiteral("repeat"), QStringLiteral("duplicate-entry") }) {
        setup(mode);
        open();
        require(!editor.problem().isEmpty() && editor.entries().isEmpty() && !editor.removable(),
            "invalid pagination or repeated occurrence identity cannot leave stale editable rows");
    }
    setup(QStringLiteral("forever"));
    open();
    require(!editor.problem().isEmpty() && stats().value("reads").toList().size() == 256,
        "requested-prefix collection is bounded even when every advancing page is empty");

    setup(QStringLiteral("slow"));
    editor.open(container, QStringLiteral("Slow"));
    editor.close();
    bool elapsed = false;
    QTimer::singleShot(150, [&] { elapsed = true; });
    waitUntil([&] { return elapsed; }, "late result window passes");
    require(editor.entries().isEmpty() && editor.containerId().isEmpty() && !editor.busy(),
        "closing an editor cancels its scope and prevents a late result from repopulating it");

    // The item menu removes an entry with no editor open.
    QString toast;
    bool toastIsError = false;
    QObject::connect(&editor, &CollectionEditingController::toastRequested, [&](const QString& message, bool isError) {
        toast = message;
        toastIsError = isError;
    });
    QStringList refreshed;
    const auto watch = QObject::connect(
        &hub, &SourceHub::contentChanged, [&](const QString& changed) { refreshed.append(changed); });
    const auto remove = [&](const QString& id, const QString& entry = {}) {
        toast.clear();
        refreshed.clear();
        editor.removeItem(container, hub.scoped(account, id), entry);
        waitUntil([&] { return !toast.isEmpty(); }, "a removal always says how it went");
    };
    const auto left = [&] {
        QStringList ids;
        for (const auto& row : stats().value("entries").toList())
            ids.append(row.toMap().value("entryId").toString());
        return ids;
    };
    setup();
    remove("same", "second");
    require(!toastIsError && left() == QStringList({ "first", "third", "fourth", "fifth" })
            && refreshed == QStringList({ container }),
        "the chosen occurrence goes, its twin stays, and the listing on screen is told");
    remove("fourth-media");
    require(!toastIsError && left() == QStringList({ "first", "third", "fifth" }),
        "a listing without occurrence IDs has its entry looked up, past the first page");
    setup();
    remove("same");
    require(
        toastIsError && stats().value("mutations").toList().isEmpty(), "which of two copies to take is never guessed");
    remove("missing-media");
    require(toastIsError && stats().value("mutations").toList().isEmpty(), "an item already gone removes nothing");
    setup(QStringLiteral("smart"));
    remove("same", "second");
    require(toastIsError && stats().value("mutations").toList().isEmpty(), "a read-only list is not asked to change");
    setup(QStringLiteral("denied"));
    remove("same", "second");
    require(toastIsError && toast.contains(QStringLiteral("cannot remove")) && left().contains("second"),
        "a refused removal says so");
    setup(QStringLiteral("forbidden"));
    remove("same", "second");
    require(toastIsError && toast.contains(QStringLiteral("cannot remove")) && left().contains("second"),
        "forbidden counts as a refusal for item-menu removal");
    setup(QStringLiteral("uncertain"));
    remove("same", "second");
    require(toastIsError && refreshed == QStringList({ container }) && stats().value("mutations").toList().size() == 1,
        "a removal with a lost reply is not repeated, and the listing fetches the truth");
    setup(QStringLiteral("slow"));
    toast.clear();
    editor.removeItem(container, hub.scoped(account, "same"), "second");
    editor.open(container, QStringLiteral("Playlist"));
    editor.close();
    waitUntil([&] { return !toast.isEmpty(); }, "the removal ends");
    require(!toastIsError && !left().contains("second"), "opening and closing the editor does not cancel a removal");

    // Neither the menu nor the editor acts on a list the provider describes
    // badly: what cannot be told apart is not removed.
    for (const auto& [mode, item] : { std::pair { "vague-info", "third-media" }, std::pair { "blank-entry", "same" },
             std::pair { "shared-entry", "fourth-media" } }) {
        setup(QString::fromLatin1(mode));
        remove(item);
        require(toastIsError && refreshed.isEmpty() && stats().value("mutations").toList().isEmpty(),
            "a list described badly is sent no removal");
    }
    setup(QStringLiteral("vague-info"));
    remove("same", "second");
    require(toastIsError && stats().value("mutations").toList().isEmpty(),
        "an unclear permission is not taken for one, whatever the entry");

    // One edit at a time reaches a list, wherever it was asked for, and the
    // editor never offers rows an edit under way has made wrong.
    bool staleRowsEditable = false;
    const auto watchingRows = QObject::connect(&editor, &CollectionEditingController::changed,
        [&] { staleRowsEditable |= !editor.busy() && entryIds(editor).contains(QStringLiteral("second")); });
    setup(QStringLiteral("slow-edits"));
    toast.clear();
    staleRowsEditable = false;
    editor.removeItem(container, hub.scoped(account, "same"), "second");
    editor.open(container, QStringLiteral("Playlist"));
    waitUntil([&] { return !toast.isEmpty() && !editor.busy(); }, "the editor opens after the removal");
    require(!staleRowsEditable && editor.problem().isEmpty() && entryIds(editor) == QStringList({ "first", "third" }),
        "an editor opened during a removal shows the list without the entry");

    setup(QStringLiteral("slow-edits"));
    open();
    toast.clear();
    staleRowsEditable = false;
    editor.removeItem(container, hub.scoped(account, "same"), "second");
    require(editor.busy(), "an open editor waits for a removal from elsewhere");
    editor.moveEntry(QStringLiteral("first"), 1);
    waitUntil([&] { return !toast.isEmpty() && !editor.busy(); }, "the open editor reloads");
    require(!staleRowsEditable && entryIds(editor) == QStringList({ "first", "third" })
            && stats().value("mutations").toList().size() == 1,
        "nothing is moved against rows the removal has shifted");

    setup(QStringLiteral("uncertain"));
    open();
    remove("same", "second");
    settled();
    require(toastIsError && entryIds(editor) == QStringList({ "first", "third" }),
        "an open editor fetches the truth after a removal with a lost reply");
    QObject::disconnect(watchingRows);

    setup(QStringLiteral("slow-edits"));
    int answers = 0;
    const auto counting = QObject::connect(&editor, &CollectionEditingController::toastRequested, [&] { ++answers; });
    editor.removeItem(container, hub.scoped(account, "same"), "second");
    editor.removeItem(container, hub.scoped(account, "third-media"), "third");
    waitUntil([&] { return answers == 2; }, "both removals end");
    require(left() == QStringList({ "first", "fourth", "fifth" }) && !stats().value("overlapped").toBool(),
        "two removals from one list follow each other");
    setup(QStringLiteral("slow-edits"));
    open();
    answers = 0;
    editor.moveEntry(QStringLiteral("first"), 1);
    editor.removeItem(container, hub.scoped(account, "third-media"), "third");
    waitUntil([&] { return answers == 1 && !editor.busy(); }, "the move and the removal end");
    require(left() == QStringList({ "second", "first", "fourth", "fifth" }) && !stats().value("overlapped").toBool()
            && entryIds(editor) == QStringList({ "second", "first" }),
        "a removal waits for the editor's own change");
    setup(QStringLiteral("slow-edits"));
    open();
    answers = 0;
    refreshed.clear();
    editor.moveEntry(QStringLiteral("first"), 1);
    editor.close();
    editor.removeItem(container, hub.scoped(account, "third-media"), "third");
    waitUntil([&] { return answers == 1; }, "the removal ends");
    require(left() == QStringList({ "second", "first", "fourth", "fifth" }) && !stats().value("overlapped").toBool()
            && refreshed == QStringList({ container, container }),
        "closing the editor neither abandons its change nor lets the next one overtake it");
    QObject::disconnect(counting);
    QObject::disconnect(watch);

    setup();
    const QString item = hub.scoped(account, QStringLiteral("same"));
    require(stats().value("actionReads").toInt() == 0, "catalogue use does not fetch item menus eagerly");
    int completed = -1;
    QVariantList actions;
    QString menuProblem;
    QObject::connect(
        &hub, &SourceHub::itemActionsReady, [&](int request, const QVariantList& result, const QString& problem) {
            completed = request;
            actions = result;
            menuProblem = problem;
        });
    const int menu = hub.requestItemActions(item, QStringLiteral("Movie"), container, QStringLiteral("second"));
    waitUntil([&] { return completed == menu; }, "negotiated item actions complete");
    require(menuProblem.isEmpty() && actions.size() == 2 && actions[0].toMap().value("id").toString() == "allowed"
            && !actions[1].toMap().value("enabled").toBool(),
        "negotiated account policy replaces the manifest action list and retains disabled reasons");
    QString hubToast;
    bool denied = false;
    QObject::connect(&hub, &Provider::toastRequested, [&](const QString& message, bool isError) {
        hubToast = message;
        denied = isError;
    });
    hub.runItemAction(QStringLiteral("denied"), item, QStringLiteral("Movie"), container, QStringLiteral("second"));
    waitUntil([&] { return denied; }, "disabled action is rejected with an error toast");
    require(stats().value("actionRuns").toInt() == 0, "disabled actions never invoke provider execution");
    hub.runItemAction(QStringLiteral("allowed"), item, QStringLiteral("Movie"), container, QStringLiteral("second"));
    waitUntil([&] { return stats().value("actionRuns").toInt() == 1; }, "allowed action executes");
    setup(QStringLiteral("forbidden"));
    hubToast.clear();
    denied = false;
    hub.runItemAction(QStringLiteral("allowed"), item, QStringLiteral("Movie"), container, QStringLiteral("second"));
    waitUntil([&] { return denied; }, "forbidden item action is rejected with an error toast");
    require(hubToast.contains(QStringLiteral("not permitted")),
        "forbidden counts as a permission refusal for item actions");

    setup(QStringLiteral("slow"));
    const int stale = hub.requestItemActions(item, QStringLiteral("Movie"));
    hub.cancelItemActions();
    elapsed = false;
    QTimer::singleShot(150, [&] { elapsed = true; });
    waitUntil([&] { return elapsed; }, "cancelled menu window passes");
    require(completed != stale, "a closed menu cannot publish stale permission results");

    setup();
    open();
    registry.setAccountEnabled(account, false);
    require(editor.entries().isEmpty() && !editor.removable() && !editor.busy(),
        "stopping the owning account clears the editor even after its scoped-ID mapping is removed");
    registry.setAccountEnabled(account, true);
    waitUntil([&] { return hub.source(account) != nullptr; }, "collection source restarts");
    setup();
    open();
    QCoro::waitFor(hub.call(account, QStringLiteral("dropCapabilities")));
    waitUntil([&] { return !hub.collectionEditingAvailable(container); }, "capability support is revoked");
    require(editor.entries().isEmpty() && !editor.removable() && !editor.movable(),
        "support loss clears visible entries and mutation controls");
    const int lost = hub.requestItemActions(item, QStringLiteral("Movie"));
    waitUntil([&] { return completed == lost; }, "unsupported menu resolves");
    require(actions.isEmpty(), "a new provider cannot fall back to unfiltered manifest actions after support loss");
    return 0;
}

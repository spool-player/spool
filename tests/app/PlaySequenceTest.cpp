// Seeded sequences of presses, answers and interruptions over AppController,
// looking for a road where what was asked, what plays and what is said come
// apart. After every settled round four rules hold:
//  1. the last press wins: nothing starts after it but what it asked for;
//  2. after Back or Stop nothing starts;
//  3. a press ends in a picture or in exactly one message;
//  4. no start stays open.
// A failure prints its seed and steps. The same steps, separated by ";", run
// again with SPOOL_PLAY_STEPS; SPOOL_PLAY_SEEDS=1-200 runs a range of seeds and
// SPOOL_PLAY_TALLY=1 goes on after a failure and counts them.
#include "../providers/ProviderFixture.h"
#include "TestMain.h"
#include "TestWait.h"
#include "app/AppController.h"
#include "app/GroupPlaybackController.h"
#include "app/LiveTvController.h"
#include "app/RemoteTargetsController.h"
#include "app/UserItemStateController.h"
#include "cache/DatabaseManager.h"
#include "models/MovieGridModel.h"
#include "platform/NativeAppWindow.h"
#include "player/MpvVideoItem.h"
#include "player/PlayQueueController.h"
#include "player/PlayerController.h"
#include "provider/ProviderRegistry.h"
#include "provider/SourceHub.h"

#include <QDataStream>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QTemporaryDir>
#include <QTimer>

#include <sys/stat.h>

#include <clocale>
#include <fcntl.h>
#include <iostream>
#include <random>
#include <unistd.h>

using namespace Spool;

namespace Spool {
struct PlaySequenceTestAccess {
    static void loadMore(AppController& app, const QString& album)
    {
        app.loadRestOfList({ BrowseDescriptor::folderChildren(album), {}, 2, {} }, {}, 0, false);
    }
    static size_t waiting(const AppController& app)
    {
        return app.m_pending.additions.size();
    }
    static bool stepWaits(const AppController& app)
    {
        return app.m_pending.steps.has_value();
    }
    static bool stopSettled(const AppController& app, const QString& item)
    {
        return app.m_itemState->mayWritePlay(item);
    }
    static bool eligible(const AppController& app)
    {
        return app.upNextEligible();
    }
    static void playCopy(AppController& app, const QString& original)
    {
        // Same split as a downloaded copy. The provider supplies the silent file.
        auto row = app.m_playQueue->currentItem();
        row.id = original;
        app.m_playQueue->replaceCurrent(row);
        app.m_attempt->downloadedFrom = original;
    }
    static void answerWait(GroupPlaybackController& group, int milliseconds)
    {
        group.m_answerWaitMs = milliseconds;
    }
    static bool beforeTheGroup(const AppController& app)
    {
        return app.replacing() && !app.m_attempt->grouped;
    }
    static bool localFiles(const AppController& app)
    {
        return !app.m_lastLocalFiles.isEmpty();
    }
    static bool replaced(const AppController& app)
    {
        return app.m_openingReplaced;
    }
    // What the player has been given and not shown yet, if anything.
    static QString opening(const AppController& app)
    {
        return app.m_attempt && app.m_attempt->stage == PlayAttempt::Stage::Opening ? app.m_attempt->playedId
                                                                                    : QString();
    }
};
} // namespace Spool

namespace {
using SpoolTests::require;
using SpoolTests::turn;
using SpoolTests::waitUntil;

struct Broken : std::runtime_error {
    using std::runtime_error::runtime_error;
};

bool writeSilentWav(const QString& path, int seconds)
{
    constexpr quint32 rate = 8000;
    const quint32 bytes = rate * 2 * quint32(seconds);
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly))
        return false;
    QDataStream out(&file);
    out.setByteOrder(QDataStream::LittleEndian);
    out.writeRawData("RIFF", 4);
    out << quint32(36 + bytes);
    out.writeRawData("WAVEfmt ", 8);
    out << quint32(16) << quint16(1) << quint16(1) << rate << quint32(rate * 2) << quint16(2) << quint16(16);
    out.writeRawData("data", 4);
    out << bytes;
    const QByteArray silence(int(bytes), '\0');
    out.writeRawData(silence.constData(), int(silence.size()));
    return out.status() == QDataStream::Ok;
}

// A file from outside always gets a core that can show video. This stands in
// for the render thread that would hand it a picture; the media is sound only.
class Screen {
public:
    Screen()
    {
        QObject::connect(&m_frame, &QTimer::timeout, &m_item, [this] {
            const auto pending = m_item.takePendingHandle();
            if (!pending.dirty)
                return;
            m_link->context = pending.core ? reinterpret_cast<mpv_render_context *>(this) : nullptr;
            for (const auto& completed : { pending.attachCompleted, pending.releaseCompleted }) {
                if (completed)
                    *completed = true;
            }
            emit m_item.renderContextHandoffCompleted();
        });
        m_frame.start(2);
    }

private:
    MpvVideoItem m_item;
    // Held as a renderer does, or the item takes it that there is none.
    const std::shared_ptr<MpvVideoItem::RenderLink> m_link = m_item.m_renderLink;
    QTimer m_frame;
};

// A server whose every answer the test decides: `rules` names an operation and
// how it answers, at once, with an error, or "late", once released. It also
// keeps the queue of one group, as the real server does.
const QByteArray provider = QByteArrayLiteral(R"JS(
export function createSource(configuration, host) {
    const items = {};
    for (let i = 1; i <= 4; ++i) {
        items['f' + i] = {id: 'f' + i, title: 'Film ' + i, type: 'Movie', runtimeTicks: '1200000000'};
        items['e' + i] = {id: 'e' + i, title: 'Episode ' + i, type: 'Episode', seriesId: 'show', season: 1,
            episode: i, runtimeTicks: '1200000000'};
        items['t' + i] = {id: 't' + i, title: 'Track ' + i, type: 'Audio', albumId: 'album',
            runtimeTicks: '1200000000'};
        items['c' + i] = {id: 'c' + i, title: 'Channel ' + i, type: 'TvChannel', channelNumber: String(i),
            tunable: true};
    }
    const of = letter => Object.values(items).filter(item => item.id[0] === letter);
    let rules = {}, held = [], failures = 0, at = 1000, entries = 0, sessions = 0;
    let queue = [], index = -1, television = [], resolved = [], additions = [];
    function gated(operation, reply) {
        const rule = String(rules[operation] || 'ok');
        const code = {401: 'http_401', 403: 'http_403', 500: 'http_500', none: 'operation_timeout'}[
            rule.replace('late', '')];
        const answer = () => {
            if (code) { ++failures; throw new Error(code); }
            return reply();
        };
        if (!rule.startsWith('late')) return answer();
        return new Promise(resume => held.push(resume)).then(answer);
    }
    // The group tells every member, whoever changed the queue.
    function tell(reason) {
        if (index < 0) return;
        const event = {type: 'queue', items: queue, index: index, positionTicks: '0', reason: reason, at: ++at};
        const rule = String(rules.group || 'ok');
        if (rule === 'never') return;
        if (rule === 'late') held.push(() => host.emit('group', event));
        else host.emit('group', event);
    }
    const setQueue = ids => ids.map(id => ({itemId: String(id), entryId: 'entry' + (++entries)}));
    const open = new Map();
    let mismatch = false, starts = 0, stops = 0;
    const remoteState = {state: 'stopped', commands: ['play', 'stop']};
    return {
        describe() { return {capabilities: {reporting: true, remoteTargets: true, liveTv: true, groupPlayback: true}}; },
        libraries() { return {items: []}; },
        channels() { return {items: of('c'), exhausted: true, total: 4}; },
        items(args) { return gated('items', () => ({items: args.ids.map(id => items[id]).filter(Boolean), exhausted: true})); },
        details(args) { return gated('details', () => ({item: items[args.itemId]})); },
        episodes() { return gated('episodes', () => ({items: of('e'), exhausted: true})); },
        browse(args) { return gated('browse', () => ({items: of('t').slice(args.offset || 0), total: 4, exhausted: true})); },
        resolve(args) {
            resolved.push(args.itemId);
            return gated('resolve', () => ({
                url: rules.file === 'gone' ? 'gone.wav' : rules.file === 'slow' ? 'slow.wav' : 'media.wav',
                playMethod: 'DirectPlay', live: args.itemId[0] === 'c', playSessionId: 'session' + (++sessions),
                streams: [{index: 0, type: 'Audio', codec: 'pcm_s16le', default: true}]}));
        },
        report(args) {
            const key = args.playSessionId;
            if (args.event === 'start') {
                mismatch = mismatch || open.has(key);
                open.set(key, args.itemId);
                ++starts;
            } else if (args.event === 'stop') {
                mismatch = mismatch || open.get(key) !== args.itemId;
                open.delete(key);
                ++stops;
                return gated('stop', () => ({}));
            }
            return {};
        },
        balance() { return {starts, stops, mismatch, active: Array.from(open.values())}; },
        groupJoin() { return {}; },
        groupLeave() { return {}; },
        clock() { return {received: Date.now(), sent: Date.now()}; },
        groupSend(args) {
            if (args.action === 'queue') additions.push(...args.itemIds);
            if (args.action === 'seek') return gated('seek', () => ({}));
            // Alone in the group, this member is all it waits for.
            if (args.action === 'unpause' || (args.action === 'buffering' && !args.buffering
                    && index >= 0 && args.entryId === queue[index].entryId))
                host.emit('group', {type: 'command', command: 'unpause', entryId: args.entryId || '',
                    positionTicks: args.positionTicks || '0', at: 0});
            // One that is at another film is told where the group is, as
            // Jellyfin does (WaitingGroupState).
            if (args.action === 'buffering' && index >= 0 && args.entryId !== queue[index].entryId)
                host.emit('group', {type: 'queue', items: queue, index: index, positionTicks: '0',
                    reason: 'SetCurrentItem', at: at});
            if (!['setQueue', 'play', 'next', 'previous'].includes(args.action)) return {};
            return gated('send', () => {
                if (args.action === 'setQueue') {
                    queue = setQueue(args.itemIds);
                    index = Number(args.index);
                    tell('NewPlaylist');
                } else {
                    const from = queue.findIndex(entry => entry.entryId === args.entryId);
                    const to = from + (args.action === 'next' ? 1 : args.action === 'previous' ? -1 : 0);
                    if (from < 0 || to < 0 || to >= queue.length) return {};
                    index = to;
                    tell({play: 'SetCurrentItem', next: 'NextItem', previous: 'PreviousItem'}[args.action]);
                }
                return gated('reply', () => ({}));
            });
        },
        someoneRepeats() { tell('RepeatMode'); return {}; },
        someoneElse(args) { queue = setQueue(args.ids); index = Number(args.index); tell('NewPlaylist'); return {}; },
        remoteTargets() {
            return {targets: [{id: 'tv', name: 'TV', detail: 'Fixture target', commands: ['play', 'stop'],
                origins: [], queueEditing: 'none', customControls: false}]};
        },
        remoteConnect() { return remoteState; },
        remoteState() { return remoteState; },
        remoteCommand(args) {
            if (args.command.action === 'play') television.push(args.command.itemIds[args.command.index]);
            return gated('remote', () => ({}));
        },
        setRules(args) { rules = args.rules; return {}; },
        // Nothing is watched but these.
        watched(args) {
            for (const id in items) items[id].played = args.ids.includes(id);
            return {};
        },
        release(args) {
            const from = args.last ? held.length - 1 : 0;
            held.splice(from, 1).forEach(resume => resume());
            return {held: held.length};
        },
        stats() {
            return {held: held.length, failures: failures, current: index < 0 ? '' : queue[index].itemId,
                television: television, resolved: resolved, additions: additions};
        }
    };
}
)JS");

class Fixture {
public:
    QTemporaryDir directory;
    DatabaseManager database;
    std::unique_ptr<ProviderRegistry> registry;
    std::unique_ptr<SourceHub> hub;
    Screen screen;
    std::unique_ptr<NativeAppWindow> window;
    std::unique_ptr<PlayerController> player;
    std::unique_ptr<RemoteTargetsController> remote;
    std::unique_ptr<AppController> app;
    MovieGridModel tracks { nullptr };
    QString account;
    QString other;
    QStringList messages;
    // Every item the player was given, in order; "file" is one from outside.
    QStringList starts;
    QList<int> saidBefore; // how much had been said when each of them came
    QString seenPlaying;
    int slowWriter = -1;
    int remoteChanges = 0;

    Fixture()
    {
        qputenv("SPOOL_CREDENTIAL_STORE_DIR", directory.filePath(QStringLiteral("credentials")).toUtf8());
        require(directory.isValid() && database.initialize(directory.filePath(QStringLiteral("cache.sqlite"))),
            "fixture database");
        require(QDir::setCurrent(directory.path()), "the fixture directory is the working directory");
        require(writeSilentWav(directory.filePath(QStringLiteral("media.wav")), 120), "silent media writes");
        // Opens, and has nothing to read until the test hangs up.
        require(mkfifo("slow.wav", 0600) == 0, "a slow file");
        slowWriter = ::open("slow.wav", O_RDWR | O_CLOEXEC);
        auto package = ProviderFixture::package(QStringLiteral("fixture.play-sequences"));
        auto manifest = QJsonDocument::fromJson(package.files.value(QStringLiteral("manifest.json"))).object();
        auto capabilities = manifest.value(QStringLiteral("capabilities")).toArray();
        capabilities.append(QStringLiteral("remoteTargets"));
        capabilities.append(QStringLiteral("liveTv"));
        manifest.insert(QStringLiteral("capabilities"), capabilities);
        package.files[QStringLiteral("manifest.json")] = QJsonDocument(manifest).toJson();
        package.manifest = *ProviderManifest::parse(package.files.value(QStringLiteral("manifest.json")));
        package.files[QStringLiteral("logic/provider.mjs")] = provider;
        const QString installs = directory.filePath(QStringLiteral("providers"));
        require(ProviderPackage::install(package, installs).has_value(), "fixture provider installs");
        registry = std::make_unique<ProviderRegistry>(&database);
        registry->setInstallDirectory(installs);
        registry->loadModules();
        hub = std::make_unique<SourceHub>(registry.get());
        hub->setPlaybackActive(true);
        QCoro::waitFor(registry->restore());
        account = registry->finishSetup({},
            { { QStringLiteral("module"), package.manifest.id }, { QStringLiteral("account"), QStringLiteral("a") },
                { QStringLiteral("group"), QStringLiteral("a") }, { QStringLiteral("label"), QStringLiteral("Den") },
                { QStringLiteral("configuration"), QVariantMap {} } });
        registry->useAccount(account);
        waitUntil([&] { return hub->sources().size() == 1; }, "the account starts");
        window = std::make_unique<NativeAppWindow>(QStringLiteral("play-sequence-test"));
        player = std::make_unique<PlayerController>(window.get(), hub->playback(), nullptr, QString());
        QFile config(directory.filePath(QStringLiteral("mpv.conf")));
        require(config.open(QIODevice::WriteOnly) && config.write("ao=null\n") > 0, "silent playback config");
        config.close();
        player->setMpvConfigPolicy({ MpvConfigPolicy::Mode::Custom, directory.path() });
        app = std::make_unique<AppController>(&database, hub.get(), nullptr, player.get());
        app->settings()->setValue(QStringLiteral("remote/acceptCommands"), true);
        PlaySequenceTestAccess::answerWait(*app->group(), 400);
        remote = std::make_unique<RemoteTargetsController>(hub.get(), registry.get(), nullptr);
        // An offscreen application never becomes active.
        remote->setForeground(true);
        app->attachRemoteTargets(remote.get());
        app->liveTv()->refresh();
        waitUntil([&] { return app->liveTv()->channels()->rowCount() == 4; }, "the lineup loads");
        tracks.setMovies(QCoro::waitFor(hub->fetchItemsByIds({ id("t1"), id("t2"), id("t3"), id("t4") })));

        QObject::connect(app.get(), &AppController::toastMessage,
            [this](const QString& message, bool) { messages.append(QStringLiteral("toast: ") + message); });
        QObject::connect(app.get(), &AppController::playbackRetryMessageChanged, [this] {
            if (!app->playbackRetryMessage().isEmpty())
                messages.append(QStringLiteral("retry: ") + app->playbackRetryMessage());
        });
        QObject::connect(app.get(), &AppController::playProblemChanged, [this, shown = QString()]() mutable {
            const QVariantMap problem = app->playProblem();
            const QString now
                = problem.value(QStringLiteral("issue")).toMap().value(QStringLiteral("summary")).toString();
            if (!now.isEmpty() && shown.isEmpty())
                messages.append(QStringLiteral("dialog: ") + now);
            shown = now;
        });
        QObject::connect(remote.get(), &RemoteTargetsController::busyChanged, app.get(), [this] { ++remoteChanges; });
        QObject::connect(remote.get(), &RemoteTargetsController::problemChanged, [this] {
            if (!remote->problem().isEmpty())
                messages.append(QStringLiteral("remote: ") + remote->problem());
        });
        QObject::connect(registry.get(), &ProviderRegistry::problem, app.get(), &AppController::showAccountProblem);
        const auto seen = [this] {
            const QString now = playing();
            if (now != std::exchange(seenPlaying, now) && !now.isEmpty()) {
                starts.append(now);
                saidBefore.append(int(messages.size()));
            }
        };
        QObject::connect(player.get(), &PlayerController::sessionActiveChanged, seen);
        QObject::connect(player.get(), &PlayerController::playbackStateChanged, seen);
    }

    ~Fixture()
    {
        app->attachRemoteTargets(nullptr);
        ::close(slowWriter);
    }

    QString id(const QString& raw) const
    {
        return hub->scoped(account, raw);
    }

    // What the player holds, with a picture or not.
    QString playing() const
    {
        if (!player->sessionActive())
            return {};
        return player->localPlaylist() || player->playbackItemId().isEmpty()
            ? QStringLiteral("file")
            : SourceHub::rawId(player->playbackItemId());
    }

    QVariantMap call(const char *method, const QVariantMap& arguments = {})
    {
        return QCoro::waitFor(hub->call(account, QLatin1String(method), arguments));
    }

    void command(const QVariantMap& values)
    {
        emit hub->accountEvent(account, QStringLiteral("remote"), values);
    }

    void chooseDevice(bool tv)
    {
        if (tv != remote->selectedTargetId().isEmpty())
            return;
        if (tv) {
            remote->setChooserVisible(true);
            waitUntil([&] { return remote->targets().size() > 1 && !remote->busy(); }, "the remote target is listed");
            remote->setChooserVisible(false);
            remote->selectTarget(id(QStringLiteral("tv")));
            waitUntil([&] { return !remote->busy() && !remote->selectedTargetId().isEmpty(); }, "it connects");
        } else {
            remote->selectTarget({});
            waitUntil([&] { return remote->selectedTargetId().isEmpty(); }, "back to this device");
        }
    }
};

// Runs steps, one line each: a verb, what it is about, and how the server
// answers from then on, such as "film 2 resolve=late403".
class Sequence {
public:
    Fixture f;
    QStringList done;

    void run(const QString& line)
    {
        const bool pressed = line.startsWith(QLatin1String("film ")) || line.startsWith(QLatin1String("episode "))
            || line.startsWith(QLatin1String("track "));
        step(line);
        if (last.kind != Kind::Press)
            ownPress = false;
        else if (pressed)
            ownPress = true;
    }

    void step(const QString& line)
    {
        done.append(line);
        QStringList words = line.split(QLatin1Char(' '), Qt::SkipEmptyParts);
        const QString verb = words.takeFirst();
        QVariantMap rules;
        QStringList arguments;
        for (const QString& word : words) {
            if (const auto at = word.indexOf(QLatin1Char('=')); at > 0)
                rules.insert(word.left(at), word.mid(at + 1));
            else
                arguments.append(word);
        }
        const QString what = arguments.value(0);
        if (verb == QLatin1String("settle")) {
            settle(what == QLatin1String("last"));
            return;
        }
        if (verb == QLatin1String("wait")) {
            turn(what.toInt());
            return;
        }
        if (verb == QLatin1String("release")) {
            f.call("release", { { QStringLiteral("last"), what == QLatin1String("last") } });
            turn(15);
            return;
        }
        f.call("setRules", { { QStringLiteral("rules"), rules } });
        // Reading the provider pumps events. If a command starts or finishes
        // during the read, its snapshot may already be out of date.
        int changes;
        do {
            changes = f.remoteChanges;
            const auto stats = f.call("stats");
            failed = stats.value(QStringLiteral("failures")).toInt();
            givenNow = stats.value(QStringLiteral("television")).toStringList();
            groupsNow = stats.value(QStringLiteral("current")).toString();
            if (rules.take(QStringLiteral("before")) == QStringLiteral("tv")) {
                f.call("release");
                waitUntil([&] { return !television().isEmpty(); }, "the TV received the film before the press");
            }
        } while (changes != f.remoteChanges);
        AppController& app = *f.app;
        PlayQueueController& queue = *app.playQueue();
        const bool toTv = !f.remote->selectedTargetId().isEmpty();
        if (verb == QLatin1String("film") || verb == QLatin1String("episode")) {
            const QString item = (verb == QLatin1String("film") ? u'f' : u'e') + what;
            press({ item }, toTv);
            app.playItemId(f.id(item));
        } else if (verb == QLatin1String("track")) {
            press({ u't' + what }, toTv);
            app.playFromModel(&f.tracks, what.toInt() - 1);
        } else if (verb == QLatin1String("channel")) {
            press({ u'c' + what }, toTv);
            app.liveTv()->playChannel(what.toInt() - 1);
        } else if (verb == QLatin1String("zap")) {
            // Only a channel playing can be changed, not one already replaced.
            const QString opening = SourceHub::rawId(PlaySequenceTestAccess::opening(app));
            if (!f.player->live() || !f.player->sessionActive()
                || (!opening.isEmpty() && !opening.startsWith(QLatin1Char('c')))
                || PlaySequenceTestAccess::replaced(app))
                return;
            f.command({ { QStringLiteral("command"), QStringLiteral("channelUp") } });
            // The channel playing may still answer about its own quality.
            const bool changing = quality;
            // It steps from a channel still on its way, which goes on until
            // the presses are counted.
            earlier = last.kind == Kind::Press && last.items.value(0).startsWith(u'c') ? last.items : QStringList();
            press({ SourceHub::rawId(app.liveTv()->targetChannel().id) }, toTv);
            quality = changing;
            zapped = true;
        } else if (verb == QLatin1String("file")) {
            // Refused at once in a group.
            if (app.group()->enabled())
                return;
            press({ QStringLiteral("file") });
            app.playLocalFiles({ QUrl::fromLocalFile(f.directory.filePath(what + QStringLiteral(".wav"))) });
        } else if (verb == QLatin1String("device")) {
            // Another device's command, always for this one.
            press({ what });
            f.command({ { QStringLiteral("command"), QStringLiteral("play") },
                { QStringLiteral("itemIds"), QVariantList { what } },
                { QStringLiteral("mode"), QStringLiteral("now") } });
        } else if (verb == QLatin1String("row")) {
            const int row = queue.count() > 0 ? what.toInt() % queue.count() : -1;
            if (row < 0 || f.player->localPlaylist())
                return;
            // The row that plays already keeps playing, unless the group has
            // been asked for another.
            const QString item = SourceHub::rawId(queue.itemAt(row).id);
            if (f.playing() == item && row == queue.currentIndex()
                && !(app.group()->enabled() && app.playbackStarting() && last.kind == Kind::Press))
                return;
            press({ item }, toTv);
            app.playQueueItem(row);
        } else if (verb == QLatin1String("next")) {
            if (f.player->localPlaylist() || toTv || !queue.canGoNext())
                return;
            // It counts from what was pressed last, which may start first, and
            // from the row that is current once that is settled.
            const bool starting = app.playbackStarting() && last.kind == Kind::Press && !app.group()->enabled();
            const QString from = starting ? asked.value(0) : SourceHub::rawId(queue.currentItem().id);
            QString to = SourceHub::rawId(queue.itemAt(queue.nextIndex()).id);
            if (from.startsWith(u't') || from.startsWith(u'e')) {
                if (from.endsWith(u'4'))
                    return;
                to = from.first(1) + QString::number(from.mid(1).toInt() + 1);
            } else if (starting)
                return;
            const QStringList before = starting ? last.items + earlier : QStringList();
            press({ to });
            earlier = before;
            app.playQueueNext();
        } else if (verb == QLatin1String("someone")) {
            if (!app.group()->enabled())
                return;
            // Nobody hears of it.
            if (rules.value(QStringLiteral("group")).toString() == QLatin1String("never"))
                return;
            others << what << QStringLiteral("f4");
            // A press before it may reach the group first.
            earlier = last.kind == Kind::Press ? last.items : QStringList();
            last = { { what }, handed(), f.playing(), int(f.messages.size()), int(f.starts.size()), failed,
                Kind::Others };
            f.call("someoneElse",
                { { QStringLiteral("ids"), QVariantList { what, QStringLiteral("f4") } },
                    { QStringLiteral("index"), 0 } });
        } else if (verb == QLatin1String("repeat")) {
            // Another member changes how the queue repeats, not what plays.
            if (app.group()->enabled())
                f.call("someoneRepeats");
        } else if (verb == QLatin1String("seek")) {
            if (app.group()->enabled() && f.player->fileLoaded())
                app.group()->requestSeek(5);
        } else if (verb == QLatin1String("resume")) {
            if (!app.group()->enabled() || !f.player->fileLoaded())
                return;
            app.group()->requestPause(true);
            waitUntil([&] { return f.player->paused(); }, "Pause pauses here at once");
            app.group()->requestPause(false);
            resumed = true;
        } else if (verb == QLatin1String("finish")) {
            if (!f.player->fileLoaded() || f.player->live() || f.player->localPlaylist())
                return;
            // A newer press on its way stays the one to answer.
            const QString ends = f.playing();
            if (!app.playbackStarting()) {
                last = { {}, handed(), ends, int(f.messages.size()), int(f.starts.size()), failed, Kind::Ended };
                // An older play that fails late is not the next item's failure.
                last.next = queue.canGoNext();
            }
            // A group starts its titles paused.
            f.player->setPaused(false);
            f.player->seek(119.8);
            QElapsedTimer ending;
            ending.start();
            while (f.player->sessionActive() && f.playing() == ends && f.player->positionSeconds() > 60
                && ending.elapsed() < 1000)
                turn(5);
        } else if (verb == QLatin1String("back")) {
            // As the shell: the viewer's own start first, then the page.
            const bool viewers = !app.startingPlayItemId().isEmpty();
            if (!viewers && ownPress && last.kind == Kind::Press && !last.toTv && f.messages.size() == last.messages
                && !last.items.contains(handed()))
                throw Broken("rule 2: Back has nothing to call off, and the film has yet to start");
            if (viewers)
                calledOff();
            if (!app.callOffPlay())
                app.leavePage();
            takeBack();
            if (!viewers && last.kind == Kind::Press)
                last.dismissed = true;
        } else if (verb == QLatin1String("leave")) {
            const bool viewers = !app.startingPlayItemId().isEmpty();
            if (viewers)
                calledOff();
            app.leavePage();
            takeBack();
            if (!viewers && last.kind == Kind::Press)
                last.dismissed = true;
        } else if (verb == QLatin1String("stop")) {
            calledOff();
            last.before.clear();
            quality = false;
            app.stopPlayback();
        } else if (verb == QLatin1String("quality")) {
            quality = quality || f.player->sessionActive();
            app.selectStreamingQuality(what.toInt() * 1'000'000, 0);
        } else if (verb == QLatin1String("again")) {
            if (app.playProblem().value(QStringLiteral("retry")).toBool()) {
                press(asked, toTv);
                app.retryPlay();
            } else if (!app.playbackRetryMessage().isEmpty()) {
                // What failed last, which need not be what was pressed last.
                const bool file = PlaySequenceTestAccess::localFiles(app);
                press({ file ? QStringLiteral("file") : SourceHub::rawId(app.playingItemId()) });
                app.retryPlayback();
            }
        } else if (verb == QLatin1String("signin")) {
            if (app.playProblem().value(QStringLiteral("issue")).toMap().value(QStringLiteral("action")).toString()
                != QLatin1String("signIn"))
                return;
            app.keepPlayForSignIn();
            app.leavePage();
            if (what == QLatin1String("ok"))
                press(asked, toTv);
            else
                calledOff();
            app.playAfterSignIn(f.account, what == QLatin1String("ok"));
        } else if (verb == QLatin1String("join")) {
            app.group()->joinGroup(f.id(QStringLiteral("room")));
            waitUntil([&] { return app.group()->enabled(); }, "the group is joined");
        } else if (verb == QLatin1String("ungroup")) {
            if (!app.group()->enabled())
                return;
            // A press the group has not been given yet goes on without it.
            const bool grouped = (last.kind == Kind::Press && !PlaySequenceTestAccess::beforeTheGroup(app))
                || last.kind == Kind::Others;
            // What the player already has from the group goes on playing.
            if (grouped && f.player->sessionActive())
                last.before = SourceHub::rawId(f.player->playbackItemId());
            if (grouped) {
                // What was said until now answered the press.
                last.messages = int(f.messages.size());
                last.handed = handed();
            }
            app.group()->leaveGroup();
            if (grouped)
                last.kind = Kind::Left;
        } else if (verb == QLatin1String("tv")) {
            f.chooseDevice(true);
        } else if (verb == QLatin1String("here")) {
            f.chooseDevice(false);
        } else {
            throw std::logic_error("unknown step: " + line.toStdString());
        }
    }

private:
    enum class Kind {
        None,
        Press, // somebody here, or another device, asked for something
        Others, // someone in the group did
        Ended, // the item played to its end
        CalledOff, // Back or Stop
        Left // the group, in the middle of a start
    };
    struct Last {
        QStringList items; // what it may start
        QString handed; // what the player had already been given, open yet or not
        QString before; // what played when it was pressed
        int messages = 0;
        int starts = 0;
        int failures = 0;
        Kind kind = Kind::None;
        bool toTv = false;
        bool next = false; // something follows the item that ends
        bool dismissed = false;
        bool grouped = false;
        QString groups; // what the group was at when it was pressed
    };
    Last last;
    int failed = 0; // answers so far that were errors
    QStringList asked; // by the last press, for Try again in a later round
    bool quality = false; // tried in this round, so one more message may say it failed
    bool resumed = false; // paused and played again in this round
    bool zapped = false; // a channel was stepped to in this round; it tunes once the presses stop
    QStringList earlier; // what was pressed just before that or a channel step
    QStringList others; // what somebody else gave the group in this round
    QString groupsNow; // what the group is at before this step
    bool ownPress = false; // the last press was one on a title, which Back takes back
    QString wantedThere; // the last press that is to reach the television
    int saidBefore = 0; // when it was pressed
    QStringList givenNow; // what the television had been given before this step
    QStringList givenBefore; // and before that press
    int sent = 0; // to another device in this round, each of which still answers for itself

    QString handed() const
    {
        const QString opening = PlaySequenceTestAccess::opening(*f.app);
        return SourceHub::rawId(opening.isEmpty() ? f.player->playbackItemId() : opening);
    }

    int failures()
    {
        return f.call("stats").value(QStringLiteral("failures")).toInt();
    }

    QStringList television()
    {
        return f.call("stats").value(QStringLiteral("television")).toStringList();
    }

    void press(const QStringList& items, bool toTv = false)
    {
        ownPress = false;
        wantedThere = toTv ? items.value(0) : QString();
        saidBefore = int(f.messages.size());
        givenBefore = givenNow;
        last
            = { items, handed(), f.playing(), int(f.messages.size()), int(f.starts.size()), failed, Kind::Press, toTv };
        last.grouped = f.app->group()->enabled();
        last.groups = groupsNow;
        quality = false;
        sent += toTv;
        asked = items;
    }

    // What the television has been given it keeps; nothing more goes there.
    void takeBack()
    {
        wantedThere.clear();
        givenBefore = givenNow;
    }

    void calledOff()
    {
        takeBack();
        // Back does not call off the group's next item, only presses.
        const bool ending = f.app->group()->enabled() && last.kind == Kind::Ended;
        last = { {}, handed(), f.playing(), int(f.messages.size()), int(f.starts.size()), failed, Kind::CalledOff };
        last.next = ending;
        // What still plays may answer about its own quality.
        quality = quality && f.player->sessionActive();
    }

    bool open()
    {
        AppController& app = *f.app;
        return app.playbackStarting() || app.property("busy").toBool() || app.property("playbackTransition").toBool()
            || app.playbackRetrying() || f.remote->busy() || app.group()->waitingForPlayback()
            || PlaySequenceTestAccess::stepWaits(app)
            || (f.player->sessionActive() && !f.player->playbackStarted() && f.player->errorText().isEmpty());
    }

    // Every answer still out comes in, in either order, and nothing moves.
    void settle(bool newestFirst)
    {
        // Whoever reads the slow file sees it end with nothing in it.
        ::close(std::exchange(f.slowWriter, -1));
        const auto hangUp = [] { ::close(::open("slow.wav", O_WRONLY | O_NONBLOCK | O_CLOEXEC)); };
        QElapsedTimer elapsed;
        elapsed.start();
        QElapsedTimer quiet;
        quiet.start();
        // Longer than channel presses gather for.
        const int calm = zapped ? 560 : 60;
        // The limit is for a start that hangs, not for a busy machine.
        while ((open() || quiet.elapsed() < calm) && elapsed.elapsed() < 30000) {
            hangUp();
            const bool more = f.call("stats").value(QStringLiteral("held")).toInt() > 0;
            if (more)
                f.call("release", { { QStringLiteral("last"), newestFirst } });
            const bool moving = more || open();
            turn(10);
            if (moving || open())
                quiet.restart();
        }
        f.slowWriter = ::open("slow.wav", O_RDWR | O_CLOEXEC);
        check();
        last = {};
        quality = zapped = resumed = false;
        sent = 0;
        givenNow = television();
        takeBack();
        others.clear();
        earlier.clear();
        f.app->dismissPlayProblem();
    }

    void check()
    {
        AppController& app = *f.app;
        const QString playing = f.playing();
        const bool picture = f.player->playbackStarted() && f.player->sessionActive();
        // A refused seek speaks for itself, whatever else is on its way.
        QStringList said
            = f.messages.mid(last.messages).filter(QRegularExpression(QStringLiteral("^(?!toast: Seek: )")));
        // What was sent to another device before the last press is still played
        // or refused there.
        for (int before = sent - last.toTv; before > 0; --before) {
            const auto refused = std::find_if(said.begin(), said.end(),
                [](const QString& message) { return message.startsWith(QLatin1String("remote: ")); });
            // They read the same, so one of them may be the last one's.
            if (refused != said.end() && (!last.toTv || said.size() > 1))
                said.erase(refused);
        }
        QStringList started = f.starts.mid(last.starts);
        const QString state = QStringLiteral("plays: %1%2, started: %3, said: %4")
                                  .arg(playing.isEmpty() ? QStringLiteral("nothing") : playing,
                                      picture ? QString() : QStringLiteral(" (no picture)"), started.join(u','),
                                      said.join(QStringLiteral(" | ")));
        if (qEnvironmentVariableIsSet("SPOOL_PLAY_STEPS"))
            std::cout << "settled: " << qPrintable(state) << "\n";
        const auto fail
            = [&](const QString& rule) { throw Broken((rule + QStringLiteral("\n    ") + state).toStdString()); };
        if (app.playbackStarting())
            fail(QStringLiteral("rule 4: a start stays open"));
        if (app.property("busy").toBool() || app.property("playbackTransition").toBool() || app.playbackRetrying())
            fail(QStringLiteral("rule 4: something still looks busy (%1)").arg(app.property("busyText").toString()));
        const auto given = television().mid(givenBefore.size());
        if (wantedThere.isEmpty() && !given.isEmpty())
            fail(QStringLiteral("rule 2: the television was given \"%1\" after all").arg(given.join(u',')));
        if (!wantedThere.isEmpty()) {
            // A refusal by the television is about what it was given; what it
            // never got needs an answer of its own.
            const auto lookups = f.messages.mid(saidBefore).filter(QRegularExpression(QStringLiteral("^(?!remote: )")));
            if (given.isEmpty() ? lookups.isEmpty() : given.constLast() != wantedThere)
                fail(QStringLiteral("rule 1: the television was given \"%1\", not %2")
                        .arg(given.join(u','), wantedThere));
        }
        if (app.group()->waitingForPlayback())
            fail(QStringLiteral("rule 4: the player still waits for the group"));
        if (resumed && f.player->fileLoaded() && f.player->paused())
            fail(QStringLiteral("rule 4: Resume was pressed and the film stands still"));
        if (last.kind == Kind::None)
            return;
        // The group's title may start after a Play of ours that failed.
        // A stream that breaks in a group may have left it since.
        const QString groups = app.group()->enabled() || last.grouped
            ? f.call("stats").value(QStringLiteral("current")).toString()
            : QString();
        if (last.kind == Kind::CalledOff || last.kind == Kind::Left) {
            // Their choice may reach this device after Back.
            started.removeIf([&](const QString& item) { return others.contains(item); });
            if (others.contains(playing))
                return;
            if (!started.isEmpty() && last.kind == Kind::CalledOff)
                fail(QStringLiteral("rule 2: something started after Back or Stop"));
            if (!playing.isEmpty() && playing != last.before)
                fail(QStringLiteral("rule 2: something else plays after Back or Stop"));
            // Theirs may fail, and so may the group's next title.
            const int theirs = last.kind == Kind::CalledOff && (last.next || !others.isEmpty()) ? 1 : 0;
            // So may a stream the player keeps: what the group had handed over
            // already, or what plays on while its other quality is refused.
            // That failure is about the title it holds, and offers a retry.
            const bool kept = last.kind == Kind::Left ? !last.handed.isEmpty() : quality;
            const auto own = said.filter(QRegularExpression(QStringLiteral("^(retry|dialog): ")));
            const bool aboutKept = SourceHub::rawId(app.playingItemId()) == last.handed;
            if (said.size() > theirs && !(kept && aboutKept && said.size() == theirs + 1 && !own.isEmpty()))
                fail(QStringLiteral("rule 3: a Play that was called off still speaks"));
            return;
        }
        if (last.kind == Kind::Ended) {
            // The next one starts, or nothing is next, or one message says why.
            const bool failed = failures() > last.failures;
            if (said.size() > 1 || (picture && !said.isEmpty()))
                fail(QStringLiteral("rule 3: more than one answer at the end of an item"));
            if (!picture && last.next && failed && said.isEmpty())
                fail(QStringLiteral("rule 3: the next item failed and nothing says so"));
            return;
        }
        started.removeIf([&](const QString& item) {
            return last.items.contains(item) || others.contains(item) || earlier.contains(item) || item == groups
                || item == last.handed;
        });
        if (!started.isEmpty())
            fail(QStringLiteral("rule 1: something else started after the last press"));
        const bool shown = picture
            && (last.items.contains(playing) || others.contains(playing)
                || (playing == groups && playing != last.before));
        // What was asked for again may play on behind the message.
        // A press that failed has its message, and then this member goes where
        // the group is: to a film of its own, or to the one asked for, if it
        // was there before or its answer came too late. That one may fail too.
        bool follows
            = !groups.isEmpty() && groups != last.before && (!last.items.contains(groups) || groups == last.groups);
        for (int start = last.starts; start < f.starts.size(); ++start)
            follows = follows || (f.starts.at(start) == groups && f.saidBefore.at(start) > last.messages);
        const int allowed = (!shown || playing == last.before || follows ? 1 : 0) + (quality ? 1 : 0)
            + (!others.isEmpty() || (follows && !shown) ? 1 : 0);
        if (last.toTv) {
            // It plays there, so not here as well, or it could not be sent.
            // What plays here meanwhile may answer about its own quality.
            if (said.size() > 1 + quality || (said.isEmpty() && !playing.isEmpty() && !last.dismissed))
                fail(QStringLiteral("rule 3: a play sent to another device has no single end"));
            return;
        }
        if (said.size() > allowed)
            fail(QStringLiteral("rule 3: more than one answer"));
        // Opening a file from outside fails in words of its own.
        if (!last.items.contains(QStringLiteral("file"))
            && !said.filter(QRegularExpression(QStringLiteral("^retry: (This isn't|Spool couldn't read)"))).isEmpty())
            fail(QStringLiteral("rule 3: the answer is about something else"));
        // A channel stepped to is asked for once the presses stop, and only
        // then can anything be said about it. A group is
        // asked first and may refuse it.
        if (zapped && !shown && !last.dismissed && !app.group()->enabled() && last.items.value(0).startsWith(u'c')
            && !f.call("stats").value(QStringLiteral("resolved")).toStringList().contains(last.items.value(0)))
            fail(QStringLiteral("rule 1: the last channel was never asked for"));
        if (!shown && said.isEmpty() && !last.dismissed)
            fail(QStringLiteral("rule 3: neither a picture nor a message"));
        if (!picture && !playing.isEmpty())
            fail(QStringLiteral("rule 3: a session without a picture"));
    }
};

// The shortest steps to every fault found so far.
constexpr const char *kKnown[] {
    "join;film 1;settle;film 2;settle",
    "join;film 1 group=never;settle",
    "join;film 1 group=late;wait 40;back;settle",
    "join;film 1 resolve=late;wait 60;ungroup;settle",
    "join;track 1;settle;row 3 group=late;wait 40;back;settle",
    "tv;film 1 remote=late;wait 40;file media;settle",
    "channel 1;settle;zap;film 1;settle",
    "channel 1;settle;zap;wait 40;film 1;wait 600;settle",
    "channel 1;settle;film 1 details=late;wait 30;zap;settle",
    "file slow;wait 50;film 1 details=late;settle",
    "join;someone f1 items=401;settle",
    "device e2;settle;finish episodes=500;settle",
    "film 2;settle;episode 3 details=latenone;wait 60;finish items=late401;settle first",
    "join;track 1;settle;next send=403;settle",
    "join;track 1;settle;row 3 send=403;settle",
    "film 1 details=late401;wait 30;back;settle",
    "film 1 resolve=late401;wait 60;back;settle",
    "tv;film 1 remote=500;settle",
    "join;episode 3 send=403;settle;row 2;settle",
    "film 4 file=slow;wait 60;film 1 resolve=late403;settle",
    "join;film 1;settle;episode 3 details=late500;wait 55;finish send=500;settle",
    "join;film 1 items=latenone;wait 60;leave;settle",
    "channel 2;settle;zap;wait 20;back;settle",
    "film 1;settle;tv;film 2 remote=late;wait 25;film 3;settle",
    "file gone;wait 4;film 2 details=late;settle",
    "file gone;wait 8;film 2 details=late;settle",
    "channel 2;settle;film 3 resolve=500;wait 60;zap;quality 2;settle",
    "join;track 1;settle;someone e2 items=late500;settle;row 3 send=401;settle",
    "channel 4 file=gone;zap;row 3;settle",
    "channel 2;settle;channel 4 file=gone;zap;row 3;settle",
    "join;episode 1;settle;quality 3 file=slow;wait 20;film 1 details=late403 resolve=late403;wait 30;settle",
    "device f4 details=latenone browse=latenone;wait 60;track 2;wait 55;settle last",
    "film 1;settle;film 1 resolve=late500;wait 55;finish;settle",
    "join;film 2 group=late;wait 55;film 4;wait 35;film 2;wait 30;settle last",
    "join;film 1;settle;channel 3;someone f1 items=late401;wait 5;settle last",
    "join;channel 4;settle;film 4 resolve=latenone group=late;zap items=401 resolve=late403;settle first",
    "join;channel 4;settle;film 4 resolve=latenone group=late;wait 30;zap items=401 resolve=late403;settle first",
    "join;film 1;settle;finish send=500;settle;channel 3;someone f1 items=late401;settle last",
    // Only the newest press is waited for: its answer too late, after another
    // press, after a lost one, or beside somebody else's change or a refused
    // seek.
    "join;film 1;settle;film 2 group=late;wait 40;back;wait 450;settle",
    "join;film 1;settle;film 2 group=never;wait 40;film 3 details=500;wait 450;settle",
    "join;film 1 group=late;wait 500;settle",
    "join;film 1 group=never;wait 40;stop;film 1;settle",
    "join;film 1 items=late;wait 60;repeat;wait 20;settle",
    "join;film 1 items=late;wait 60;repeat;wait 20;back;settle",
    "join;film 1;settle;seek seek=late500;film 2 group=late;wait 40;release;settle",
    "join;someone f2 items=late401;wait 40;ungroup;settle",
    "join;someone e2;device t3 items=late500;wait 50;settle",
    "join;film 1 items=late reply=late500;wait 40;release last;wait 20;settle",
    "join;track 1;settle;row 3 group=late;wait 20;row 4;settle;resume;settle",
    "join;film 1;settle;film 2 group=late;wait 20;back;settle;resume;settle",
    "join;someone e2;settle;finish group=late;film 1 details=401 resolve=403;settle",
    "join;someone e3;settle;episode 1 items=late;episode 3 group=never;settle",
    "join;someone f4;settle;row 1 group=never;wait 20;repeat;settle",
    // The viewer's Play for the television waits for the one before it, and
    // what plays here goes on to its next track meanwhile.
    "track 1;settle;tv;film 2 remote=late;wait 30;film 3 remote=late;wait 40;finish;wait 80;settle",
    "track 1;settle;tv;film 2 remote=late;wait 30;film 3 remote=late;wait 40;finish;wait 80;stop;settle",
    // The next channel is pressed while the one before it is refused.
    "channel 1;settle;zap resolve=late500;wait 560;zap;wait 20;release;settle",
    "channel 1;settle;zap resolve=late500;wait 560;zap resolve=late500;wait 20;release;settle",
    // An episode that ends while another row is current.
    "here;file slow;wait 25;episode 3;settle last;release last;wait 15;row 3 episodes=late resolve=late401;wait 20;"
    "release last;wait 20;film 4 details=late403 episodes=403;wait 5;settle first;finish resolve=late403;wait 15;"
    "settle last",
};

// The steps of one seed. Rounds of one to four presses, answers and
// interruptions, each closed by settling.
QStringList stepsOf(quint32 seed)
{
    std::mt19937 random(seed);
    const auto below = [&](int count) { return int(random() % quint32(count)); };
    const auto one = [&](std::initializer_list<const char *> choices) {
        return QLatin1String(*(choices.begin() + below(int(choices.size()))));
    };
    const auto number = [&](int count) { return QString::number(1 + below(count)); };
    const bool group = seed % 3 == 1;
    const bool device = seed % 3 == 2;
    const bool live = seed % 6 == 0;
    // Which of the operations a step needs answers badly or late.
    const auto rules = [&] {
        QString text;
        for (const char *operation : { "details", "items", "episodes", "browse", "resolve", "send", "remote" }) {
            if (below(device && qstrcmp(operation, "remote") == 0 ? 2 : 3) != 0)
                continue;
            text += QLatin1Char(' ') + QLatin1String(operation) + QLatin1Char('=')
                + one({ "late", "late", "late401", "late403", "late500", "latenone", "401", "403", "500" });
        }
        if (below(6) == 0)
            text += QStringLiteral(" file=") + one({ "gone", "slow" });
        if (group && below(3) == 0)
            text += QStringLiteral(" group=") + one({ "late", "late", "never" });
        return text;
    };
    QStringList steps;
    if (group)
        steps.append(QStringLiteral("join"));
    if (live || below(2) == 0)
        steps << (live ? QStringLiteral("channel ") + number(4) : QStringLiteral("film 1")) << QStringLiteral("settle");
    const int rounds = 3 + below(3);
    for (int round = 0; round < rounds; ++round) {
        if (device && below(2) == 0)
            steps.append(one({ "tv", "here" }));
        const int count = 1 + below(4);
        for (int step = 0; step < count; ++step) {
            switch (live && below(4) == 0 ? 7 : device && below(5) == 0 ? 8 : below(group ? 20 : 18)) {
            case 0:
            case 1:
            case 2:
                steps.append(QStringLiteral("film ") + number(4) + rules());
                break;
            case 3:
            case 4:
                steps.append(QStringLiteral("episode ") + number(4) + rules());
                break;
            case 5:
                steps.append(QStringLiteral("track ") + number(4) + rules());
                break;
            case 6:
                steps.append(QStringLiteral("channel ") + number(4) + rules());
                break;
            case 7:
                steps.append(QStringLiteral("zap") + rules());
                break;
            case 8:
                steps.append(QStringLiteral("file ") + one({ "media", "gone", "slow" }));
                break;
            case 9:
                steps.append(QStringLiteral("device ") + one({ "f", "t", "e" }) + number(4) + rules());
                break;
            case 10:
                steps.append(QStringLiteral("row ") + number(4) + rules());
                break;
            case 11:
                steps.append(QStringLiteral("next") + rules());
                break;
            case 12:
                steps.append(one({ "back", "back", "leave", "stop" }));
                break;
            case 13:
                steps.append(QStringLiteral("again") + rules());
                break;
            case 14:
                steps.append(QStringLiteral("signin ") + one({ "ok", "ok", "failed" }));
                break;
            case 15:
                steps.append(QStringLiteral("quality ") + number(6) + rules());
                break;
            case 16:
                steps.append(QStringLiteral("release ") + one({ "first", "last" }));
                break;
            case 17:
                steps.append(QStringLiteral("finish") + rules());
                break;
            case 18:
                steps.append(QStringLiteral("someone f") + number(3) + rules());
                break;
            case 19:
                steps.append(below(4) == 0 ? QStringLiteral("ungroup") : QStringLiteral("someone e") + number(3));
                break;
            }
            if (below(3) != 0)
                steps.append(QStringLiteral("wait ") + QString::number(5 * (1 + below(12))));
        }
        steps.append(QStringLiteral("settle ") + one({ "first", "last" }));
    }
    return steps;
}

void refusedTitleLeavesFilesPlaying()
{
    Fixture f;
    const auto file = QUrl::fromLocalFile(f.directory.filePath("media.wav"));
    f.app->playLocalFiles({ file, file });
    auto *queue = f.app->playQueue();
    waitUntil([&] { return f.player->playbackStarted() && queue->count() == 2; }, "both files are in the queue");
    f.app->setProperty("playerMinimized", true);
    const auto files = queue->nowPlayingQueue();
    const QString a = f.id("f1");
    f.call("setRules", { { "rules", QVariantMap { { "resolve", "500" } } } });
    f.app->playItemId(a);
    waitUntil([&] { return f.app->playProblem().value("itemId") == a; }, "the film is refused");
    require(f.player->localPlaylist() && queue->canGoNext() && queue->currentItem().id == files.front().itemId,
        "the first file still plays with Next available");
    f.app->playQueueNext();
    waitUntil([&] { return queue->currentItem().id == files.back().itemId && queue->canGoPrevious(); },
        "Next shows the second file with Previous available");
    const auto title = QCoro::waitFor(f.hub->fetchItemDetails(a));
    f.app->addToQueueFromItem(title);
    f.app->playNextFromItem(title);
    require(queue->count() == 2 && f.messages.filter("opened files play").size() == 2,
        "a title that would never play behind the files is refused aloud");
    f.command({ { "command", "play" }, { "itemIds", QVariantList { "f2", "f3" } }, { "mode", "last" } });
    waitUntil([&] { return f.messages.filter("opened files play").size() == 3; }, "another device is refused once");
    require(queue->count() == 2, "and nothing waits behind the files");
    queue->flushPersistence();
    require(!QCoro::waitFor(f.database.loadSettingAsync("playback/localQueue")).contains("local-playlist:"),
        "loose files stay out of the saved queue");
    f.call("setRules", { { "rules", QVariantMap {} } });
    f.app->retryPlay();
    waitUntil([&] { return !f.player->localPlaylist() && f.player->playbackStarted() && f.app->playingItemId() == a; },
        "Try again plays the refused film");
}

QStringList queued(const Fixture& f)
{
    QStringList ids;
    for (const auto& entry : f.app->playQueue()->nowPlayingQueue())
        ids.append(SourceHub::rawId(entry.itemId));
    return ids;
}

QStringList queueRows(const Fixture& f)
{
    QStringList rows;
    for (int position = 0; position < f.app->playQueue()->count(); ++position)
        rows.append(f.app->playQueue()->reportingEntryId(position));
    return rows;
}

void playFilmInTheBar(Fixture& f, const QString& film)
{
    f.app->playItemId(f.id(film));
    waitUntil([&] { return f.player->playbackStarted() && f.playing() == film; }, "the film plays");
    f.app->setProperty("playerMinimized", true);
}

void finishTitle(Fixture& f, const QString& next)
{
    f.player->seek(119.8);
    waitUntil([&] { return f.playing() == next && (next.isEmpty() || f.player->playbackStarted()); },
        next.isEmpty() ? "nothing follows" : "the next title starts");
}

MovieItem titleOf(Fixture& f, const QString& id)
{
    return QCoro::waitFor(f.hub->fetchItemDetails(f.id(id)));
}

// A Play that comes to nothing changes nothing: neither the film beside the
// pages, nor its queue, nor what follows it.
void failedPlayChangesNothing(const QVariantMap& rules)
{
    Fixture f;
    const auto films = QCoro::waitFor(f.hub->fetchItemsByIds({ f.id("f2"), f.id("f4") }));
    playFilmInTheBar(f, "f1");
    f.app->addToQueueFromItem(films.front());
    const QStringList rows = queueRows(f);
    f.call("setRules", { { "rules", rules } });
    f.app->playItemId(f.id("f3"));
    waitUntil([&] { return f.app->playProblem().value("itemId") == f.id("f3"); }, "the other film is refused");
    require(f.playing() == "f1" && f.app->playingItemId() == f.id("f1"), "the first film still plays");
    require(queueRows(f) == rows && queued(f) == QStringList({ "f1", "f2" })
            && f.app->playQueue()->currentItem().id == f.id("f1"),
        "with its own queue");
    f.app->dismissPlayProblem();
    // The next title can be refused as well.
    if (rules.contains("resolve")) {
        const auto said = f.messages.size();
        f.app->playQueueNext();
        waitUntil([&] { return f.messages.size() == said + 1 && !f.app->playbackStarting(); }, "Next is refused");
        require(f.playing() == "f1" && queueRows(f) == rows && f.app->playQueue()->currentItem().id == f.id("f1"),
            "and the film before it plays on");
        f.app->dismissPlayProblem();
    }
    f.call("setRules", { { "rules", QVariantMap {} } });
    f.app->playNextFromItem(films.back());
    require(queued(f) == QStringList({ "f1", "f4", "f2" }), "a title still goes next");
    finishTitle(f, "f4");
    finishTitle(f, "f2");
}

// What is queued while another Play is on its way goes behind whatever plays
// in the end.
void queuedWhileUndecided(bool refused)
{
    Fixture f;
    const MovieItem film = titleOf(f, "f2");
    playFilmInTheBar(f, "f1");
    f.call("setRules", { { "rules", QVariantMap { { "resolve", refused ? "late500" : "late" } } } });
    f.app->playItemId(f.id("f3"));
    waitUntil([&] { return f.call("stats").value("held").toInt() == 1; }, "the other film is being asked for");
    f.app->addToQueueFromItem(film);
    f.call("setRules", { { "rules", QVariantMap {} } });
    f.call("release");
    const QString plays = refused ? "f1" : "f3";
    waitUntil([&] { return queued(f) == QStringList({ plays, "f2" }); }, "the title waits behind what plays");
    waitUntil([&] { return f.playing() == plays && f.player->playbackStarted(); }, "which is the right film");
    f.app->dismissPlayProblem();
    finishTitle(f, "f2");
}

void queuedWhileLeavingFiles()
{
    Fixture f;
    const auto file = QUrl::fromLocalFile(f.directory.filePath("media.wav"));
    f.app->playLocalFiles({ file });
    waitUntil([&] { return f.player->playbackStarted() && f.player->localPlaylist(); }, "a file plays");
    f.call("setRules", { { "rules", QVariantMap { { "resolve", "late" } } } });
    f.command({ { "command", "play" }, { "itemIds", QVariantList { "f1" } } });
    waitUntil([&] { return f.call("stats").value("held").toInt() == 1; }, "a remote title waits");
    f.app->addToQueueFromItem(titleOf(f, "f2"));
    f.command({ { "command", "play" }, { "itemIds", QVariantList { "f3" } }, { "mode", "last" } });
    waitUntil([&] { return PlaySequenceTestAccess::waiting(*f.app) == 2; }, "both additions wait");
    f.call("release");
    waitUntil([&] { return f.playing() == "f1" && f.player->playbackStarted(); }, "the remote title plays");
    require(queued(f) == QStringList({ "f1", "f2", "f3" }), "local and remote additions follow the remote title");
}

void queueingSaysWhatHappens()
{
    Fixture f;
    const MovieItem second = titleOf(f, "f2");
    const MovieItem third = titleOf(f, "f3");
    playFilmInTheBar(f, "f1");
    const auto said = [&](const QString& text) { return f.messages.last() == "toast: " + text; };
    f.app->addToQueueFromItem(second);
    require(said(QStringLiteral("“Film 2” plays next.")), "the first title plays next");
    f.app->addToQueueFromItem(third);
    f.app->addToQueueFromItem(second);
    require(said(QStringLiteral("“Film 2” plays after “Film 3”.")), "the same film again plays after the last one");
    f.app->playQueue()->setRepeatMode("RepeatOne");
    f.app->playNextFromItem(third);
    require(said(QStringLiteral("“Film 3” waits while “Film 1” repeats.")), "a title that repeats lets nothing follow");
    f.chooseDevice(true);
    f.app->addToQueueFromItem(second);
    waitUntil([&] { return said(QStringLiteral("“Film 2” sent to the queue on TV.")); }, "a device is named");
    f.chooseDevice(false);
    f.app->group()->joinGroup(f.id("room"));
    waitUntil([&] { return f.app->group()->enabled(); }, "the group joins");
    f.app->addToQueueFromItem(second);
    waitUntil([&] { return said(QStringLiteral("“Film 2” added to the group’s queue.")); }, "and so is the group");
}

// Next and Previous count from the title last asked for, in the list it is in,
// and Back takes back that title alone.
class Stepping : public Fixture {
public:
    PlayQueueController& queue = *app->playQueue();

    Stepping()
    {
        app->settings()->setValue("playback/autoAdvanceEpisodes", true);
    }
    void rules(const QVariantMap& value)
    {
        call("setRules", { { "rules", value } });
    }
    void held(int count)
    {
        waitUntil([&] { return call("stats").value("held").toInt() == count; }, "the source holds the answers");
    }
    int asked(const QString& id)
    {
        return int(call("stats").value("resolved").toStringList().count(id));
    }
    // It plays, and nothing else is on its way.
    void plays(const QString& id, const char *why)
    {
        waitUntil([&] { return playing() == id && player->playbackStarted() && !app->playbackStarting(); }, why);
        turn(60);
        require(playing() == id && !app->playbackStarting() && queue.currentItem().id == this->id(id), why);
    }
    void remotePlay(const QStringList& ids, const QString& mode = "now")
    {
        command({ { "command", "play" }, { "itemIds", ids }, { "mode", mode } });
    }
    void releaseAll()
    {
        rules({});
        while (call("release").value("held").toInt() > 0) {
        }
    }
};

void addSecondSource(Fixture& f)
{
    f.other = f.registry->finishSetup({},
        { { "module", "fixture.play-sequences" }, { "account", "b" }, { "group", "b" }, { "label", "b" },
            { "configuration", QVariantMap {} } });
    waitUntil([&] { return f.hub->sources().size() == 2; }, "the second source starts");
}

void expiredStopFromAnotherAccount(bool dialog)
{
    Stepping f;
    addSecondSource(f);
    f.app->playItemId(f.id("f1"));
    f.plays("f1", "a film plays from the first account");
    const auto other = [&](const QString& method, const QVariantMap& arguments = {}) {
        return QCoro::waitFor(f.hub->call(f.other, method, arguments));
    };
    other("setRules", { { "rules", QVariantMap { { "resolve", dialog ? "500" : "late" } } } });
    f.app->playItemId(f.hub->scoped(f.other, "f2"));
    if (dialog)
        waitUntil([&] { return !f.app->playProblem().isEmpty(); }, "the other account refuses its film");
    else
        waitUntil([&] { return other("stats").value("held").toInt() == 1; }, "the other account is opening its film");
    f.rules({ { "items", "late401" }, { "stop", "late" } });
    if (dialog)
        f.app->stopAfterCurrentItem(); // Looking for a successor would dismiss the dialog.
    finishTitle(f, {});
    f.held(1);
    // The outbox passes over a play whose stop is still unanswered, and takes
    // it up at its next occasion, such as the network coming back. It reads the
    // database first, so it has been there once a later read is answered.
    QCoro::waitFor(f.database.loadValuesAsync({ QStringLiteral("unused") }));
    require(f.call("release").value("held").toInt() == 0, "nothing is asked before the stop is answered");
    waitUntil([&] { return PlaySequenceTestAccess::stopSettled(*f.app, f.id("f1")); }, "the stop is settled");
    emit f.hub->networkRestored();
    f.held(1);
    require(dialog ? !f.app->playProblem().isEmpty() : f.app->playbackStarting(), "the stop overlaps the other film");
    const auto said = f.messages.size();
    f.releaseAll();
    waitUntil([&] { return f.hub->signInExpired(f.account); }, "the first account refuses the stop check");
    require(f.messages.mid(said) == QStringList { "toast: Sign in to Den again" },
        "the other account cannot answer for the first");
    if (!dialog) {
        other("release");
        waitUntil([&] { return f.playing() == "f2" && f.player->playbackStarted(); }, "the other film plays");
    }
}

void localAdditionBeforeJoining(bool next)
{
    Stepping f;
    playFilmInTheBar(f, "f1");
    f.rules({ { "resolve", "late" } });
    f.app->playItemId(f.id(next ? "e2" : "f2"));
    f.held(1);
    f.app->addToQueueFromItem(titleOf(f, "f3"));
    if (next)
        f.app->playQueueNext();
    f.app->group()->joinGroup(f.id("room"));
    waitUntil([&] { return f.app->group()->enabled(); }, "the group joins");
    require(queued(f) == QStringList({ "f1", "f3" }), "joining settles the local addition");
    f.releaseAll();
    f.plays(next ? "e3" : "f2", "joining keeps the chosen title and the step from it");
    require(f.call("stats").value("additions").toList().isEmpty(), "the group never gets the local addition");
    if (next) {
        require(f.call("stats").value("current") == "e3", "the group plays the requested episode");
        require(queued(f) == QStringList({ "e1", "e2", "e3", "e4" }), "only the series reaches the group");
    }
}

void joinDuringLookupWithNext()
{
    Stepping f;
    playFilmInTheBar(f, "f1");
    f.rules({ { "details", "late" } });
    f.app->playItemId(f.id("e2"));
    f.held(1);
    f.app->playQueueNext();
    f.app->group()->joinGroup(f.id("room"));
    waitUntil([&] { return f.app->group()->enabled(); }, "the group joins");
    f.releaseAll();
    f.plays("e3", "Next waits for the chosen episode across the join");
    require(f.call("stats").value("current") == "e3", "the group plays the requested episode");
}

void groupUpdateDuringNext(bool atEnd)
{
    Stepping f;
    f.app->group()->joinGroup(f.id("room"));
    waitUntil([&] { return f.app->group()->enabled(); }, "the group joins");
    const QString episode = atEnd ? "e4" : "e3";
    f.app->playItemId(f.id(episode));
    f.plays(episode, "the group plays an episode");
    f.rules({ { atEnd ? "episodes" : "resolve", "late" } });
    f.app->playQueueNext();
    f.held(1);
    const auto said = f.messages.size();
    f.app->playQueueNext();
    emit f.hub->accountEvent(f.account, QStringLiteral("group"),
        { { "type", "participants" }, { "participants", QStringList { "a", "b" } } });
    f.releaseAll();
    f.plays("e4", "a group update leaves the last episode playing");
    waitUntil([&] { return f.messages.mid(said).contains("toast: There is no next episode."); },
        "a group update leaves the press with its answer");
}

void leaveBeforeSendingAlbum(bool previous)
{
    Stepping f;
    f.app->group()->joinGroup(f.id("room"));
    waitUntil([&] { return f.app->group()->enabled(); }, "the group joins");
    f.rules({ { "browse", "late" } });
    f.app->playFromModel(&f.tracks, 3);
    f.held(1);
    if (previous)
        f.app->playQueuePrevious();
    f.app->group()->leaveGroup();
    f.releaseAll();
    f.plays(previous ? "t3" : "t4", "the group never got the album, so the viewer's choice plays here");
    require(f.queue.count() == 4, "the album came with it");
}

void cancelledStepBeforePage(bool refused)
{
    Stepping f;
    f.remotePlay({ "t1", "t2" });
    f.plays("t1", "the first song plays");
    f.rules({ { "browse", "late" }, { "resolve", refused ? "late500" : "late" } });
    PlaySequenceTestAccess::loadMore(*f.app, f.id("album"));
    f.held(1);
    f.app->playQueueNext();
    f.held(2);
    f.app->playQueueNext();
    if (refused) {
        f.call("release", { { "last", true } });
        waitUntil([&] { return !f.app->playProblem().isEmpty(); }, "the second song was refused");
    } else {
        require(f.app->cancelPendingPlayback(), "Back cancels the second song");
    }
    f.releaseAll();
    waitUntil([&] { return f.queue.count() == 4; }, "the rest of the album arrives");
    require(!f.app->playbackStarting() && f.playing() == "t1" && !f.asked("t3"),
        "a page cannot revive the step past a cancelled or refused song");
}

void failedLookupWithSteps()
{
    Stepping f;
    f.remotePlay({ "f1", "f2" });
    f.plays("f1", "the old list plays");
    f.app->stopPlayback();
    f.rules({ { "details", "late500" } });
    f.app->playItemId(f.id("e1"));
    f.held(1);
    f.command({ { "command", "next" } });
    f.releaseAll();
    waitUntil([&] { return !f.app->playbackStarting(); }, "the lookup ends");
    require(!f.asked("f2") && f.playing().isEmpty() && !f.app->playProblem().isEmpty(),
        "the failed lookup answers instead of stepping into the old list");
}

void stepsInShuffleOrder()
{
    Stepping f;
    auto list = f.queue.prepare(f.tracks.movies(), 2, true, false);
    list.order = { 2, 1, 0, 3 };
    f.queue.playList(std::move(list), false);
    f.app->playQueueItem(2);
    f.plays("t3", "the shuffled list starts at row two");
    f.rules({ { "resolve", "late" } });
    f.app->playQueueNext();
    f.held(1);
    f.app->playQueueNext();
    f.releaseAll();
    waitUntil([&] { return !f.app->playbackStarting(); }, "the steps settle");
    require(f.playing() == "t1", "two steps land on row zero, not order position zero");
}

void stepsAtNaturalEnd(int before, int after, bool last = false)
{
    Stepping f;
    f.rules({ { "browse", "late" } });
    f.app->playFromModel(&f.tracks, last ? 3 : 0);
    f.plays(last ? "t4" : "t1", "the selected song plays");
    f.held(1);
    const auto said = f.messages.size();
    for (int i = 0; i < before; ++i)
        f.app->playQueueNext();
    f.player->seek(119.8);
    waitUntil([&] { return !f.player->sessionActive(); }, "the song ends before its album arrives");
    for (int i = 0; i < after; ++i)
        f.app->playQueueNext();
    f.releaseAll();
    if (last) {
        waitUntil([&] { return !PlaySequenceTestAccess::stepWaits(*f.app); }, "the last song has its answer");
        require(!f.app->property("playbackTransition").toBool(), "the end of the album leaves no wait");
        require(f.messages.mid(said) == QStringList { "toast: End of queue." }, "the wait has one answer");
        return;
    }
    waitUntil([&] { return f.player->playbackStarted(); }, "another song starts");
    require(f.playing() == "t3", "the end of a song keeps both steps");
}

void backToEndedSong(bool nextBeforeEnd)
{
    Stepping f;
    f.rules({ { "browse", "late" } });
    f.app->playFromModel(&f.tracks, 0);
    f.plays("t1", "the first song plays");
    f.held(1);
    if (nextBeforeEnd)
        f.app->playQueueNext();
    finishTitle(f, {});
    if (!nextBeforeEnd)
        f.app->playQueueNext();
    f.app->playQueuePrevious();
    f.releaseAll();
    f.plays("t2", "back at a song that ended, the album goes on by itself");
    require(!f.app->property("playbackTransition").toBool(), "the wait is over");
}

void backToRefusedSong(bool nextBeforeRefusal)
{
    Stepping f;
    f.rules({ { "browse", "late" }, { "resolve", "late500" } });
    f.app->playFromModel(&f.tracks, 0);
    f.held(2);
    if (nextBeforeRefusal)
        f.app->playQueueNext();
    f.call("release", { { "last", true } });
    waitUntil([&] { return f.app->playProblem().value("itemId") == f.id("t1"); }, "the first song is refused");
    if (!nextBeforeRefusal)
        f.app->playQueueNext();
    f.app->playQueuePrevious();
    f.releaseAll();
    waitUntil([&] { return f.queue.count() == 4; }, "the album arrives");
    require(!f.app->playbackStarting() && f.playing().isEmpty() && !f.asked("t2"), "the second song stays put");
    require(f.app->playProblem().value("itemId") == f.id("t1"), "the refusal stays on screen");
    f.app->retryPlay();
    f.plays("t1", "Try again still plays the first song");
}

void backToEndedEpisode()
{
    Stepping f;
    f.app->settings()->setValue("playback/autoAdvanceEpisodes", false);
    f.remotePlay({ "e1", "e2" });
    f.plays("e1", "the first episode plays");
    f.app->playQueueNext();
    f.plays("e2", "the last loaded episode plays");
    f.rules({ { "browse", "late" } });
    PlaySequenceTestAccess::loadMore(*f.app, f.id("album"));
    f.held(1);
    finishTitle(f, {});
    f.app->playQueueNext();
    f.app->playQueuePrevious();
    f.releaseAll();
    waitUntil([&] { return f.queue.count() == 4; }, "the rest of the list arrives");
    require(!f.app->playbackStarting() && f.playing().isEmpty() && !f.asked("t3"),
        "with automatic advance off the episode stays stopped");
}

void refusedBeforeAlbumPage(bool file)
{
    Stepping f;
    f.rules({ { "browse", "late" }, { "resolve", file ? "late" : "late500" }, { "file", file ? "gone" : "ok" } });
    f.app->playFromModel(&f.tracks, 3);
    f.held(2);
    f.app->playQueueNext();
    f.call("release", { { "last", true } });
    waitUntil([&] { return !f.app->playbackStarting(); }, "the last song is refused before the page arrives");
    const auto problem = f.app->playProblem();
    require(problem.value("itemId") == f.id("t4") && problem.value("retry").toBool(),
        "the dialog offers Try again for the refused song");
    const auto said = f.messages.size();
    f.releaseAll();
    waitUntil([&] { return f.queue.count() == 4; }, "the album arrives");
    require(f.messages.mid(said) == QStringList { "toast: End of queue." }, "the press has its own answer");
    f.app->retryPlay();
    f.plays("t4", "Try again plays the refused song");
}

void retriedAlbumPage()
{
    Stepping f;
    f.rules({ { "browse", "late401" } });
    f.app->playFromModel(&f.tracks, 0);
    f.plays("t1", "the first song plays");
    f.held(1);
    const auto said = f.messages.size();
    f.rules({});
    f.call("release");
    waitUntil([&] { return f.queue.count() == 4; }, "the album arrives on the second try");
    require(f.messages.size() == said, "a page that recovered needs no account warning");
}

void expiredAlbumPage()
{
    Stepping f;
    f.rules({ { "browse", "late401" } });
    f.app->playFromModel(&f.tracks, 0);
    f.plays("t1", "the first song plays");
    f.held(1);
    const auto said = f.messages.size();
    f.app->playQueueNext();
    f.rules({ { "browse", "401" } });
    f.call("release");
    waitUntil([&] { return !PlaySequenceTestAccess::stepWaits(*f.app); }, "the page failed twice");
    const auto notice = QStringLiteral("toast: Sign in to %1 again").arg(f.hub->searchSourceName(f.account));
    require(f.messages.mid(said) == QStringList { notice }, "the queue explains that the account needs signing in");
}

void nextAtTheEndOfASeries()
{
    Stepping f;
    f.app->playItemId(f.id("e3"));
    f.plays("e3", "the last episode but one plays");
    require(f.queue.canGoNext(), "one more follows");
    f.rules({ { "resolve", "late" } });
    f.app->playQueueNext();
    f.held(1);
    require(!f.queue.canGoNext() && f.queue.canGoPrevious(), "the buttons count from the last episode");
    const auto said = f.messages.size();
    f.app->playQueueNext();
    f.releaseAll();
    f.plays("e4", "a second Next leaves the last episode on its way");
    waitUntil([&] { return f.messages.size() == said + 1; }, "and is answered");
    require(f.messages.last() == "toast: There is no next episode.", "once the source knows");
    f.plays("e4", "which leaves the last episode alone");
    // The same while the episode before is over.
    f.app->playItemId(f.id("e3"));
    f.plays("e3", "back to the one before");
    f.rules({ { "resolve", "late" } });
    f.app->playQueueNext();
    f.held(1);
    f.player->seek(119.8);
    waitUntil([&] { return !f.player->sessionActive(); }, "the episode ends meanwhile");
    f.app->playQueueNext();
    f.releaseAll();
    f.plays("e4", "the last one starts all the same");
    // One that starts by itself is what Next counts from.
    f.app->playItemId(f.id("e1"));
    f.plays("e1", "the first episode plays");
    f.rules({ { "resolve", "late" } });
    f.player->seek(119.8);
    f.held(1);
    f.app->playQueueNext();
    f.releaseAll();
    f.plays("e3", "Next passes the episode that was starting");
    f.app->playQueueNext();
    f.plays("e4", "on to the last");
    // Previous goes back to the title before it, not before the one that plays.
    f.rules({ { "resolve", "late" } });
    f.app->playQueuePrevious();
    f.app->playQueuePrevious();
    f.releaseAll();
    f.plays("e2", "two steps back");
    // There and back again is no new start.
    const auto place = f.player->sampledPositionSeconds();
    const auto starts = f.call("balance").value("starts").toInt();
    f.rules({ { "resolve", "late" } });
    f.app->playQueueNext();
    f.held(1);
    f.app->playQueuePrevious();
    f.releaseAll();
    f.plays("e2", "Next and Previous leave the title where it is");
    require(f.call("balance").value("starts").toInt() == starts && f.player->sampledPositionSeconds() >= place,
        "and it was never interrupted");
    f.player->setPaused(true);
    waitUntil([&] { return f.player->paused(); }, "the episode pauses");
    f.rules({ { "resolve", "late" } });
    f.app->playQueueNext();
    f.held(1);
    f.app->playQueuePrevious();
    f.releaseAll();
    f.plays("e2", "the paused episode stays in place");
    require(f.player->paused() && f.call("balance").value("starts").toInt() == starts, "still paused, no new start");
}

void nextInANewList()
{
    Stepping f;
    playFilmInTheBar(f, "f1");
    // A song starts before its album is here.
    f.rules({ { "resolve", "late" } });
    f.app->playFromModel(&f.tracks, 1);
    f.held(1);
    require(f.queue.canGoNext(), "more of the album is to come");
    f.app->playQueueNext();
    f.releaseAll();
    f.plays("t3", "Next waits for the album");
    require(queued(f) == QStringList({ "t1", "t2", "t3", "t4" }), "which is the queue");
    // An album that does not come has one answer.
    playFilmInTheBar(f, "f1");
    f.rules({ { "browse", "late403" } });
    f.app->playFromModel(&f.tracks, 1);
    f.held(1);
    f.plays("t2", "a song plays without its album");
    const auto told = f.messages.size();
    f.app->playQueueNext();
    f.rules({ { "browse", "403" } });
    f.call("release");
    waitUntil([&] { return !PlaySequenceTestAccess::stepWaits(*f.app); }, "the album is given up");
    turn(20);
    require(f.messages.mid(told) == QStringList { "toast: Could not load the rest of the queue." }, "said once");
    f.rules({});
    f.app->playFromModel(&f.tracks, 1);
    waitUntil([&] { return f.queue.count() == 4; }, "asked for again it comes");
    // Its last song has nothing behind it.
    f.app->playQueueItem(3);
    f.plays("t4", "the last song plays");
    const auto said = f.messages.size();
    f.app->playQueueNext();
    require(f.messages.mid(said) == QStringList { "toast: End of queue." }, "a Next that leads nowhere says so");
    f.plays("t4", "and the song plays on");

    // The songs before the one that plays are to come as well.
    playFilmInTheBar(f, "f1");
    f.rules({ { "browse", "late" } });
    f.app->playFromModel(&f.tracks, 2);
    f.held(1);
    f.plays("t3", "a song plays before its place is known");
    require(f.queue.canGoPrevious(), "songs before it are to come");
    f.app->playQueuePrevious();
    f.releaseAll();
    f.plays("t2", "Previous waits for them");

    // Every press counts, also before the title has been looked up.
    playFilmInTheBar(f, "f1");
    f.rules({ { "items", "late" } });
    f.remotePlay({ "t1", "t2", "t3", "t4" });
    f.held(1);
    f.app->playQueueNext();
    f.app->playQueueNext();
    f.app->playQueueNext();
    f.app->playQueuePrevious();
    f.releaseAll();
    f.plays("t3", "three steps on and one back");
    require(!f.starts.contains("t1") && queued(f) == QStringList({ "t1", "t2", "t3", "t4" }),
        "without the songs between them");

    // The song they were pressed at is refused, and they lead on without it.
    playFilmInTheBar(f, "f1");
    f.rules({ { "resolve", "late500" } });
    f.app->playFromModel(&f.tracks, 1);
    f.held(1);
    f.app->playQueueNext();
    f.player->seek(119.8);
    waitUntil([&] { return !f.player->sessionActive(); }, "the film ends meanwhile");
    f.releaseAll();
    f.plays("t3", "Next outlasts the refused song");
    require(f.app->playProblem().isEmpty(), "which needs no dialog any more");

    // An episode another device names alone goes on in its series.
    playFilmInTheBar(f, "f1");
    f.rules({ { "resolve", "late" } });
    f.remotePlay({ "e1" });
    f.held(1);
    f.app->playQueueNext();
    f.releaseAll();
    f.plays("e2", "the next episode follows");

    // What was added meanwhile is what comes next.
    playFilmInTheBar(f, "f1");
    f.rules({ { "resolve", "late" } });
    f.remotePlay({ "e1" });
    f.held(1);
    f.remotePlay({ "f3" }, "last");
    waitUntil([&] { return PlaySequenceTestAccess::waiting(*f.app) == 1; }, "the addition waits");
    f.app->playQueueNext();
    f.releaseAll();
    f.plays("f3", "Next leads to the added title");
    require(queued(f) == QStringList({ "e1", "f3" }), "in the queue it was added to");
}

void refusedStepKeepsItsList(bool minimized)
{
    Stepping f;
    playFilmInTheBar(f, "f1");
    f.app->setProperty("playerMinimized", minimized);
    f.rules({ { "resolve", "late" } });
    f.remotePlay({ "t1", "t2", "t3" });
    f.held(1);
    f.rules({ { "resolve", "late500" } });
    f.app->playQueueNext();
    f.held(2);
    f.releaseAll();
    waitUntil([&] { return !f.app->playbackStarting() && !f.app->property("busy").toBool(); }, "the song is refused");
    require(f.playing() == "f1" && f.app->playingItemId() == f.id("f1"), "the film plays on");
    f.rules({});
    if (minimized) {
        require(!f.app->playbackRetryMessage().isEmpty(), "the message offers Try again");
        f.app->retryPlayback();
    } else {
        require(!f.app->playProblem().isEmpty(), "the dialog offers Try again");
        f.app->retryPlay();
    }
    f.plays("t2", "the refused song starts");
    require(queued(f) == QStringList({ "t1", "t2", "t3" }), "with the list it is in");
}

void backLeavesTheListThatPlays(bool leave)
{
    Stepping f;
    f.rules({ { "browse", "late" } });
    f.app->playFromModel(&f.tracks, 0);
    f.plays("t1", "a song plays before its album is here");
    f.held(1);
    f.rules({ { "resolve", "late" } });
    f.app->playItemId(f.id("f2"));
    f.held(2);
    require(leave ? (f.app->leavePage(), true) : f.app->callOffPlay(), "Back takes back the film");
    f.releaseAll();
    waitUntil([&] { return queued(f) == QStringList({ "t1", "t2", "t3", "t4" }); }, "the album still arrives");
    f.plays("t1", "and its song plays on");
    require(!f.starts.contains("f2"), "without the film");
}

void removalOutlastsTheNextStep()
{
    Stepping f;
    const auto films = QCoro::waitFor(f.hub->fetchItemsByIds({ f.id("f1"), f.id("f2"), f.id("f3"), f.id("f4") }));
    const auto start = [&](int row) {
        f.queue.playNow(films, row);
        f.app->playQueueItem(row);
        f.plays(SourceHub::rawId(films[size_t(row)].id), "a film plays");
        f.rules({ { "resolve", "late" } });
    };
    start(0);
    f.app->removeQueueItem(0);
    f.held(1);
    f.app->removeQueueItem(0);
    f.app->playQueueNext();
    f.held(2);
    require(f.asked("f2") == 1, "the same removal again asks for nothing more");
    f.releaseAll();
    f.plays("f3", "Next passes the replacement");
    require(queued(f) == QStringList({ "f2", "f3", "f4" }), "and the film taken out is gone");

    start(1);
    f.app->removeQueueItem(1);
    f.held(1);
    f.app->playQueuePrevious();
    f.releaseAll();
    f.plays("f1", "Previous passes the film that is on its way out");
    require(queued(f) == QStringList({ "f1", "f3", "f4" }), "which is gone as well");

    // The title already asked for stays the one that comes.
    start(0);
    f.app->playQueueItem(3);
    f.held(1);
    f.app->removeQueueItem(0);
    f.releaseAll();
    f.plays("f4", "the film asked for replaces the one taken out");
    require(queued(f) == QStringList({ "f2", "f3", "f4" }), "and only that one is gone");
}

void refusedListStillLoads()
{
    Stepping f;
    playFilmInTheBar(f, "f1");
    f.rules({ { "resolve", "late500" } });
    f.app->playFromModel(&f.tracks, 1);
    f.held(1);
    f.player->seek(119.8);
    waitUntil([&] { return !f.player->sessionActive(); }, "the film ends while the song is asked for");
    f.releaseAll();
    waitUntil([&] { return !f.app->playbackStarting() && !f.messages.isEmpty(); }, "the song is refused");
    waitUntil([&] { return queued(f) == QStringList({ "t1", "t2", "t3", "t4" }); }, "its album is the queue");
    f.app->dismissPlayProblem();
    f.app->playQueueNext();
    f.plays("t3", "and goes on from the refused song");
}

// Check the reports that actually reached the source, by play session. An
// opened file belongs to no source and generates no start or stop.
void checkReports(Fixture& f)
{
    const QString now = f.playing();
    const QStringList active = now.isEmpty() || now == u"file" ? QStringList {} : QStringList { now };
    const auto starts = f.starts.size() - f.starts.count("file");
    waitUntil(
        [&] {
            const auto reports = f.call("balance");
            require(!reports.value("mismatch").toBool(), "a stop belongs to exactly one started session");
            return reports.value("active").toStringList() == active && reports.value("starts").toInt() == starts
                && reports.value("stops").toInt() == starts - active.size();
        },
        "every finished title reports one stop");
    for (const auto& row : f.app->playQueue()->nowPlayingQueue())
        require(!SourceHub::belongsTo(row.itemId, f.other), "a removed title cannot return");
}

// Vary which answer wins, what was playing, and where a new pick is made.
void pendingOrder(Fixture& f, quint32 seed, std::vector<MovieItem> series)
{
    std::mt19937 random(seed);
    const bool before = random() % 2;
    const bool refused = random() % 2;
    auto& app = *f.app;
    auto& queue = *app.playQueue();
    const auto rules = [&](const QVariantMap& value) { f.call("setRules", { { "rules", value } }); };
    const auto held = [&](int count) {
        waitUntil([&] { return f.call("stats").value("held").toInt() == count; }, "the source holds the answer");
    };
    const auto plays = [&](const QString& id) {
        waitUntil([&] { return f.playing() == id && f.player->playbackStarted() && !app.playbackStarting(); },
            "the expected row plays");
        checkReports(f);
    };
    const int kind = int(seed % 6);
    if (kind == 0) {
        queue.playNow({ f.tracks.movieAt(0), f.tracks.movieAt(1) }, 0);
        app.playQueueItem(0);
        plays("t1");
        rules({ { "browse", "late" }, { "resolve", "late" } });
        PlaySequenceTestAccess::loadMore(app, f.id("album"));
        held(1);
        app.playQueueNext();
        held(2);
        app.playQueueNext();
        rules({});
        f.call("release", { { "last", before } });
        if (before)
            plays("t2");
        f.call("release");
        plays("t3");
        require(queued(f) == QStringList({ "t1", "t2", "t3", "t4" }), "two steps keep the entire album");
    } else if (kind == 1) {
        rules({ { "resolve", "late" } });
        queue.playNow(series, int(random() % 3));
        app.playQueueItem(queue.currentIndex());
        held(1);
        const auto copy = SourceHub::rawId(queue.currentItem().id);
        PlaySequenceTestAccess::playCopy(app, f.id("original"));
        f.call("release");
        plays(copy);
        const auto rows = queueRows(f);
        rules({ { "resolve", before ? "500" : "403" } });
        app.playQueueNext();
        waitUntil([&] { return !app.playbackStarting(); }, "the next title is refused");
        app.dismissPlayProblem();
        require(queueRows(f) == rows && PlaySequenceTestAccess::eligible(app), "the copy keeps its queue and Up Next");
        plays(copy);
    } else if (kind == 2) {
        const int picked = 2 + int(random() % 2);
        series[size_t(picked)].played = true;
        queue.playNow(series, 0);
        app.playQueueItem(0);
        plays("e1");
        app.addToQueueFromItem(series[size_t(picked)]);
        plays("e1");
        const auto next = SourceHub::rawId(series[size_t(picked)].id);
        f.player->seek(119.8);
        plays(next);
        f.player->seek(119.8);
        plays("e2");
    } else {
        if (kind == 3) {
            f.app->playLocalFiles({ QUrl::fromLocalFile(f.directory.filePath("media.wav")) });
            plays("file");
        } else {
            queue.playNow(series, int(random() % 3));
            app.playQueueItem(queue.currentIndex());
            plays(SourceHub::rawId(queue.currentItem().id));
        }
        const auto rows = queueRows(f);
        const auto playing = f.playing();
        const auto at = queue.nowPlayingIndex();
        const auto next = SourceHub::rawId(queue.itemAt(queue.nextIndex()).id);
        rules({ { "resolve", refused ? "late500" : "late" } });
        if (kind == 4)
            app.removeQueueItem(queue.currentIndex());
        else
            f.command({ { "command", "play" }, { "itemIds", QVariantList { "f1" } } });
        held(1);
        if (kind == 5) {
            if (before)
                app.stepLocalPlaybackQueue(1);
            auto other = titleOf(f, "f3");
            other.id = f.hub->scoped(f.other, "f3");
            app.addToQueueFromItem(other);
            emit f.hub->accountChanged({ f.other, AccountPhase::Running, AccountPhase::Gone, AccountData::Forget });
        }
        require(queueRows(f) == rows && f.playing() == playing, "no edit until handoff");
        if (kind == 3)
            app.addToQueueFromItem(titleOf(f, before ? "f2" : "f4"));
        f.call("release");
        plays(refused ? playing : kind == 4 ? next : QStringLiteral("f1"));
        app.dismissPlayProblem();
        if (refused)
            require(queueRows(f) == rows && queue.nowPlayingIndex() == at, "a refusal keeps the old queue and cursor");
        else if (kind == 4) {
            auto kept = rows;
            kept.removeAt(at);
            require(queueRows(f) == kept, "only the playing row was removed");
        } else
            require(queued(f) == (kind == 3 ? QStringList { "f1", before ? "f2" : "f4" } : QStringList { "f1" }),
                "the replacement takes all surviving additions");
    }
    rules({});
    app.stopPlayback();
    checkReports(f);
}

// Next, Previous, Back, a removal, an addition and the end of the film, in any
// order while the source holds its answers. What plays at last is where the
// presses lead, in the list they were made in, or a refusal leaves all as it was.
void steppedOrder(Fixture& f, quint32 seed)
{
    std::mt19937 random(seed);
    const auto below = [&](int count) { return int(random() % quint32(count)); };
    auto& app = *f.app;
    auto& queue = *app.playQueue();
    const auto rules = [&](const QVariantMap& value) { f.call("setRules", { { "rules", value } }); };
    queue.setShuffled(false);
    queue.setRepeatMode("RepeatNone");
    rules({});
    struct Place {
        QStringList rows;
        int at = 0;
    };
    Place playing { { "f1", "f2", "f3" }, below(3) };
    queue.playNow(QCoro::waitFor(f.hub->fetchItemsByIds({ f.id("f1"), f.id("f2"), f.id("f3") })), playing.at);
    app.playQueueItem(playing.at);
    const auto shows = [&](const QString& id) {
        return f.playing() == id && f.player->playbackStarted() && !app.playbackStarting();
    };
    waitUntil([&] { return shows(playing.rows.at(playing.at)); }, "a film plays");
    checkReports(f);

    const bool refused = below(3) == 0;
    rules({ { "resolve", refused ? "late500" : "late" } });
    Place asked = playing;
    bool pending = false, removed = false, list = false, ended = false;
    bool added = false, waits = false; // Next leads past an addition, so it waits for the start
    QStringList picks { "f4", "t4" };
    QStringList steps { "at " + playing.rows.at(playing.at) + (refused ? " refused" : "") };
    int edges = 0;
    const auto said = f.messages.size();
    const auto broken = [&](const char *why) {
        return QStringLiteral("%1 (%2; %3 plays in %4, %5 is right in %6)")
            .arg(QLatin1String(why), steps.join(u';'), f.playing(), queued(f).join(u' '), asked.rows.value(asked.at),
                asked.rows.join(u' '))
            .toStdString();
    };
    if (below(2)) {
        steps.append("list");
        f.command({ { "command", "play" }, { "itemIds", QStringList { "t1", "t2", "t3" } }, { "mode", "now" } });
        waitUntil([&] { return f.call("stats").value("held").toInt() == 1; }, "a new list waits");
        asked = { { "t1", "t2", "t3" }, 0 };
        pending = list = true;
    }
    for (int left = 2 + below(7); left > 0; --left) {
        // A source answers eight calls at once. The oldest is for a title passed.
        if (f.call("stats").value("held").toInt() >= 5)
            f.call("release");
        const int kind = below(12);
        const bool leaves = removed && !list; // the row that plays is on its way out
        if (kind < 7) {
            const int direction = kind < 4 ? 1 : -1;
            int to = asked.at + direction;
            to += leaves && to == playing.at ? direction : 0;
            const bool edge = to < 0 || to >= asked.rows.size();
            // The word comes once the additions are in, which takes until then.
            if (edge && added)
                continue;
            steps.append(direction > 0 ? "next" : "previous");
            direction > 0 ? app.playQueueNext() : app.playQueuePrevious();
            edges += edge;
            pending = pending || !edge;
            asked.at = edge ? asked.at : to;
            waits = waits || (added && direction > 0);
            // Back at the film that plays, there is nothing left to wait for.
            if (!list && !ended && !waits && asked.at == playing.at)
                pending = added = false;
        } else if (kind == 7 && !ended && !(waits && asked.at == playing.at)) {
            steps.append("remove");
            app.removeQueueItem(queue.nowPlayingIndex());
            if (!list && asked.at == playing.at)
                asked.at += asked.at + 1 < asked.rows.size() ? 1 : -1;
            pending = removed = true;
        } else if (kind == 8 && !picks.isEmpty()) {
            const QString pick = picks.takeFirst();
            steps.append("add " + pick);
            app.addToQueueFromItem(titleOf(f, pick));
            added = added || pending;
            playing.rows.append(pick);
            asked.rows.append(pick);
        } else if (kind == 9 && pending && !ended) {
            steps.append("back");
            require(app.cancelPendingPlayback(), broken("Back finds nothing to take back").c_str());
            asked = playing;
            pending = removed = list = added = waits = false;
        } else if (kind == 10 && pending && !ended) {
            steps.append("end");
            f.player->seek(119.8);
            waitUntil([&] { return !f.player->sessionActive(); }, broken("the film does not end").c_str());
            // What was asked for is the queue from here on.
            if (leaves) {
                asked.rows.removeAt(playing.at);
                asked.at -= asked.at > playing.at;
            }
            removed = list = false;
            ended = true;
        }
    }
    if (removed && !list && !refused) {
        asked.rows.removeAt(playing.at);
        asked.at -= asked.at > playing.at;
    }
    if (refused && !ended)
        asked = playing;
    if (qEnvironmentVariableIsSet("SPOOL_QUEUE_SEEDS"))
        std::cout << "play-sequences: " << qPrintable(steps.join(u';')) << std::endl;
    const QString last = refused && ended ? QString() : asked.rows.at(asked.at);
    const bool newest = below(2);
    if (!refused)
        rules({});
    // A title asked for just now may reach the source after the others.
    waitUntil(
        [&] {
            f.call("release", { { "last", newest } });
            return last.isEmpty() ? !app.playbackStarting() && !app.property("busy").toBool() : shows(last);
        },
        broken("another title plays").c_str());
    rules({});
    while (f.call("release").value("held").toInt() > 0) {
    }
    turn(20);
    app.dismissPlayProblem();
    require(last.isEmpty() ? !f.player->sessionActive() : shows(last), broken("the title does not stay").c_str());
    require(queued(f) == asked.rows, broken("the queue is another").c_str());
    require(last.isEmpty() || queue.nowPlayingIndex() == asked.at, broken("another row plays").c_str());
    const auto words = f.messages.mid(said).filter(QRegularExpression(QStringLiteral("^toast: (End|Start) of queue")));
    require(words.size() == edges, broken("a press that leads nowhere has one word").c_str());
    app.stopPlayback();
    checkReports(f);
}

// Adds, marks, ends and refused Plays in any order: the running title, then
// what was picked in its order, then the series.
QString queueInAnyOrder(Fixture& f, quint32 seed)
{
    std::mt19937 random(seed);
    const auto below = [&](int count) { return int(random() % quint32(count)); };
    AppController& app = *f.app;
    PlayQueueController& queue = *app.playQueue();
    QStringList ids;
    for (int i = 1; i <= 4; ++i)
        ids << f.id(QStringLiteral("e%1").arg(i)) << f.id(QStringLiteral("f%1").arg(i));
    f.call("setRules", { { "rules", QVariantMap {} } });
    f.call("watched", { { "ids", QStringList {} } });
    const auto titles = QCoro::waitFor(f.hub->fetchItemsByIds(ids));
    std::vector<MovieItem> series;
    std::ranges::copy_if(
        titles, std::back_inserter(series), [](const MovieItem& item) { return item.itemType == u"Episode"; });
    queue.setShuffled(false);
    queue.setRepeatMode("RepeatNone");
    pendingOrder(f, seed, series);
    steppedOrder(f, seed);
    // An episode left by hand is not skipped until a title has ended. The one
    // that the order before this left is not to count, so a film is left here.
    queue.setShuffled(false);
    queue.setRepeatMode("RepeatNone");
    queue.playNow(titles.back());
    queue.advanceAfterCompletion();
    queue.playNow(series, 0);
    app.playQueueItem(0);
    waitUntil([&] { return f.playing() == "e1" && f.player->playbackStarted(); }, "the series plays");
    app.setProperty("playerMinimized", true);

    QStringList steps;
    QStringList picks;
    QStringList autos;
    QStringList marks;
    QSet<QString> watched;
    const auto idOf = [&](const QString& row) { return queued(f).value(queueRows(f).indexOf(row)); };
    const auto upcoming = [&] { return queueRows(f).mid(queue.nowPlayingIndex() + 1); };
    const auto broken = [&](const char *why) {
        return QStringLiteral("%1 (%2; %3 plays; comes %4)")
            .arg(QLatin1String(why), steps.join(u';'), f.playing(),
                queued(f).mid(queue.nowPlayingIndex() + 1).join(u' '));
    };
    autos = upcoming();
    for (int step = 0; step < 14; ++step) {
        const int kind = below(12);
        const QString current = queue.reportingEntryId(queue.nowPlayingIndex());
        if (kind < 5) {
            const bool next = below(2);
            const bool whole = kind == 0;
            const MovieItem title = titles[size_t(below(int(titles.size())))];
            steps.append((next ? QStringLiteral("next ") : QStringLiteral("add "))
                + (whole ? QStringLiteral("show") : SourceHub::rawId(title.id)));
            QStringList block;
            QStringList wanted;
            for (const MovieItem& item : whole ? series : std::vector { title }) {
                const QString id = SourceHub::rawId(item.id);
                const bool episode = item.itemType == u"Episode";
                if (episode && id == f.playing())
                    continue;
                QString row;
                for (const QString& candidate : picks + autos) {
                    if (episode && idOf(candidate) == id)
                        row = candidate;
                }
                picks.removeAll(row);
                autos.removeAll(row);
                block.append(row);
                wanted.append(id);
            }
            const auto said = f.messages.size();
            if (whole)
                app.queueEpisodicContainer(f.id("show"), {}, next);
            else if (next)
                app.playNextFromItem(title);
            else
                app.addToQueueFromItem(title);
            // A whole series is announced first and confirmed once it is here.
            waitUntil([&] { return f.messages.size() > said + whole; }, "the press is confirmed");
            const QStringList now = upcoming();
            const int at = next ? 0 : int(picks.size());
            for (int i = 0; i < block.size(); ++i) {
                const QString row = now.value(at + i);
                if (idOf(row) != wanted.at(i) || (!block.at(i).isEmpty() && block.at(i) != row))
                    return broken("a picked title is not in its place");
                block[i] = row;
            }
            picks = picks.mid(0, at) + block + picks.mid(at);
        } else if (kind == 5) {
            steps.append("shuffle");
            queue.setShuffled(!queue.shuffled());
            const QStringList now = upcoming();
            // Picks alone are what is shuffled.
            if (autos.isEmpty())
                break;
            autos = now.mid(picks.size());
        } else if (kind == 6) {
            steps.append("repeat");
            queue.setRepeatMode(queue.repeatMode() == u"RepeatOne" ? "RepeatNone" : "RepeatOne");
        } else if (kind == 7) {
            const MovieItem marked = series[size_t(below(4))];
            // Only what was not watched before is skipped.
            bool before = false;
            for (int row = 0; row < queue.count(); ++row)
                before |= queue.itemAt(row).id == marked.id && queue.itemAt(row).played;
            steps.append("mark " + SourceHub::rawId(marked.id) + (before ? "(again)" : ""));
            UserState state;
            state.played = true;
            if (!before)
                watched.insert(SourceHub::rawId(marked.id));
            marks.append(SourceHub::rawId(marked.id));
            f.call("watched", { { "ids", marks } });
            queue.applyUserState(marked.id, state);
        } else if (kind < 10) {
            // Refused, not found, no answer, for a title or for Next.
            const MovieItem title = titles[size_t(below(int(titles.size())))];
            const bool step = below(3) == 0 && queue.canGoNext();
            if (!step && SourceHub::rawId(title.id) == f.playing())
                continue;
            const QString code = QStringList { "403", "500", "none" }.at(below(3));
            steps.append((step ? QStringLiteral("Next") : "play " + SourceHub::rawId(title.id)) + '=' + code);
            const QString playing = f.playing();
            const auto rows = queueRows(f);
            // At a paused seek mpv can report the target first and then
            // correct for the audio buffer. Compare the displayed second.
            const auto place = [&] { return qRound(f.player->sampledPositionSeconds().value_or(-1)); };
            f.player->setPaused(true);
            waitUntil([&] { return f.player->paused(); }, "the title pauses");
            f.player->seek(40);
            waitUntil([&] { return place() == 40; }, "the title has a place to keep");
            const auto starts = f.starts.size();
            const bool eligible = PlaySequenceTestAccess::eligible(app);
            const auto said = f.messages.size();
            f.call("setRules", { { "rules", QVariantMap { { "resolve", code } } } });
            if (step)
                app.playQueueNext();
            else
                app.playItemId(title.id);
            waitUntil([&] { return f.messages.size() > said && !app.playbackStarting(); }, "the Play is refused");
            f.call("setRules", { { "rules", QVariantMap {} } });
            app.dismissPlayProblem();
            if (f.playing() != playing || SourceHub::rawId(app.playingItemId()) != playing
                || queue.reportingEntryId(queue.nowPlayingIndex()) != current || rows != queueRows(f))
                return broken("a refused Play moved the running title");
            if (!f.player->paused() || place() != 40 || f.starts.size() != starts)
                return broken("a refused Play lost the paused position");
            if (eligible != PlaySequenceTestAccess::eligible(app))
                return broken("a refused Play changed Up Next");
            f.player->setPaused(false);
            waitUntil([&] { return !f.player->paused(); }, "the title resumes");
        } else {
            steps.append("end");
            const bool again = queue.repeatMode() == u"RepeatOne";
            if (!again && picks.isEmpty() && !queue.shuffled()) {
                while (!autos.isEmpty() && watched.contains(idOf(autos.front())))
                    autos.removeFirst();
            }
            QStringList& from = picks.isEmpty() ? autos : picks;
            if (!again && from.isEmpty()) {
                if (queue.advanceIndex() >= 0)
                    return broken("an already watched episode would play again");
                break;
            }
            // Turning shuffle off can put a completed episode ahead again.
            // Finishing it changed its watched state just like marking it.
            if (queue.currentItem().itemType == u"Episode" && !queue.currentItem().played)
                watched.insert(f.playing());
            const QString expected = again ? current : from.takeFirst();
            const QString id = idOf(expected);
            const auto starts = f.starts.size();
            f.player->seek(119.8);
            waitUntil([&] { return f.starts.size() > starts && f.player->playbackStarted(); }, "a title follows");
            if (f.starts.size() != starts + 1 || f.playing() != id
                || queue.reportingEntryId(queue.nowPlayingIndex()) != expected)
                return broken("another title came next");
        }
        if (upcoming() != picks + autos)
            return broken("the queue does not follow the rule");
        checkReports(f);
    }
    app.stopPlayback();
    checkReports(f);
    return {};
}

bool queueHoldsInAnyOrder(const QString& seeds)
{
    Fixture f;
    addSecondSource(f);
    f.app->settings()->setValue("playback/autoAdvanceEpisodes", true);
    const QStringList range = seeds.split(u'-');
    for (quint32 seed = range.first().toUInt(); seed <= range.last().toUInt(); ++seed) {
        if (qEnvironmentVariableIsSet("SPOOL_QUEUE_SEEDS"))
            std::cout << "play-sequences: trying queue seed " << seed << std::endl;
        if (const QString broken = queueInAnyOrder(f, seed); !broken.isEmpty()) {
            std::cout << "play-sequences: queue seed " << seed << ": " << qPrintable(broken) << std::endl;
            return false;
        }
    }
    std::cout << "play-sequences: the queue holds" << std::endl;
    return true;
}

QString play(const QStringList& steps)
{
    Sequence sequence;
    try {
        for (const QString& step : steps)
            sequence.run(step);
    } catch (const Broken& broken) {
        return QString::fromStdString(broken.what()) + QStringLiteral("\n    SPOOL_PLAY_STEPS=\"")
            + sequence.done.join(QLatin1Char(';')) + QLatin1Char('"');
    }
    return {};
}

} // namespace

SPOOL_TEST_MAIN("play-sequences")
{
#if !defined(Q_OS_ANDROID) && !defined(SPOOL_APPLE_MOBILE)
    qputenv("QT_QPA_PLATFORM", QByteArrayLiteral("offscreen"));
#endif
    QGuiApplication application(argc, argv);
    std::setlocale(LC_NUMERIC, "C");
    if (const QString steps = qEnvironmentVariable("SPOOL_PLAY_STEPS"); !steps.isEmpty()) {
        const QString broken = play(steps.split(QLatin1Char(';'), Qt::SkipEmptyParts));
        std::cout << "play-sequences: " << (broken.isEmpty() ? "holds" : qPrintable(broken)) << "\n";
        return broken.isEmpty() ? 0 : 1;
    }
    if (const QString seeds = qEnvironmentVariable("SPOOL_QUEUE_SEEDS"); !seeds.isEmpty())
        return queueHoldsInAnyOrder(seeds) ? 0 : 1;
    if (!qEnvironmentVariableIsSet("SPOOL_PLAY_SEEDS")) {
        localAdditionBeforeJoining(true);
        localAdditionBeforeJoining(false);
        joinDuringLookupWithNext();
        groupUpdateDuringNext(false);
        groupUpdateDuringNext(true);
        leaveBeforeSendingAlbum(false);
        leaveBeforeSendingAlbum(true);
        cancelledStepBeforePage(false);
        cancelledStepBeforePage(true);
        failedLookupWithSteps();
        stepsInShuffleOrder();
        stepsAtNaturalEnd(2, 0);
        stepsAtNaturalEnd(0, 2);
        stepsAtNaturalEnd(2, 0, true);
        stepsAtNaturalEnd(0, 0, true);
        backToEndedSong(false);
        backToEndedSong(true);
        backToRefusedSong(false);
        backToRefusedSong(true);
        backToEndedEpisode();
        refusedBeforeAlbumPage(false);
        refusedBeforeAlbumPage(true);
        retriedAlbumPage();
        expiredAlbumPage();
        expiredStopFromAnotherAccount(false);
        expiredStopFromAnotherAccount(true);
        queuedWhileLeavingFiles();
        refusedTitleLeavesFilesPlaying();
        for (const QVariantMap& rules : { QVariantMap { { "resolve", "500" } }, QVariantMap { { "resolve", "403" } },
                 QVariantMap { { "resolve", "none" } }, QVariantMap { { "details", "500" }, { "items", "500" } } })
            failedPlayChangesNothing(rules);
        queuedWhileUndecided(true);
        queuedWhileUndecided(false);
        queueingSaysWhatHappens();
        nextAtTheEndOfASeries();
        nextInANewList();
        refusedStepKeepsItsList(false);
        refusedStepKeepsItsList(true);
        backLeavesTheListThatPlays(false);
        backLeavesTheListThatPlays(true);
        removalOutlastsTheNextStep();
        refusedListStillLoads();
        if (!queueHoldsInAnyOrder(QStringLiteral("1-12")))
            return 1;
        // The same lookup can finish on either side of opening a file.
        for (const bool before : { true, false }) {
            Sequence sequence;
            sequence.run(QStringLiteral("tv"));
            sequence.run(before ? QStringLiteral("film 4 details=late") : QStringLiteral("film 4 details=late500"));
            waitUntil([&] { return sequence.f.call("stats").value(QStringLiteral("held")).toInt() == 1; },
                "the film is waiting for details");
            sequence.run(before ? QStringLiteral("file media before=tv") : QStringLiteral("file media"));
            sequence.run(QStringLiteral("settle"));
        }
        // A group switch for the first zap arrives while the next one gathers.
        {
            Sequence sequence;
            for (const char *step : { "join", "channel 1", "settle", "zap items=late" })
                sequence.run(QLatin1String(step));
            waitUntil([&] { return sequence.f.call("stats").value(QStringLiteral("held")).toInt() > 0; },
                "the group is looking up channel two");
            sequence.run(QStringLiteral("zap"));
            require(sequence.f.app->liveTv()->stepping(), "the second channel press is still gathering");
            sequence.run(QStringLiteral("release"));
            sequence.run(QStringLiteral("settle"));
            require(sequence.f.playing() == QStringLiteral("c3"), "the second channel press survives the group switch");
        }
        for (const char *steps : kKnown) {
            const QString broken = play(QString::fromLatin1(steps).split(QLatin1Char(';')));
            if (broken.isEmpty())
                continue;
            std::cout << "play-sequences: " << qPrintable(broken) << std::endl;
            return 1;
        }
    }
    const QStringList range = qEnvironmentVariable("SPOOL_PLAY_SEEDS", QStringLiteral("1-2")).split(QLatin1Char('-'));
    const bool tally = qEnvironmentVariableIsSet("SPOOL_PLAY_TALLY");
    int broken = 0;
    for (quint32 seed = range.first().toUInt(); seed <= range.last().toUInt(); ++seed) {
        const QString failure = play(stepsOf(seed));
        if (failure.isEmpty())
            continue;
        ++broken;
        std::cout << "play-sequences: seed " << seed << ": " << qPrintable(failure) << std::endl;
        if (!tally)
            return 1;
    }
    std::cout << "play-sequences: " << broken << " broken\n";
    return broken > 0 ? 1 : 0;
}

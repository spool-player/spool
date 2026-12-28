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
using SpoolTests::waitUntil;

struct Broken : std::runtime_error {
    using std::runtime_error::runtime_error;
};

void turn(int milliseconds)
{
    QElapsedTimer elapsed;
    elapsed.start();
    do
        QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
    while (elapsed.elapsed() < milliseconds);
}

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
    let queue = [], index = -1, television = [], resolved = [];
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
    const remoteState = {state: 'stopped', commands: ['play', 'stop']};
    return {
        describe() { return {capabilities: {reporting: true, remoteTargets: true, liveTv: true, groupPlayback: true}}; },
        libraries() { return {items: []}; },
        channels() { return {items: of('c'), exhausted: true, total: 4}; },
        items(args) { return gated('items', () => ({items: args.ids.map(id => items[id]).filter(Boolean), exhausted: true})); },
        details(args) { return gated('details', () => ({item: items[args.itemId]})); },
        episodes() { return gated('episodes', () => ({items: of('e'), exhausted: true})); },
        browse() { return gated('browse', () => ({items: of('t'), total: 4, exhausted: true})); },
        resolve(args) {
            resolved.push(args.itemId);
            return gated('resolve', () => ({
                url: rules.file === 'gone' ? 'gone.wav' : rules.file === 'slow' ? 'slow.wav' : 'media.wav',
                playMethod: 'DirectPlay', live: args.itemId[0] === 'c', playSessionId: 'session' + (++sessions),
                streams: [{index: 0, type: 'Audio', codec: 'pcm_s16le', default: true}]}));
        },
        report() { return {}; },
        groupJoin() { return {}; },
        groupLeave() { return {}; },
        clock() { return {received: Date.now(), sent: Date.now()}; },
        groupSend(args) {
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
        release(args) {
            const from = args.last ? held.length - 1 : 0;
            held.splice(from, 1).forEach(resume => resume());
            return {held: held.length};
        },
        stats() {
            return {held: held.length, failures: failures, current: index < 0 ? '' : queue[index].itemId,
                television: television, resolved: resolved};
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
            press({ SourceHub::rawId(queue.itemAt(queue.nextIndex()).id) });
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
    queue->flushPersistence();
    require(!QCoro::waitFor(f.database.loadSettingAsync("playback/localQueue")).contains("local-playlist:"),
        "loose files stay out of the saved queue");
    f.call("setRules", { { "rules", QVariantMap {} } });
    f.app->retryPlay();
    waitUntil([&] { return !f.player->localPlaylist() && f.player->playbackStarted() && f.app->playingItemId() == a; },
        "Try again plays the refused film");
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
    if (!qEnvironmentVariableIsSet("SPOOL_PLAY_SEEDS")) {
        refusedTitleLeavesFilesPlaying();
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

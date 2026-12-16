#include "../providers/ProviderFixture.h"
#include "TestMain.h"
#include "TestWait.h"
#include "app/AppController.h"
#include "cache/DatabaseManager.h"
#include "platform/NativeAppWindow.h"
#include "player/PlayerController.h"
#include "provider/ProviderRegistry.h"
#include "provider/SourceHub.h"

#include <QDataStream>
#include <QElapsedTimer>
#include <QFile>
#include <QGuiApplication>
#include <QTemporaryDir>
#include <QUrl>

#include <clocale>
#include <cmath>
#include <iostream>

using namespace Spool;

namespace Spool {
// Heavy buffering cannot be staged with a local file; the offer it leads to
// is asked for directly.
struct PlaybackSourceSwitchTestAccess {
    static void heavyBuffering(AppController& app)
    {
        app.offerBetterSource(app.m_activePlaybackItem.id);
    }
};
} // namespace Spool

namespace {
using Access = PlaybackSourceSwitchTestAccess;
using SpoolTests::require;
using SpoolTests::waitUntil;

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

void turn(int milliseconds)
{
    QElapsedTimer elapsed;
    elapsed.start();
    while (elapsed.elapsed() < milliseconds)
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
}

// Two servers with the same film. Each plays a silent file of its own and
// records what it was asked to resolve.
class Fixture {
public:
    QTemporaryDir directory;
    DatabaseManager database;
    std::unique_ptr<ProviderRegistry> registry;
    std::unique_ptr<SourceHub> hub;
    std::unique_ptr<NativeAppWindow> window;
    std::unique_ptr<PlayerController> player;
    std::unique_ptr<AppController> app;
    QString first;
    QString second;

    Fixture()
    {
        require(directory.isValid(), "source switch fixture directory");
        qputenv("SPOOL_CREDENTIAL_STORE_DIR", directory.filePath(QStringLiteral("credentials")).toUtf8());
        require(database.initialize(directory.filePath(QStringLiteral("cache.sqlite"))), "fixture database");
        auto package = ProviderFixture::package(QStringLiteral("fixture.source-switch"));
        package.files[QStringLiteral("logic/provider.mjs")] = QByteArrayLiteral(R"JS(
export function createSource(configuration, host) {
    const log = [];
    const film = {id: configuration.copy, title: 'The Same Film', type: 'Movie', year: 2020,
        runtimeTicks: '300000000',
        variants: [{id: 'file', streams: [{index: 0, type: 'Video', codec: configuration.codec, height: 1080}]}]};
    return {
        describe() { return {capabilities: {search: true, reporting: true}}; },
        libraries() { return {items: [{id: 'films', title: 'Films', collectionType: 'movies'}]}; },
        search() { return {items: [film], exhausted: true}; },
        details() { return {item: film}; },
        resolve(args) {
            log.push({itemId: args.itemId, positionTicks: String(args.positionTicks)});
            return {url: configuration.media, playMethod: 'DirectPlay',
                streams: [{index: 0, type: 'Audio', codec: 'pcm_s16le', default: true}]};
        },
        report() { return {}; },
        stats() { return {log: log}; }
    };
}
)JS");
        const QString installs = directory.filePath(QStringLiteral("providers"));
        require(ProviderPackage::install(package, installs).has_value(), "fixture provider installs");
        registry = std::make_unique<ProviderRegistry>(&database);
        registry->setInstallDirectory(installs);
        registry->loadModules();
        hub = std::make_unique<SourceHub>(registry.get());
        QCoro::waitFor(registry->restore());
        const auto add = [&](const char *key, const char *copy, const char *codec) {
            const QString media = directory.filePath(QLatin1String(key) + QStringLiteral(".wav"));
            require(writeSilentWav(media, 30), "silent media writes");
            const QString id = registry->finishSetup({},
                { { QStringLiteral("module"), package.manifest.id }, { QStringLiteral("account"), QLatin1String(key) },
                    { QStringLiteral("group"), QLatin1String(key) }, { QStringLiteral("label"), QLatin1String(key) },
                    { QStringLiteral("configuration"),
                        QVariantMap { { QStringLiteral("copy"), QLatin1String(copy) },
                            { QStringLiteral("codec"), QLatin1String(codec) },
                            { QStringLiteral("media"), media } } } });
            registry->useAccount(id);
            return id;
        };
        first = add("first", "a", "h264");
        second = add("second", "b", "hevc");
        waitUntil([&] { return hub->sources().size() == 2; }, "both servers start");
        window = std::make_unique<NativeAppWindow>(QStringLiteral("source-switch-test"));
        player = std::make_unique<PlayerController>(window.get(), hub->playback(), nullptr, QString());
        QFile config(directory.filePath(QStringLiteral("mpv.conf")));
        require(config.open(QIODevice::WriteOnly) && config.write("ao=null\nloop-file=inf\n") > 0,
            "silent mpv config writes");
        config.close();
        player->setMpvConfigPolicy({ MpvConfigPolicy::Mode::Custom, directory.path() });
        app = std::make_unique<AppController>(&database, hub.get(), nullptr, player.get());
    }

    QVariantList resolves(const QString& account)
    {
        return QCoro::waitFor(hub->call(account, QStringLiteral("stats"))).value(QStringLiteral("log")).toList();
    }
};

} // namespace

SPOOL_TEST_MAIN("playback-source-switch")
{
#if !defined(Q_OS_ANDROID) && !defined(SPOOL_APPLE_MOBILE)
    qputenv("QT_QPA_PLATFORM", QByteArrayLiteral("offscreen"));
#endif
    QGuiApplication application(argc, argv);
    std::setlocale(LC_NUMERIC, "C");
    Fixture f;
    const QString a = f.hub->scoped(f.first, QStringLiteral("a"));
    const QString b = f.hub->scoped(f.second, QStringLiteral("b"));
    const auto found = QCoro::waitFor(f.hub->searchItems(QStringLiteral("same film"), 10));
    require(found.size() == 1 && f.hub->alternatesOf(found.front().id).size() == 2,
        "search shows the film once and keeps both copies");

    f.app->playItemId(a);
    waitUntil([&] { return f.player->fileLoaded() || !f.player->errorText().isEmpty(); }, "the first copy loads");
    require(f.player->fileLoaded() && f.app->playingItemId() == a, qPrintable(f.player->errorText()));
    require(f.app->playbackAlternates() == f.hub->alternatesOf(a), "the player offers both copies");

    // The offer needs a copy that should play better than the one buffering.
    f.hub->setVideoCodecs({ QStringLiteral("h264") }, true);
    Access::heavyBuffering(*f.app);
    turn(300);
    require(f.app->bufferingPrompt().isEmpty(), "no offer when the only other copy can't be decoded here");
    f.hub->setVideoCodecs({}, false);
    Access::heavyBuffering(*f.app);
    waitUntil([&] { return !f.app->bufferingPrompt().isEmpty(); }, "heavy buffering offers the other copy");
    const QVariantMap offer = f.app->bufferingPrompt();
    require(offer.value(QStringLiteral("itemId")).toString() == b
            && offer.value(QStringLiteral("message"))
                .toString()
                .startsWith(QStringLiteral("Buffering a lot. Switch to")),
        "the offer names the better copy");
    f.app->dismissBufferingPrompt();
    Access::heavyBuffering(*f.app);
    turn(300);
    require(f.app->bufferingPrompt().isEmpty(), "a dismissed offer does not come back for the same film");

    f.player->seek(6.0);
    waitUntil([&] { return std::abs(f.player->positionSeconds() - 6.0) < 0.5 && !f.player->seeking(); },
        "the first copy reaches six seconds");
    const qint64 at = playbackPositionTicks(f.player->positionSeconds());
    const qsizetype firstResolves = f.resolves(f.first).size();
    f.app->switchPlaybackSource(b);
    waitUntil([&] { return !f.resolves(f.second).isEmpty(); }, "the other server resolves its copy");
    waitUntil([&] { return f.player->fileLoaded() && f.app->playingItemId() == b; }, "the other copy plays");
    const QVariantMap resolved = f.resolves(f.second).constLast().toMap();
    require(resolved.value(QStringLiteral("itemId")).toString() == QStringLiteral("b")
            && std::llabs(resolved.value(QStringLiteral("positionTicks")).toString().toLongLong() - at) < 10'000'000,
        "the other copy starts where the first one was");
    require(f.app->playQueue()->currentItem().id == b, "the queue now holds the copy that plays");
    require(f.resolves(f.first).size() == firstResolves, "the first server is not asked again");
    waitUntil([&] { return !f.app->property("busy").toBool(); }, "the switch finishes");
    std::cout << "playback-source-switch: offer, dismissal and a switch at the same position passed\n";
    return 0;
}

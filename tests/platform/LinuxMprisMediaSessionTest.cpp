#include "platform/linux/LinuxMprisMediaSession.h"

#include "TestMain.h"
#include "TestRequire.h"
#include "TestWait.h"
#include "platform/ScreenSaverInhibitor.h"

#include <QCoreApplication>
#include <QDBusArgument>
#include <QDBusMessage>
#include <QDBusPendingCallWatcher>
#include <QDBusVariant>
#include <QEventLoop>
#include <QFile>
#include <QProcess>
#include <QTemporaryDir>

#include <cstdlib>
#include <limits>
#include <memory>

namespace {
using SpoolTests::require;
using namespace Spool;

class Shell final : public QObject {
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.gnome.Shell")
    Q_PROPERTY(QString ShellVersion READ version)
public:
    QString number;
    int queries = 0;
    QString version()
    {
        ++queries;
        return number;
    }
};

class SleepService final : public QObject {
    Q_OBJECT
public:
    bool gnome = false;
    uint issued = 37;
    int acquired = 0;
    int released = 0;
public slots:
    uint Inhibit(QString app, uint window, QString reason, uint flags)
    {
        require(gnome && !window && flags == 4 && app == "Spool" && !reason.isEmpty(), "GNOME inhibits suspend alone");
        ++acquired;
        return issued;
    }
    uint Inhibit(QString app, QString reason)
    {
        require(!gnome && app == "Spool" && !reason.isEmpty(), "identify transfer");
        ++acquired;
        return issued;
    }
    void Uninhibit(uint cookie)
    {
        require(gnome && cookie == issued, "release the GNOME session cookie");
        ++released;
    }
    void UnInhibit(uint cookie)
    {
        require(!gnome && cookie == issued, "release the power management cookie");
        ++released;
    }
};

void downloadSleep(QDBusConnection bus, QDBusConnection other)
{
    const QString shellName = "org.gnome.Shell", shellPath = "/org/gnome/Shell";
    Shell shell;
    shell.number = "50.1";
    for (const auto service : { "org.gnome.SessionManager", "org.freedesktop.PowerManagement.Inhibit" }) {
        qputenv("XDG_CURRENT_DESKTOP", service == QStringLiteral("org.gnome.SessionManager") ? "GNOME" : "KDE");
        SleepService fake;
        fake.gnome = service == QStringLiteral("org.gnome.SessionManager");
        const auto path = "/" + QString(service).replace('.', '/');
        require(
            bus.registerService(service) && bus.registerObject(path, service, &fake, QDBusConnection::ExportAllSlots),
            "register desktop stand-in");
        if (fake.gnome) {
            Shell old;
            old.number = "49.3";
            for (bool known : { false, true }) {
                if (known)
                    require(other.registerService(shellName)
                            && other.registerObject(shellPath, shellName, &old, QDBusConnection::ExportAllProperties),
                        "register old shell");
                auto skip = preventDownloadSleep();
                SpoolTests::waitUntil(
                    [] { return QCoreApplication::instance()->findChildren<QDBusPendingCallWatcher *>().isEmpty(); },
                    "finish shell check");
                require(fake.acquired == 0, "unknown and old GNOME must allow manual Suspend");
            }
            require(old.queries == 1 && other.unregisterService(shellName), "ask the old shell once");
            other.unregisterObject(shellPath);
            require(bus.registerService(shellName)
                    && bus.registerObject(shellPath, shellName, &shell, QDBusConnection::ExportAllProperties),
                "register current shell");
        }
        auto lease = preventDownloadSleep();
        SpoolTests::waitForCondition([&] { return fake.acquired == 1; });
        require(fake.acquired == 1 && !fake.released, "request automatic sleep inhibition on the private bus");
        lease.reset();
        SpoolTests::waitForCondition([&] { return fake.released == 1; });
        require(fake.released == 1, "release even if transfer stopped before reply");
        if (!fake.gnome) {
            qputenv("XDG_CURRENT_DESKTOP", "XFCE");
            lease = preventDownloadSleep();
            require(SpoolTests::waitForCondition([] {
                return QCoreApplication::instance()->findChildren<QDBusPendingCallWatcher *>().isEmpty();
            }) && fake.acquired == 1,
                "Xfce would disable blanking, so leave it alone");
            qputenv("XDG_CURRENT_DESKTOP", "KDE");
        }
        lease = preventDownloadSleep();
        SpoolTests::waitUntil([&] { return fake.acquired == 2; }, "another transfer acquires a lease");
        SleepService replacement;
        replacement.gnome = fake.gnome;
        replacement.issued = 53;
        require(bus.unregisterService(service)
                && other.registerObject(path, service, &replacement, QDBusConnection::ExportAllSlots)
                && other.registerService(service),
            "restart desktop service");
        SpoolTests::waitUntil([&] { return replacement.acquired == 1; }, "reacquire after service restart");
        require(!replacement.released, "the replacement never receives an old cookie");
        lease.reset();
        SpoolTests::waitUntil([&] { return replacement.released == 1; }, "release replacement cookie");
        require(other.unregisterService(service), "release replacement");
        other.unregisterObject(path);
        bus.unregisterObject(path);
        if (fake.gnome) {
            require(shell.queries == 1 && bus.unregisterService(shellName), "one check per shell owner");
            bus.unregisterObject(shellPath);
        }
    }
}

class SignalRecorder final : public QObject {
    Q_OBJECT
public:
    int changes = 0;
    QList<qint64> positions;
    QVariantMap lastChange;

public slots:
    void changed(const QString& interface, const QVariantMap& properties, const QStringList& invalidated)
    {
        require(interface == QLatin1String("org.mpris.MediaPlayer2.Player") && invalidated.isEmpty(),
            "property notifications must name the player interface");
        require(!properties.contains(QStringLiteral("Position")), "wire notifications must exclude Position");
        ++changes;
        lastChange = properties;
    }
    void seeked(qlonglong position)
    {
        positions.append(position);
    }
};

void flushBus(const QDBusConnection& client, const QString& service)
{
    // A round trip orders earlier signals, then a queued turn delivers them.
    auto message = QDBusMessage::createMethodCall(service, QStringLiteral("/org/mpris/MediaPlayer2"),
        QStringLiteral("org.freedesktop.DBus.Peer"), QStringLiteral("Ping"));
    QDBusPendingCallWatcher pending(client.asyncCall(message, 3000));
    QEventLoop loop;
    QObject::connect(&pending, &QDBusPendingCallWatcher::finished, &loop, &QEventLoop::quit);
    if (!pending.isFinished())
        loop.exec();
    require(pending.reply().type() == QDBusMessage::ReplyMessage, "private bus barrier must complete");
    QCoreApplication::sendPostedEvents();
    QCoreApplication::processEvents();
}

QVariantMap metadata(const LinuxMprisMediaSession& session)
{
    return session.properties().value(QStringLiteral("Metadata")).toMap();
}

QDBusMessage call(const QDBusConnection& connection, const QString& service, const QString& interface,
    const QString& method, const QList<QVariant>& arguments = {})
{
    auto message
        = QDBusMessage::createMethodCall(service, QStringLiteral("/org/mpris/MediaPlayer2"), interface, method);
    message.setArguments(arguments);
    QDBusPendingCallWatcher pending(connection.asyncCall(message, 3000));
    QEventLoop loop;
    QObject::connect(&pending, &QDBusPendingCallWatcher::finished, &loop, &QEventLoop::quit);
    if (!pending.isFinished())
        loop.exec();
    const auto reply = pending.reply();
    require(reply.type() == QDBusMessage::ReplyMessage, "private D-Bus method call must succeed");
    return reply;
}

void stateAndCommands()
{
    // An unconnected, named connection never touches the person's session bus.
    LinuxMprisMediaSession session(QDBusConnection(QStringLiteral("spool-mpris-no-bus")));
    require(!session.registered() && session.serviceName().isEmpty(), "no bus must be a quiet, safe no-op");
    int changes = 0;
    int seeks = 0;
    qint64 seekedPosition = -1;
    QVariantMap changed;
    QObject::connect(&session, &LinuxMprisMediaSession::propertiesChanged, [&](const QVariantMap& value) {
        ++changes;
        changed = value;
        require(
            !value.contains(QStringLiteral("Position")), "position ticks must never be exported as property changes");
    });
    QObject::connect(&session, &LinuxMprisMediaSession::seeked, [&](qint64 value) {
        ++seeks;
        seekedPosition = value;
    });
    require(session.properties().value(QStringLiteral("PlaybackStatus")) == QStringLiteral("Stopped")
            && metadata(session).isEmpty() && session.position() == 0,
        "initial session must be stopped and empty");
    MprisMediaSessionState state;
    state.active = true;
    state.trackId = QStringLiteral("opaque:track/with spaces?secret=hidden");
    state.title = QStringLiteral("Track title");
    state.artist = QStringLiteral("Artist");
    state.album = QStringLiteral("Album");
    state.durationUs = 90000000;
    state.positionUs = 30000000;
    state.rate = 1.5;
    state.volume = 0.4;
    state.canSeek = state.canGoNext = state.canGoPrevious = true;
    session.update(state);
    require(changes == 1 && session.properties().value(QStringLiteral("PlaybackStatus")) == QStringLiteral("Playing")
            && session.properties().value(QStringLiteral("Rate")).toDouble() == 1.5
            && session.properties().value(QStringLiteral("Volume")).toDouble() == 0.4,
        "active playback must map status, speed and volume");
    const auto track = metadata(session).value(QStringLiteral("mpris:trackid")).value<QDBusObjectPath>();
    require(track.path().startsWith(QLatin1String("/com/sachk/spool/track/t"))
            && !track.path().contains(QLatin1String("secret"))
            && metadata(session).value(QStringLiteral("mpris:length")).toLongLong() == 90000000
            && metadata(session).value(QStringLiteral("xesam:title")) == state.title
            && metadata(session).value(QStringLiteral("xesam:artist")).toStringList() == QStringList { state.artist }
            && metadata(session).value(QStringLiteral("xesam:album")) == state.album,
        "metadata must carry a typed, opaque track path and microsecond duration");
    for (int i = 0; i < 100; ++i) {
        state.positionUs += 1000;
        session.update(state);
    }
    require(changes == 1 && seeks == 0, "ordinary position ticks must produce no D-Bus notification traffic");
    state.positionUs = 10000000;
    session.update(state, true);
    require(changes == 1 && seeks == 1 && seekedPosition == state.positionUs,
        "a discontinuity must emit only Seeked at its actual position");
    state.paused = true;
    state.loopStatus = QStringLiteral("Track");
    state.shuffle = true;
    session.update(state);
    require(changes == 2 && changed.value(QStringLiteral("PlaybackStatus")) == QStringLiteral("Paused")
            && changed.value(QStringLiteral("LoopStatus")) == QStringLiteral("Track")
            && changed.value(QStringLiteral("Shuffle")).toBool() && session.position() == state.positionUs,
        "pause, repeat and shuffle must map without advancing the clock");

    const QStringList unsafeArtwork { QStringLiteral("https://user:password@example.test/art?api_key=secret#token"),
        QStringLiteral("https://example.test/secret/token/image"), QStringLiteral("https://example.test/cover.png"),
        QStringLiteral("file:///tmp/cover.png?token=secret"), QStringLiteral("file:///tmp/cover.png#secret"),
        QStringLiteral("file://user:secret@localhost/tmp/cover.png"), QStringLiteral("file://server/share/art.png"),
        QStringLiteral("file:relative.png"), QStringLiteral("image://artwork/authenticated"),
        QStringLiteral("data:image/png;base64,secret"), QStringLiteral("not a URL") };
    for (const auto& value : unsafeArtwork) {
        state.artworkUrl = value;
        session.update(state);
        require(
            !metadata(session).contains(QStringLiteral("mpris:artUrl")), "unsafe artwork must never reach metadata");
    }
    state.artworkUrl = QStringLiteral("file:///tmp/spool-public-art/cover.png");
    session.update(state);
    require(metadata(session).value(QStringLiteral("mpris:artUrl")) == state.artworkUrl,
        "locally exported artwork must be available to desktop widgets");

    QList<qint64> requested;
    QObject::connect(&session, &LinuxMprisMediaSession::seekRequested, [&](qint64 value) { requested.append(value); });
    session.seek(5000000);
    session.seek(std::numeric_limits<qint64>::min());
    session.seek(std::numeric_limits<qint64>::max());
    session.setPosition(track, 20000000);
    session.setPosition(track, std::numeric_limits<qint64>::max());
    session.setPosition(track, -1);
    session.setPosition(QDBusObjectPath(QStringLiteral("/stale")), 1000000);
    require(requested == QList<qint64> { 15000000, 0, 90000000, 20000000, 90000000 },
        "seek commands must clamp without overflow, ignore negative absolute positions and stale track IDs");
    state.canSeek = false;
    session.update(state);
    session.seek(1);
    session.setPosition(track, 1);
    require(requested.size() == 5, "unseekable media must not dispatch seeks");

    int plays = 0, pauses = 0, toggles = 0, stops = 0, nexts = 0, previous = 0;
    int rates = 0, volumes = 0, loops = 0, shuffles = 0;
    QObject::connect(&session, &LinuxMprisMediaSession::playRequested, [&] { ++plays; });
    QObject::connect(&session, &LinuxMprisMediaSession::pauseRequested, [&] { ++pauses; });
    QObject::connect(&session, &LinuxMprisMediaSession::playPauseRequested, [&] { ++toggles; });
    QObject::connect(&session, &LinuxMprisMediaSession::stopRequested, [&] { ++stops; });
    QObject::connect(&session, &LinuxMprisMediaSession::nextRequested, [&] { ++nexts; });
    QObject::connect(&session, &LinuxMprisMediaSession::previousRequested, [&] { ++previous; });
    QObject::connect(&session, &LinuxMprisMediaSession::rateRequested, [&](double value) {
        require(value == 2.0, "valid rate must dispatch unchanged");
        ++rates;
    });
    QObject::connect(&session, &LinuxMprisMediaSession::volumeRequested, [&](double value) {
        require(value == 0.0 || value == 1.0, "volume must clamp to player range");
        ++volumes;
    });
    QObject::connect(&session, &LinuxMprisMediaSession::loopStatusRequested, [&](const QString&) { ++loops; });
    QObject::connect(&session, &LinuxMprisMediaSession::shuffleRequested, [&](bool) { ++shuffles; });
    session.play();
    session.pause();
    session.playPause();
    session.next();
    session.previous();
    session.setRate(2.0);
    session.setRate(0);
    session.setRate(-1);
    session.setRate(5);
    session.setRate(std::numeric_limits<double>::quiet_NaN());
    session.setVolume(-1);
    session.setVolume(10);
    session.setVolume(std::numeric_limits<double>::infinity());
    session.setLoopStatus(QStringLiteral("Playlist"));
    session.setLoopStatus(QStringLiteral("invalid"));
    session.setShuffle(false);
    state.canGoNext = state.canGoPrevious = false;
    session.update(state);
    session.next();
    session.previous();
    session.stop();
    session.play();
    session.pause();
    session.playPause();
    session.seek(1);
    session.stop();
    require(plays == 1 && pauses == 2 && toggles == 1 && nexts == 1 && previous == 1 && stops == 1 && rates == 1
            && volumes == 2 && loops == 1 && shuffles == 1,
        "commands must dispatch once and obey capability and active-session gates");
    require(metadata(session).isEmpty() && session.position() == 0
            && !session.properties().value(QStringLiteral("CanPlay")).toBool()
            && !session.properties().value(QStringLiteral("CanSeek")).toBool(),
        "stop must clear metadata, position and transport capabilities");
    const int clearedChanges = changes;
    session.clear();
    session.clear();
    require(changes == clearedChanges, "repeated logout/shutdown clears must be silent");
    session.update(state);
    session.clear();
    require(metadata(session).isEmpty(), "logout must clear a newly started track too");
}

void privateBus()
{
    // Do not inherit the host's session policy, activation services or NixOS
    // configuration paths. This bus exists only for this selector.
    QTemporaryDir directory;
    require(directory.isValid(), "private bus directory must exist");
    QFile configuration(directory.filePath(QStringLiteral("bus.conf")));
    require(configuration.open(QIODevice::WriteOnly), "private bus configuration must open");
    const QByteArray policy = QByteArrayLiteral("<busconfig><type>session</type><listen>unix:tmpdir=")
        + directory.path().toHtmlEscaped().toUtf8()
        + QByteArrayLiteral("</listen><auth>EXTERNAL</auth><policy context=\"default\">"
                            "<allow user=\"*\"/><allow own=\"*\"/><allow send_destination=\"*\"/>"
                            "<allow receive_sender=\"*\"/></policy></busconfig>");
    require(configuration.write(policy) == policy.size(), "private bus policy must be written");
    configuration.close();
    QProcess daemon;
    daemon.start(QStringLiteral("dbus-daemon"),
        { QStringLiteral("--config-file=") + configuration.fileName(), QStringLiteral("--nofork"),
            QStringLiteral("--print-address=1") });
    require(daemon.waitForStarted(3000) && daemon.waitForReadyRead(3000), "private session bus must start");
    const QString address = QString::fromUtf8(daemon.readLine()).trimmed();
    qputenv("DBUS_SESSION_BUS_ADDRESS", address.toUtf8());
    qputenv("DBUS_SYSTEM_BUS_ADDRESS", address.toUtf8());
    const auto server = QDBusConnection::connectToBus(address, QStringLiteral("spool-mpris-server"));
    const auto secondServer = QDBusConnection::connectToBus(address, QStringLiteral("spool-mpris-second-server"));
    auto client = QDBusConnection::connectToBus(address, QStringLiteral("spool-mpris-client"));
    require(server.isConnected() && secondServer.isConnected() && client.isConnected(),
        "private bus connections must work");
    const QString player = QStringLiteral("org.mpris.MediaPlayer2.Player");
    const QString root = QStringLiteral("org.mpris.MediaPlayer2");
    const QString properties = QStringLiteral("org.freedesktop.DBus.Properties");
    {
        auto session = std::make_unique<LinuxMprisMediaSession>(server);
        require(session->registered() && session->serviceName() == QStringLiteral("org.mpris.MediaPlayer2.spool"),
            "first instance must claim the standard desktop service name");
        LinuxMprisMediaSession second(secondServer);
        require(second.registered()
                && second.serviceName()
                    == QStringLiteral("org.mpris.MediaPlayer2.spool.instance%1")
                        .arg(QCoreApplication::applicationPid()),
            "a concurrent instance must claim its PID suffix without replacing the first instance");
        const QString service = session->serviceName();
        SignalRecorder recorder;
        require(client.connect(service, QStringLiteral("/org/mpris/MediaPlayer2"), properties,
                    QStringLiteral("PropertiesChanged"), &recorder, SLOT(changed(QString, QVariantMap, QStringList)))
                && client.connect(service, QStringLiteral("/org/mpris/MediaPlayer2"), player, QStringLiteral("Seeked"),
                    &recorder, SLOT(seeked(qlonglong))),
            "private client must subscribe to the standard MPRIS signals");
        const auto rootReply = call(client, service, properties, QStringLiteral("GetAll"), { root });
        const auto rootProperties = qdbus_cast<QVariantMap>(rootReply.arguments().at(0));
        require(rootProperties.value(QStringLiteral("Identity")) == QStringLiteral("Spool")
                && rootProperties.value(QStringLiteral("DesktopEntry")) == QStringLiteral("com.sachk.spool")
                && rootProperties.value(QStringLiteral("CanQuit")).toBool()
                && rootProperties.value(QStringLiteral("CanRaise")).toBool()
                && !rootProperties.value(QStringLiteral("HasTrackList")).toBool()
                && rootProperties.contains(QStringLiteral("SupportedUriSchemes"))
                && rootProperties.contains(QStringLiteral("SupportedMimeTypes")),
            "root interface must export the desktop identity and truthful capabilities");
        MprisMediaSessionState state;
        state.active = state.canSeek = true;
        state.trackId = QStringLiteral("private-bus-track");
        state.durationUs = 50000000;
        state.positionUs = 10000000;
        session->update(state);
        const auto playerReply = call(client, service, properties, QStringLiteral("GetAll"), { player });
        const auto playerProperties = qdbus_cast<QVariantMap>(playerReply.arguments().at(0));
        require(playerProperties.value(QStringLiteral("PlaybackStatus")) == QStringLiteral("Playing")
                && playerProperties.value(QStringLiteral("Position")).toLongLong() == state.positionUs
                && playerProperties.value(QStringLiteral("CanControl")).toBool()
                && playerProperties.value(QStringLiteral("MinimumRate")).toDouble() == 0.25
                && playerProperties.value(QStringLiteral("MaximumRate")).toDouble() == 4.0,
            "player properties must marshal through org.freedesktop.DBus.Properties");
        flushBus(client, service);
        require(recorder.changes == 1, "state changes must emit PropertiesChanged over D-Bus");
        for (int i = 0; i < 100; ++i) {
            state.positionUs += 1000;
            session->update(state);
        }
        flushBus(client, service);
        require(recorder.changes == 1 && recorder.positions.isEmpty(), "wire position ticks must remain silent");
        state.positionUs = 10000000;
        session->update(state, true);
        flushBus(client, service);
        require(recorder.changes == 1 && recorder.positions == QList<qint64> { state.positionUs },
            "discontinuities must emit the standard Seeked signal over D-Bus");
        int plays = 0, raises = 0, quits = 0;
        double volume = -1;
        qint64 position = -1;
        QObject::connect(session.get(), &LinuxMprisMediaSession::playRequested, [&] { ++plays; });
        QObject::connect(session.get(), &LinuxMprisMediaSession::raiseRequested, [&] { ++raises; });
        QObject::connect(session.get(), &LinuxMprisMediaSession::quitRequested, [&] { ++quits; });
        QObject::connect(
            session.get(), &LinuxMprisMediaSession::volumeRequested, [&](double value) { volume = value; });
        QObject::connect(
            session.get(), &LinuxMprisMediaSession::seekRequested, [&](qint64 value) { position = value; });
        call(client, service, player, QStringLiteral("Play"));
        call(client, service, root, QStringLiteral("Raise"));
        call(client, service, root, QStringLiteral("Quit"));
        call(client, service, player, QStringLiteral("Seek"), { QVariant::fromValue<qlonglong>(5000000) });
        require(position == 15000000, "D-Bus Seek must use signed microseconds");
        call(client, service, player, QStringLiteral("SetPosition"),
            { QVariant::fromValue(session->trackPath()), QVariant::fromValue<qlonglong>(20000000) });
        call(client, service, properties, QStringLiteral("Set"),
            { player, QStringLiteral("Volume"), QVariant::fromValue(QDBusVariant(0.6)) });
        require(plays == 1 && raises == 1 && quits == 1 && volume == 0.6 && position == 20000000,
            "D-Bus method and writable-property dispatch must reach native commands");
        session.reset();
        flushBus(client, second.serviceName());
        require(recorder.lastChange.value(QStringLiteral("PlaybackStatus")) == QStringLiteral("Stopped")
                && qdbus_cast<QVariantMap>(recorder.lastChange.value(QStringLiteral("Metadata"))).isEmpty(),
            "destruction must publish cleared playback metadata before releasing the service");
        LinuxMprisMediaSession replacement(server);
        require(replacement.registered() && replacement.serviceName() == service,
            "destruction must release both the service and object for reuse");
    }
    downloadSleep(server, secondServer);
    QDBusConnection::disconnectFromBus(QStringLiteral("spool-mpris-client"));
    QDBusConnection::disconnectFromBus(QStringLiteral("spool-mpris-second-server"));
    QDBusConnection::disconnectFromBus(QStringLiteral("spool-mpris-server"));
    daemon.terminate();
    require(daemon.waitForFinished(3000), "private bus must exit cleanly");
}
}

SPOOL_TEST_MAIN("linux-mpris-media-session")
{
    QCoreApplication app(argc, argv);
    stateAndCommands();
    privateBus();
    return EXIT_SUCCESS;
}

#include "LinuxMprisMediaSessionTest.moc"

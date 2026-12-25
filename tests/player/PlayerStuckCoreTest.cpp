#include "TestMain.h"
#include "TestRequire.h"
#include "TestWait.h"
#include "platform/NativeAppWindow.h"
#include "player/MpvVideoItem.h"
#include "player/PlayerController.h"
#include "provider/PlaybackSource.h"

#include <QElapsedTimer>
#include <QFile>
#include <QGuiApplication>
#include <QProcess>
#include <QQuickWindow>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QThread>

// A pipe that nobody empties, as mpv's sound output, stands in for a sound
// device that hangs. That takes a system with pipes in the file system.
#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID) && !defined(SPOOL_WEBOS)

#include <algorithm>
#include <atomic>
#include <clocale>
#include <csignal>
#include <cstdio>
#include <functional>
#include <memory>
#include <thread>
#include <utility>

#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

using SpoolTests::require;
using SpoolTests::waitUntil;

namespace {

// The interface has to answer within this however long a core takes.
constexpr qint64 kAnswerMs = 700;

std::atomic<int> coresLeftBehind = 0;

void countCoresLeftBehind(QtMsgType, const QMessageLogContext&, const QString& message)
{
    std::fprintf(stderr, "%s\n", qPrintable(message));
    coresLeftBehind += message.contains(QLatin1String("left an mpv core behind"));
}

// mpv's sound output. Its core stands still while nobody reads: from the moment
// it opens the pipe, or once the pipe is full.
class SoundPipe final {
public:
    explicit SoundPipe(const QString& path)
        : m_path(QFile::encodeName(path))
    {
        require(::mkfifo(m_path.constData(), 0600) == 0, "the sound pipe is made");
    }
    ~SoundPipe()
    {
        // Lets a core that still hangs go before the pipe does.
        play();
        QThread::msleep(500);
        m_ends = true;
        m_reader.join();
    }

    void play()
    {
        m_reading = true;
        if (!m_reader.joinable())
            m_reader = std::thread([this] { read(); });
    }
    void hang()
    {
        m_reading = false;
        m_full = false;
        waitUntil([this] { return m_full.load(); }, "the sound output stands still");
    }

private:
    void read()
    {
        const int pipe = ::open(m_path.constData(), O_RDONLY | O_NONBLOCK);
        ::fcntl(pipe, F_SETPIPE_SZ, 4096);
        int last = 0;
        QElapsedTimer still;
        still.start();
        QByteArray sound(1024, Qt::Uninitialized);
        while (!m_ends) {
            int waiting = 0;
            ::ioctl(pipe, FIONREAD, &waiting);
            // mpv writes in pieces, and the last may not fit.
            if (m_reading || waiting != std::exchange(last, waiting))
                still.start();
            m_full = waiting > 0 && still.elapsed() > 500;
            if (m_reading) [[maybe_unused]]
                const auto taken = ::read(pipe, sound.data(), size_t(sound.size()));
            QThread::msleep(2);
        }
        ::close(pipe);
    }

    const QByteArray m_path;
    std::atomic_bool m_reading { false };
    std::atomic_bool m_full { false };
    std::atomic_bool m_ends { false };
    std::thread m_reader;
};

// How long the event loop was away. An interface that waits for the core gets
// it back after ten seconds, so that it fails here rather than hangs.
class Interface final {
public:
    explicit Interface(std::unique_ptr<SoundPipe>& sound)
        : m_beat([this] { beat(); })
    {
        m_clock.start();
        m_timer.setTimerType(Qt::PreciseTimer);
        QObject::connect(&m_timer, &QTimer::timeout, m_beat);
        m_timer.start(5);
        m_rescue = std::thread([this, &sound] {
            while (!m_ends) {
                if (m_clock.elapsed() - m_last > 10000)
                    sound->play();
                QThread::msleep(50);
            }
        });
    }
    ~Interface()
    {
        m_ends = true;
        m_rescue.join();
    }
    void answers(const char *what)
    {
        beat();
        std::fprintf(stderr, "interface: %s: away for %lld ms at most\n", what, static_cast<long long>(m_longest));
        m_answered = m_answered && m_longest <= kAnswerMs;
        m_longest = 0;
    }
    bool answered() const
    {
        return m_answered;
    }

private:
    void beat()
    {
        const qint64 now = m_clock.elapsed();
        m_longest = std::max(m_longest, now - m_last.exchange(now));
    }
    const std::function<void()> m_beat;
    QElapsedTimer m_clock;
    QTimer m_timer;
    std::atomic<qint64> m_last { 0 };
    qint64 m_longest = 0;
    bool m_answered = true;
    std::atomic_bool m_ends { false };
    std::thread m_rescue;
};

// Signs in to one server at a time.
class Account final : public Spool::PlaybackSource {
public:
    QByteArray headers;
    QByteArray mediaRequestHeaders() const override
    {
        return headers;
    }
    QUrl mediaOrigin() const override
    {
        return {};
    }
    bool signedIn() const override
    {
        return true;
    }
    QCoro::Task<Spool::PlaybackSession> resolvePlayback(Spool::MovieItem, bool, bool, Spool::StreamChoice) override
    {
        co_return {};
    }
    QCoro::Task<std::vector<Spool::MediaSegment>> fetchMediaSegments(QString) override
    {
        co_return {};
    }
    QCoro::Task<std::vector<Spool::MovieItem>> fetchSeriesEpisodes(QString) override
    {
        co_return {};
    }
    QCoro::Task<Spool::PlaybackReply> reportPlaybackStart(Spool::PlaybackSession, double, int, bool) override
    {
        co_return {};
    }
    QCoro::Task<Spool::PlaybackReply> reportPlaybackProgress(
        Spool::PlaybackSession, qint64, bool, double, int, bool) override
    {
        co_return {};
    }
    QCoro::Task<Spool::PlaybackReply> reportPlaybackStopped(Spool::PlaybackSession, qint64, bool, double) override
    {
        co_return {};
    }
};

// Serves one film, and keeps what it was asked with.
class MediaServer final {
public:
    explicit MediaServer(const char *film)
    {
        QFile file(SpoolTests::fixturePath(film));
        require(file.open(QIODevice::ReadOnly) && m_server.listen(QHostAddress::LocalHost), "a server has the film");
        QObject::connect(&m_server, &QTcpServer::newConnection, &m_server, [this, body = file.readAll()] {
            while (QTcpSocket *socket = m_server.nextPendingConnection()) {
                QObject::connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
                QObject::connect(socket, &QTcpSocket::readyRead, socket, [this, socket, body] {
                    const QByteArray request = socket->property("request").toByteArray() + socket->readAll();
                    socket->setProperty("request", request);
                    if (!request.contains("\r\n\r\n"))
                        return;
                    requests.append(request);
                    socket->write("HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Length: "
                        + QByteArray::number(body.size()) + "\r\n\r\n" + body);
                    socket->disconnectFromHost();
                });
            }
        });
    }
    Spool::PlaybackSession film(const QString& id) const
    {
        Spool::PlaybackSession session;
        session.itemId = id;
        session.itemType = QStringLiteral("Movie");
        session.url = QStringLiteral("http://127.0.0.1:%1/film.mkv").arg(m_server.serverPort());
        session.playMethod = QStringLiteral("DirectPlay");
        return session;
    }

    QByteArrayList requests;

private:
    QTcpServer m_server;
};

struct Stage {
    Stage()
    {
        window = std::make_unique<Spool::NativeAppWindow>(QStringLiteral("stuck-core-test"));
        window->resize(320, 180);
        video = std::make_unique<Spool::MpvVideoItem>(window->contentItem());
        video->setSize(window->size());
        player = std::make_unique<Spool::PlayerController>(window.get(), &account, nullptr, QString());
        player->setMpvConfigPolicy({ Spool::MpvConfigPolicy::Mode::Custom, directory.path() });
        window->show();
    }
    ~Stage()
    {
        player->teardownMpv();
        sound.reset();
        video.reset();
        player.reset();
        window.reset();
    }

    void configure(const QByteArray& output)
    {
        QFile config(directory.filePath(QStringLiteral("mpv.conf")));
        require(config.open(QIODevice::WriteOnly) && config.write(output + "\nhwdec=no\nloop-file=inf\n") > 0,
            "the playback configuration writes");
    }
    void openSound()
    {
        const QString path = directory.filePath(QStringLiteral("sound%1").arg(++pipes));
        sound = std::make_unique<SoundPipe>(path);
        configure("ao=pcm\nao-pcm-waveheader=no\nao-pcm-file=" + QFile::encodeName(path));
    }
    static Spool::PlaybackSession film(const char *file, const QString& id)
    {
        Spool::PlaybackSession session;
        session.itemId = id;
        session.itemType = QStringLiteral("Movie");
        session.url = QUrl::fromLocalFile(SpoolTests::fixturePath(file)).toString();
        session.playMethod = QStringLiteral("DirectPlay");
        return session;
    }
    void playUntilItHangs(const char *file)
    {
        playUntilItHangs(film(file, QStringLiteral("hangs")));
    }
    void playUntilItHangs(const Spool::PlaybackSession& session)
    {
        openSound();
        sound->play();
        player->play(session);
        waitUntil([this] { return player->playbackReady() && player->positionSeconds() > 0; }, "the film plays");
        sound->hang();
    }

    QTemporaryDir directory;
    Account account;
    int pipes = 0;
    std::unique_ptr<SoundPipe> sound;
    std::unique_ptr<Spool::NativeAppWindow> window;
    std::unique_ptr<Spool::MpvVideoItem> video;
    std::unique_ptr<Spool::PlayerController> player;
};

constexpr const char *kFilm = "tests/fixtures/two-subtitles.mkv";
constexpr const char *kTwoLanguages = "tests/media/fixtures/two-languages.mka";

void pump(int milliseconds)
{
    QEventLoop loop;
    QTimer::singleShot(milliseconds, &loop, &QEventLoop::quit);
    loop.exec();
}

// The viewer goes back from a film whose core hangs, waits, and plays another.
void leavesTheCoreBehind(bool straightOn)
{
    Stage stage;
    std::unique_ptr<SoundPipe> hanging;
    stage.playUntilItHangs(kFilm);
    const int left = coresLeftBehind;
    Interface interface(stage.sound);
    if (!straightOn) {
        stage.player->stop();
        interface.answers("stop");
        // The core is given up in the meantime, and nothing waits for it later.
        pump(6000);
        interface.answers("back in the library");
    }
    stage.configure("ao=null");
    QElapsedTimer start;
    start.start();
    stage.player->play(Stage::film(kFilm, straightOn ? QStringLiteral("hangs") : QStringLiteral("next")), false, true);
    waitUntil(
        [&] { return stage.player->playbackReady() && stage.player->positionSeconds() > 0; }, "the next film plays");
    std::fprintf(stderr, "interface: %s after %lld ms\n", straightOn ? "another quality plays" : "the next film plays",
        static_cast<long long>(start.elapsed()));
    interface.answers(straightOn ? "another quality" : "next film");
    require(interface.answered(), "the interface answers while a core hangs");
    require(coresLeftBehind == left + 1, "one line in the log tells of the core that was left behind");
    if (!straightOn)
        require(start.elapsed() < 4000, "a core that was left behind holds up no later film");

    // The device answers after all: the old core ends, the film plays on.
    stage.sound->play();
    pump(1000);
    require(stage.player->playbackReady(), "the end of the old core does not touch the new film");
}

// A core that hangs has not taken back what signs it in to its server. The next
// film comes from another one, which must not see it.
void keepsTheSignInToItsServer()
{
    const QByteArray secret("X-Sign-In: made-up-secret");
    MediaServer first(kFilm);
    MediaServer second(kFilm);
    Stage stage;
    stage.account.headers = secret;
    stage.playUntilItHangs(first.film(QStringLiteral("first")));
    stage.player->stop();
    stage.account.headers.clear();
    stage.configure("ao=null");
    stage.player->play(second.film(QStringLiteral("second")));
    waitUntil([&] { return stage.player->playbackReady() && stage.player->positionSeconds() > 0; },
        "the film of the other server plays");
    stage.sound->play();
    pump(1000);
    const auto signedIn = [&](const QByteArray& request) { return request.contains(secret); };
    require(!first.requests.isEmpty() && std::ranges::all_of(first.requests, signedIn),
        "the first server gets its own sign-in");
    require(!second.requests.isEmpty() && std::ranges::none_of(second.requests, signedIn),
        "the second server never sees the sign-in of the first");
}

void answersWhileTheFilmHangs()
{
    Stage stage;
    stage.playUntilItHangs(kTwoLanguages);
    Interface interface(stage.sound);
    stage.player->selectAudio(stage.player->selectedAudioIndex() == 0 ? 1 : 0);
    pump(300);
    interface.answers("another audio track");
    stage.player->seek(stage.player->positionSeconds() + 10);
    pump(300);
    interface.answers("seek");
    stage.player->togglePause();
    stage.player->setVolume(40);
    pump(300);
    interface.answers("pause and volume");

    // Nobody presses a key: the film ends like one that broke.
    QString problem;
    QObject::connect(stage.player.get(), &Spool::PlayerController::playbackLoadFailed, stage.player.get(),
        [&](const QString&, qint64, const QString& message) { problem = message; });
    waitUntil([&] { return !problem.isEmpty(); }, "a film whose core hangs ends");
    interface.answers("the end of the film");
    require(interface.answered(), "the interface answers while a core hangs");
}

// The sound opens after the picture, and does not come back from it.
void failsWhenTheSoundDoesNotOpen()
{
    Stage stage;
    stage.openSound();
    QString problem;
    QObject::connect(stage.player.get(), &Spool::PlayerController::playbackLoadFailed, stage.player.get(),
        [&](const QString&, qint64, const QString& message) { problem = message; });
    Interface interface(stage.sound);
    stage.player->play(Stage::film(kFilm, QStringLiteral("never-opens")));
    waitUntil([&] { return !problem.isEmpty(); }, "a film whose sound never opens does not start");
    interface.answers("a start that hangs");
    require(interface.answered(), "the interface answers while a core hangs");
    require(!stage.player->sessionActive(), "the film is over");
}

// In a process of its own: from the middle of a film whose core hangs.
void quits(const char *program)
{
    QProcess app;
    app.setProcessChannelMode(QProcess::MergedChannels);
    QElapsedTimer clock;
    QObject::connect(&app, &QProcess::readyRead, &app, [&, seen = QByteArray()]() mutable {
        const QByteArray output = app.readAll();
        std::fputs(output.constData(), stderr);
        seen += output;
        if (!clock.isValid() && seen.contains("quits now"))
            clock.start();
    });
    app.start(QString::fromLocal8Bit(program), { "--child", "player-stuck-core", "--quit" });
    waitUntil([&] { return clock.isValid(); }, "the app plays a film that hangs");
    waitUntil([&] { return app.state() == QProcess::NotRunning; }, "an app whose core hangs quits");
    std::fprintf(stderr, "interface: the app is gone %lld ms after it quit\n", static_cast<long long>(clock.elapsed()));
    require(clock.elapsed() < 8000 && app.exitStatus() == QProcess::NormalExit, "an app whose core hangs quits soon");
}

} // namespace

SPOOL_TEST_MAIN("player-stuck-core")
{
    // Qt draws on a thread of its own, which must not wait for the core either.
    qputenv("QSG_RENDER_LOOP", "threaded");
    QQuickWindow::setGraphicsApi(QSGRendererInterface::OpenGL);
    qInstallMessageHandler(countCoresLeftBehind);
    QGuiApplication app(argc, argv);
    std::setlocale(LC_NUMERIC, "C");
    std::signal(SIGPIPE, SIG_IGN);
    if (qstrcmp(argv[argc - 1], "--quit") == 0) {
        auto stage = std::make_unique<Stage>();
        stage->playUntilItHangs(kFilm);
        std::fprintf(stderr, "quits now\n");
        stage->player->prepareForShutdown();
        // The core hangs on while everything around it goes.
        [[maybe_unused]] auto *sound = stage->sound.release();
        stage.reset();
        return EXIT_SUCCESS;
    }
    leavesTheCoreBehind(false);
    leavesTheCoreBehind(true);
    keepsTheSignInToItsServer();
    answersWhileTheFilmHangs();
    failsWhenTheSoundDoesNotOpen();
    quits(argv[0]);
    return EXIT_SUCCESS;
}

#endif

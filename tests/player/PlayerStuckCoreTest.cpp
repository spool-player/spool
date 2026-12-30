#include "TestMain.h"
#include "TestRequire.h"
#include "TestWait.h"
#include "platform/NativeAppWindow.h"
#include "player/MpvCore.h"
#include "player/MpvVideoItem.h"
#include "player/PlayerController.h"
#include "provider/PlaybackSource.h"

#include <QElapsedTimer>
#include <QFile>
#include <QGuiApplication>
#include <QMutex>
#include <QProcess>
#include <QQuickWindow>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QThread>
#include <QThreadPool>

// A pipe that nobody empties, as mpv's sound output, stands in for a sound
// device that hangs. That takes a system with pipes in the file system.
#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID) && !defined(SPOOL_WEBOS)

#include <algorithm>
#include <atomic>
#include <clocale>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <functional>
#include <memory>
#include <thread>
#include <utility>

#include <dlfcn.h>
#include <execinfo.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

extern "C" {
#include <mpv/client.h>
#include <mpv/render.h>
}

using SpoolTests::require;
using SpoolTests::waitUntil;

namespace {

// What happens right before mpv is asked to free a render context, on the thread
// that draws, how long that then took, and the core that was given the last one.
std::function<void()> beforeFreeing;
std::atomic<qint64> freedAfter { -1 };
std::atomic<mpv_handle *> drawing = nullptr;

// The interface has to answer within this however long a core takes.
constexpr qint64 kAnswerMs = 700;

std::atomic<int> coresLeftBehind = 0;
std::atomic<int> firstSwaps = 0;
QMutex logLock;
QString said;

void listen(QtMsgType, const QMessageLogContext&, const QString& message)
{
    const QMutexLocker locker(&logLock);
    said += message + u'\n';
    if (!message.contains(QLatin1String("[debug]")) && !message.contains(QLatin1String("[v]")))
        std::fprintf(stderr, "%s\n", qPrintable(message));
    coresLeftBehind += message.contains(QLatin1String("left an mpv core behind"));
    firstSwaps += message == QLatin1String("player: first video frame swapped");
}

// mpv's sound output. Its core stands still while nobody reads: from the moment
// it opens the pipe, or once the pipe is full.
class SoundPipe final {
public:
    SoundPipe(const QString& path, unsigned long readIntervalMs)
        : m_path(QFile::encodeName(path))
        , m_readIntervalMs(readIntervalMs)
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
    // Returns once the core stands still. Any thread may call it.
    void hang()
    {
        m_reading = false;
        m_full = false;
        for (int waited = 0; !m_full && waited < SpoolTests::kHangGuardMs; waited += 5)
            QThread::msleep(5);
        require(m_full, "the sound output stands still");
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
            QThread::msleep(m_readIntervalMs);
        }
        ::close(pipe);
    }

    const QByteArray m_path;
    const unsigned long m_readIntervalMs;
    std::atomic_bool m_reading { false };
    std::atomic_bool m_full { false };
    std::atomic_bool m_ends { false };
    std::thread m_reader;
};

// What the main thread is at, once it has been away for too long. In "stat", R
// is computing or waiting for a processor, S a lock or a message, D the disk;
// "wchan" is where the kernel has it. "schedstat" counts nanoseconds computed,
// nanoseconds waited for a processor, and turns: twice, 20 ms apart.
void explainStall(pthread_t mainThread)
{
    for (const char *name : { "stat", "wchan", "schedstat", "schedstat" }) {
        QFile file(QStringLiteral("/proc/self/task/%1/%2").arg(::getpid()).arg(QLatin1String(name)));
        if (file.open(QIODevice::ReadOnly))
            std::fprintf(stderr, "stall: %s: %s\n", name, file.readAll().trimmed().constData());
        QThread::msleep(20);
    }
    ::pthread_kill(mainThread, SIGUSR2);
}

// How long the event loop was away. An interface that waits for the core gets
// it back after ten seconds, so that it fails here rather than hangs.
class Interface final {
public:
    explicit Interface(std::unique_ptr<SoundPipe>& sound, qint64 limit = kAnswerMs)
        : m_beat([this] { beat(); })
        , m_limit(limit)
    {
        std::signal(SIGUSR2, [](int) {
            void *frames[64];
            ::backtrace_symbols_fd(frames, ::backtrace(frames, 64), STDERR_FILENO);
        });
        m_clock.start();
        m_timer.setTimerType(Qt::PreciseTimer);
        QObject::connect(&m_timer, &QTimer::timeout, m_beat);
        m_timer.start(5);
        m_rescue = std::thread([this, &sound, mainThread = ::pthread_self()] {
            bool explained = false;
            while (!m_ends) {
                if (!explained && m_clock.elapsed() - m_last > m_limit) {
                    explained = true;
                    explainStall(mainThread);
                }
                if (m_clock.elapsed() - m_last > 10000) {
                    require(bool(sound), "the interface stalled reading a playlist");
                    sound->play();
                }
                QThread::msleep(10);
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
        m_answered = m_answered && m_longest <= m_limit;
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
    const qint64 m_limit;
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
    int stops = 0;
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
    QCoro::Task<std::vector<Spool::MediaSegment>> fetchMediaSegments(QString, QString) override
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
        ++stops;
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
    void openSound(unsigned long readIntervalMs = 2)
    {
        const QString path = directory.filePath(QStringLiteral("sound%1").arg(++pipes));
        sound = std::make_unique<SoundPipe>(path, readIntervalMs);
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

// The notice comes only after longer than a sleeping disk needs.
template <typename Predicate> void waitForNotice(Predicate predicate, const char *message)
{
    require(SpoolTests::waitForEvent(predicate, 3 * SpoolTests::kHangGuardMs), message);
}

QString& problemOf(Stage& stage, QString& problem)
{
    QObject::connect(stage.player.get(), &Spool::PlayerController::playbackLoadFailed, stage.player.get(),
        [&](const QString&, qint64, const QString& message) { problem = message; });
    return problem;
}

int busyThreads()
{
    return Spool::MpvCore::threads().activeThreadCount();
}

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
    waitUntil([&] { return coresLeftBehind == left + 1; }, "a line in the log tells of the core that was left behind");
    if (!straightOn) {
        for (const auto *id : { "third", "fourth", "fifth" }) {
            stage.player->play(Stage::film(kFilm, QString::fromLatin1(id)), false, true);
            waitUntil([&] { return stage.player->playbackReady() && stage.player->positionSeconds() > 0; },
                "each film after it plays");
        }
        waitUntil([] { return busyThreads() <= 1; }, "one core that hangs keeps one thread, however many films follow");
    }
    require(coresLeftBehind == left + 1, "a core is left behind once");

    // The device answers after all: the old core ends, the film plays on.
    stage.sound->play();
    waitUntil([] { return busyThreads() == 0; }, "a core that was only slow gives everything back");
    pump(500);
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
    // What support asks for when a film does not play.
    stage.player->setMpvLogLevel(QStringLiteral("trace"));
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
    const QMutexLocker locker(&logLock);
    require(said.contains(QLatin1String("http-header-fields")), "mpv logs what it is given");
    require(!said.contains(QLatin1String("made-up-secret")), "the log never holds a sign-in, whatever its header");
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
    problemOf(stage, problem);
    waitForNotice(
        [&] { return problem.contains(QLatin1String("stopped responding")); }, "a film whose core hangs ends");
    interface.answers("the end of the film");
    require(interface.answered(), "the interface answers while a core hangs");
}

// Side by side: music whose sound never opens, a film whose core never gets
// ready, and one that waits for longer than a sleeping disk needs to wake up.
void givesUpOnlyWhatHangs()
{
    Stage unready;
    Stage silent;
    // The last one draws: there is one place for a picture at a time.
    Stage slow;
    slow.playUntilItHangs(kTwoLanguages);
    QString unreadyProblem;
    QString silentProblem;
    QString slowProblem;
    problemOf(unready, unreadyProblem);
    problemOf(silent, silentProblem);
    problemOf(slow, slowProblem);
    const QByteArray config = QFile::encodeName(unready.directory.filePath(QStringLiteral("mpv.conf")));
    require(::mkfifo(config.constData(), 0600) == 0, "the settings are on a disk that does not answer");
    silent.openSound();
    Interface interface(silent.sound);
    unready.player->play(Stage::film(kFilm, QStringLiteral("never-ready")));
    auto music = Stage::film(kTwoLanguages, QStringLiteral("never-opens"));
    music.itemType = QStringLiteral("Audio");
    silent.player->play(music);
    pump(20000);
    require(silentProblem.isEmpty() && unreadyProblem.isEmpty() && slowProblem.isEmpty(),
        "a film that a disk may still be waking up for is not given up");
    slow.sound->play();
    const double before = slow.player->positionSeconds();
    waitUntil(
        [&] { return std::abs(slow.player->positionSeconds() - before) > 0.5; }, "it plays on once the disk is awake");
    // The first one to go takes the one place for a picture along.
    bool slowPlays = false;
    waitForNotice(
        [&] {
            if (silentProblem.isEmpty() && unreadyProblem.isEmpty())
                slowPlays = slowProblem.isEmpty() && slow.player->playbackReady();
            return !silentProblem.isEmpty() && !unreadyProblem.isEmpty();
        },
        "what never opens its sound ends, and so does a film whose core never gets ready");
    require(silentProblem.contains(QLatin1String("stopped responding"))
            && unreadyProblem.contains(QLatin1String("stopped responding")),
        "the viewer hears why");
    interface.answers("two starts that hang");
    require(interface.answered(), "the interface answers while a core hangs");
    require(!silent.player->sessionActive() && !unready.player->sessionActive(), "both are over");
    require(slowPlays, "the slow one is not");
    ::close(::open(config.constData(), O_WRONLY));
}

// A device can finish only after the GUI handles a message. Make this
// happen after the renderer has detached, while the window can still draw.
void closesWithVideo()
{
    Stage stage;
    stage.playUntilItHangs(kFilm);
    freedAfter = -1;
    beforeFreeing = [] { };
    QObject::connect(stage.window.get(), &QQuickWindow::frameSwapped, stage.video.get(), [&] {
        if (!stage.video->m_renderLink->context.load())
            stage.sound->play();
    });
    stage.player->stop();
    stage.player->prepareForShutdown();
    stage.player->teardownMpv();
    require(freedAfter >= 0, "the last render context is freed before the window closes");
}

// The window loses its picture in the middle of a film, and the core blocks
// just when the renderer frees what it drew with.
void freesTheRendererOfACoreThatBlocks()
{
    Stage stage;
    stage.openSound();
    stage.sound->play();
    stage.player->play(Stage::film(kFilm, QStringLiteral("no-window")));
    waitUntil([&] { return stage.player->playbackReady() && stage.player->positionSeconds() > 0; }, "the film plays");
    // It draws, so it waits as long as the renderer does.
    Interface interface(stage.sound, 3000);
    freedAfter = -1;
    beforeFreeing = [&] {
        stage.sound->hang();
        // The core itself stands still once it waits for that output.
        const char *silence[] = { "set", "aid", "no", nullptr };
        mpv_command_async(drawing, 0, silence);
        QThread::msleep(300);
    };
    stage.video.reset();
    stage.window->update();
    waitUntil([&] { return freedAfter >= 0; }, "the renderer frees its context");
    std::fprintf(stderr, "interface: the context was freed in %lld ms\n", static_cast<long long>(freedAfter));
    require(freedAfter < 3000, "a renderer does not wait for a core that blocks");
    stage.sound->play();
}

QByteArray mpvSays(const char *name)
{
    char *value = mpv_get_property_string(drawing, name);
    const QByteArray copy(value);
    mpv_free(value);
    return copy;
}

// Everything Qt draws with goes along with the window, as after a graphics
// driver was reset, and comes back with it.
void losesWhatItDrawsWith(Stage& stage)
{
    stage.window->setPersistentGraphics(false);
    stage.window->setPersistentSceneGraph(false);
    stage.window->hide();
}

void losesTheRendererDuringMusic()
{
    Stage stage;
    stage.configure("ao=null");
    drawing = nullptr;
    stage.player->playLocalFiles({ QUrl::fromLocalFile(SpoolTests::fixturePath(kTwoLanguages)),
        QUrl::fromLocalFile(SpoolTests::fixturePath(kFilm)) });
    waitUntil(
        [&] {
            return drawing && stage.player->playbackReady() && stage.player->mediaKind() == QStringLiteral("audio")
                && stage.player->localPlaylistEntries().size() == 2;
        },
        "a song plays before a film");
    std::atomic_bool freed = false;
    beforeFreeing = [&] { freed = true; };
    losesWhatItDrawsWith(stage);
    waitUntil([&] { return freed.load(); }, "the song loses its renderer");
    stage.window->show();
    waitUntil([&] { return stage.window->isExposed(); }, "the window is back");
    const int before = firstSwaps;
    stage.player->stepLocalPlaylist(1);
    waitUntil(
        [&] {
            return stage.player->playbackReady() && stage.player->mediaKind() == QStringLiteral("video") && drawing
                && mpvSays("current-vo") == "libmpv" && firstSwaps > before;
        },
        "the film after the song has a picture");
}

enum class Loss { Hidden, Slow, Filter, SwitchedOff };

void getsItsPictureBack(Loss loss)
{
    Stage stage;
    const bool slow = loss == Loss::Slow;
    // Without its picture a film would race through a sound that is only written.
    stage.configure(loss == Loss::Filter ? "ao=null\nlavfi-complex=[vid1]bwdif[vo]" : "ao=null");
    if (slow) {
        // Pace the 8 kHz mono fixture at 1024 bytes per 64 ms. Draining it
        // at full speed loops back to zero before the pipe blocks.
        stage.openSound(64);
        stage.sound->play();
    }
    const auto film = Stage::film(kFilm, QStringLiteral("picture"));
    int again = 0;
    QObject::connect(stage.player.get(), &Spool::PlayerController::playbackInterrupted, stage.player.get(),
        [&](const QString&, qint64 ticks) {
            ++again;
            auto rest = film;
            rest.startTimeTicks = ticks;
            require(ticks > 0, "it goes on where it was");
            drawing = nullptr;
            stage.player->play(rest, false, true);
        });
    stage.player->play(film);
    waitUntil([&] { return stage.player->playbackReady() && stage.player->sampledPositionSeconds().value_or(0) >= 1; },
        "mpv has reported a place to resume");
    if (slow) {
        stage.sound->hang();
        const char *another[] = { "set", "ao", "null", nullptr };
        mpv_command_async(drawing, 0, another);
        pump(300);
    }
    if (loss == Loss::SwitchedOff) {
        require(mpv_set_property_string(drawing, "vid", "no") >= 0, "the viewer switches the picture off");
        waitUntil([] { return mpvSays("current-vo").isEmpty(); }, "the picture is off");
    }
    QElapsedTimer away;
    away.start();
    losesWhatItDrawsWith(stage);
    std::fprintf(stderr, "interface: the renderer is gone after %lld ms\n", static_cast<long long>(away.elapsed()));
    require(away.elapsed() < 4000, "the end of a renderer waits only so long");
    if (slow)
        stage.configure("ao=null");
    if (loss == Loss::Hidden)
        pump(7000);
    const int before = firstSwaps;
    stage.window->show();
    if (loss == Loss::SwitchedOff) {
        pump(500);
        require(!again && stage.player->sessionActive() && mpvSays("options/vid") == "no", "the picture stays off");
        return;
    }
    if (slow)
        stage.sound->play();
    waitUntil([&] { return again == 1 && drawing && stage.player->playbackReady() && firstSwaps > before; },
        "the replacement film swaps a new frame");
    waitUntil([] { return mpvSays("current-vo") == "libmpv" && mpvSays("current-tracks/video/id") == "1"; },
        "and has its picture again");
    pump(1000);
    require(again == 1 && stage.player->sessionActive(), "once is enough");
}

void hidesDuringRendererHandoff(bool restarting)
{
    Stage stage;
    stage.configure("ao=null");
    const auto film = Stage::film(kFilm, QStringLiteral("handoff"));
    int restarts = 0;
    QObject::connect(stage.player.get(), &Spool::PlayerController::playbackInterrupted, stage.player.get(),
        [&](const QString&, qint64 ticks) {
            ++restarts;
            auto rest = film;
            rest.startTimeTicks = ticks;
            stage.player->play(rest, false, true);
        });
    // Connect before the player on first play, after it on restart. In both
    // cases the renderer exists but the film has yet to load.
    if (restarting) {
        stage.player->play(film);
        waitUntil([&] { return stage.player->playbackReady(); }, "the film starts");
        losesWhatItDrawsWith(stage);
        waitUntil([&] { return restarts == 1 && stage.player->embeddedVideoOutput(); }, "the film restarts hidden");
    }
    bool hidden = false;
    QObject::connect(
        stage.video.get(), &Spool::MpvVideoItem::renderContextHandoffCompleted, stage.player.get(),
        [&] {
            require(!stage.player->fileLoaded(), "the window goes before file load");
            losesWhatItDrawsWith(stage);
            hidden = true;
        },
        Qt::SingleShotConnection);
    if (restarting)
        stage.window->show();
    else
        stage.player->play(film);
    waitUntil([&] { return hidden; }, "the window goes during handoff");
    const int before = firstSwaps;
    stage.window->show();
    waitUntil([&] { return firstSwaps > before && stage.player->playbackReady(); }, "the picture comes back");
    require(restarts == (restarting ? 2 : 1), "each lost renderer restarts the film once");
}

void releasesAChannelWaitingForItsPicture()
{
    Stage stage;
    stage.configure("ao=null");
    stage.window->hide();
    auto channel = Stage::film(kFilm, QStringLiteral("channel"));
    channel.live = true;
    int failures = 0;
    QObject::connect(stage.player.get(), &Spool::PlayerController::playbackLoadFailed, [&] { ++failures; });
    stage.player->play(channel);
    waitUntil([&] { return stage.player->embeddedVideoOutput(); }, "the channel waits for the renderer");
    require(
        stage.player->releaseLiveStream() && stage.account.stops == 1, "release returns the tuner before file load");
    emit stage.video->renderContextHandoffCompleted();
    require(!failures && stage.player->liveStreamReleased(), "a late renderer cannot fail the released channel");
    stage.player->stop();
    require(stage.account.stops == 1, "the tuner is returned exactly once before file load");

    stage.player->teardownForBackground();
    stage.player->play(channel, false, true);
    require(stage.player->sessionActive(), "the channel restarts in the background");
    waitUntil([&] { return !stage.player->sessionActive(); }, "the background restart ends");
    require(stage.account.stops == 2, "background teardown returns the tuner");
    stage.player->resyncForForeground();
    stage.window->show();
    stage.player->play(channel);
    waitUntil([&] { return stage.player->positionSeconds() > 1; }, "the channel plays past the teardown deadline");
}

// Between two files of a list mpv keeps its video output, but no track.
void losesTheRendererBetweenFiles()
{
    Stage stage;
    QFile config(stage.directory.filePath(QStringLiteral("mpv.conf")));
    require(config.open(QIODevice::WriteOnly) && config.write("ao=null\nhwdec=no\n") > 0, "the configuration writes");
    config.close();
    QString problem;
    int failures = 0;
    QObject::connect(stage.player.get(), &Spool::PlayerController::playbackLoadFailed, [&] { ++failures; });
    QObject::connect(
        stage.player.get(), &Spool::PlayerController::pictureFailed, stage.player.get(), [&](const QString& message) {
            ++failures;
            problem = message;
        });
    QByteArray output;
    bool between = false;
    QObject::connect(stage.player.get(), &Spool::PlayerController::localEntryEnded, stage.player.get(), [&] {
        if (std::exchange(between, true))
            return;
        beforeFreeing = [&] { output = mpvSays("current-vo"); };
        losesWhatItDrawsWith(stage);
        beforeFreeing = nullptr;
        stage.window->show();
    });
    const auto file = QUrl::fromLocalFile(SpoolTests::fixturePath(kFilm));
    stage.player->playLocalFiles({ file, file });
    waitUntil([&] { return stage.player->playbackReady() && stage.player->positionSeconds() > 0; }, "the list plays");
    stage.player->seek(stage.player->durationSeconds() - 1);
    waitUntil([&] { return between; }, "the first file ends");
    require(output.isEmpty(), "a context is not freed while mpv may still draw with it");
    waitUntil([&] { return !problem.isEmpty(); }, "the viewer hears that the picture is gone");
    require(failures == 1 && problem.contains(QLatin1String("picture did not come back")),
        "the lost picture has one notice");
}

// An open write end proves that mpv is reading, without giving it any bytes.
struct LateList {
    explicit LateList(const Stage& stage)
        : path(QFile::encodeName(stage.directory.filePath(QStringLiteral("late.m3u"))))
    {
        require(::mkfifo(path.constData(), 0600) == 0, "the playlist pipe is made");
    }
    void waitForReader()
    {
        waitUntil([&] { return writer >= 0 || (writer = ::open(path.constData(), O_WRONLY | O_NONBLOCK)) >= 0; },
            "mpv is waiting for the list");
    }
    QByteArray path;
    int writer = -1;
};

enum class LeaveList { Back, Quit, Timeout };

void lateList(bool append, LeaveList leave)
{
    Stage stage;
    stage.configure("ao=null");
    LateList list(stage);
    auto& player = *stage.player;
    const auto film = QUrl::fromLocalFile(SpoolTests::fixturePath(kFilm));
    const auto url = QUrl::fromLocalFile(QFile::decodeName(list.path));
    if (append) {
        player.playLocalFiles({ film });
        waitUntil([&] { return player.playbackReady() && player.positionSeconds() > 0; }, "a file plays");
    }
    Interface interface(stage.sound);
    if (append)
        require(player.appendLocalFiles({ url }), "the request to add a list is accepted");
    else
        player.playLocalFiles({ url });
    list.waitForReader();
    require(player.appendLocalFiles({ film, film }), "edits can follow a list that has yet to arrive");
    if (leave == LeaveList::Timeout) {
        QString problem;
        problemOf(stage, problem);
        waitForNotice([&] { return !problem.isEmpty(); }, "the usual retry notice arrives for an unresponsive list");
        require(!player.sessionActive() && problem.contains("stopped responding"), "the viewer can try again");
        ::close(list.writer);
    } else if (leave == LeaveList::Quit) {
        std::fprintf(stderr, "quits now\n");
        player.prepareForShutdown();
        // Keep the pipe open until the process goes.
    } else {
        player.stop();
        require(!player.sessionActive(), "Back leaves a list that never came");
        player.playLocalFiles({ film });
        waitUntil([&] { return player.playbackReady() && player.positionSeconds() > 0; }, "another film plays");
        ::close(list.writer);
        waitUntil([] { return busyThreads() == 0; }, "the previous core finishes");
        require(player.localPlaylistEntries().size() == 1, "late edits stay with the old core");
    }
    interface.answers(append ? "add list" : "open list");
    require(interface.answered(), "a slow playlist never holds up the interface");
}

void editsWhileBusy()
{
    Stage stage;
    stage.configure("ao=null");
    LateList list(stage);
    const auto film = QUrl::fromLocalFile(SpoolTests::fixturePath(kFilm));
    const auto loan = QUrl(QStringLiteral("content://lender.invalid/7"));
    auto file = std::make_shared<QFile>(film.toLocalFile());
    require(file->open(QFile::ReadOnly), "a file to lend opens");
    file->moveToThread(nullptr);
    std::weak_ptr<QFile> lent = file;
    auto& player = *stage.player;
    player.setLentFiles([&](const QUrl& url) { return Spool::LentFile { url, "loan.mkv", std::move(file) }; });
    player.playLocalFiles({ film, film, loan, film, film });
    const auto ids = [&] {
        QStringList result;
        for (const auto& row : player.localPlaylistEntries())
            result.append(row.toMap().value("id").toString());
        return result;
    };
    waitUntil([&] { return player.playbackReady() && ids().size() == 5 && drawing; }, "the queue plays");
    const auto seen = ids();
    const char *command[] = { "loadlist", list.path.constData(), "append", nullptr };
    require(mpv_command_async(drawing, 0, command) >= 0, "mpv opens another list");
    list.waitForReader();
    Interface interface(stage.sound, 200);
    require(player.moveLocalPlaylistRange(1, 2, 2), "the move is accepted while busy");
    require(player.moveLocalPlaylistRange(2, 2, 3, true), "a held key moves the same rows again");
    player.removeLocalPlaylistEntry(seen[2]);
    player.removeLocalPlaylistEntry(seen[2]);
    player.selectLocalPlaylistEntry(seen[3]);
    require(player.appendLocalFiles({ film }), "the append is accepted while busy");
    require(!lent.expired() && ids() == seen, "the loan and rows stay until mpv answers");
    interface.answers("edit while busy");
    require(interface.answered(), "editing a busy queue never holds up the interface");
    const auto bytes = "#EXTM3U\n" + QFile::encodeName(film.toLocalFile()) + "\n";
    require(::write(list.writer, bytes.constData(), bytes.size()) == bytes.size(), "the list arrives");
    ::close(list.writer);
    waitUntil(
        [&] {
            return lent.expired() && ids().size() == 6 && player.fileLoaded()
                && player.playbackItemId() == "local-playlist:" + seen[3];
        },
        "the loan returns and the chosen row plays");
    require(ids().first(4) == QStringList { seen[0], seen[3], seen[4], seen[1] },
        "moves and removals follow the rows the viewer saw, even among duplicates");
}

// In a process of its own: from the middle of a film whose core hangs, or hung
// for longer than the app waits and then went on.
void quits(const char *program, const char *how, int expected)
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
    app.start(QString::fromLocal8Bit(program), { "--child", "player-stuck-core", how });
    waitForNotice([&] { return clock.isValid(); }, "the app plays a film that hangs");
    waitUntil([&] { return app.state() == QProcess::NotRunning; }, "an app whose core hangs quits");
    std::fprintf(stderr, "interface: the app is gone %lld ms after it quit, with code %d\n",
        static_cast<long long>(clock.elapsed()), app.exitCode());
    require(app.exitStatus() == QProcess::NormalExit && app.exitCode() == expected,
        "an app leaves a core that hangs, and ends as usual once a slow one is done");
}

} // namespace

// Both stand before mpv's own, which they call.
extern "C" __attribute__((visibility("default"))) int mpv_render_context_create(
    mpv_render_context **context, mpv_handle *handle, mpv_render_param *params)
{
    static const auto real = reinterpret_cast<int (*)(mpv_render_context **, mpv_handle *, mpv_render_param *)>(
        ::dlsym(RTLD_NEXT, __func__));
    drawing = handle;
    return real(context, handle, params);
}

extern "C" __attribute__((visibility("default"))) void mpv_render_context_free(mpv_render_context *context)
{
    static const auto real = reinterpret_cast<void (*)(mpv_render_context *)>(::dlsym(RTLD_NEXT, __func__));
    const auto before = std::exchange(beforeFreeing, nullptr);
    if (before)
        before();
    QElapsedTimer freeing;
    freeing.start();
    real(context);
    if (before)
        freedAfter = freeing.elapsed();
}

SPOOL_TEST_MAIN("player-stuck-core")
{
    // Qt draws on a thread of its own, which must not wait for the core either.
    qputenv("QSG_RENDER_LOOP", "threaded");
    QQuickWindow::setGraphicsApi(QSGRendererInterface::OpenGL);
    qInstallMessageHandler(listen);
    QGuiApplication app(argc, argv);
    std::setlocale(LC_NUMERIC, "C");
    std::signal(SIGPIPE, SIG_IGN);
    const QByteArray mode(argv[argc - 1]);
    if (mode == "--quit-open" || mode == "--quit-append") {
        lateList(mode == "--quit-append", LeaveList::Quit);
        return EXIT_SUCCESS;
    }
    const bool slow = qstrcmp(argv[argc - 1], "--quit-slow") == 0;
    if (slow || qstrcmp(argv[argc - 1], "--quit") == 0) {
        auto stage = std::make_unique<Stage>();
        stage->playUntilItHangs(kFilm);
        if (slow) {
            // The picture goes while the core still hangs, and the core wakes up later.
            stage->player->stop();
            stage->player->teardownMpv();
            stage->video.reset();
            stage->window->update();
            pump(5000);
            stage->sound->play();
            waitUntil([] { return busyThreads() == 0; }, "the slow core has unloaded its film");
            std::fprintf(stderr, "quits now\n");
            stage.reset();
            return EXIT_SUCCESS;
        }
        std::fprintf(stderr, "quits now\n");
        stage->player->prepareForShutdown();
        // The core hangs on while everything around it goes.
        [[maybe_unused]] auto *sound = stage->sound.release();
        stage.reset();
        return EXIT_SUCCESS;
    }
    closesWithVideo();
    leavesTheCoreBehind(false);
    leavesTheCoreBehind(true);
    keepsTheSignInToItsServer();
    answersWhileTheFilmHangs();
    givesUpOnlyWhatHangs();
    lateList(false, LeaveList::Timeout);
    freesTheRendererOfACoreThatBlocks();
    losesTheRendererDuringMusic();
    getsItsPictureBack(Loss::Hidden);
    getsItsPictureBack(Loss::Slow);
    getsItsPictureBack(Loss::Filter);
    getsItsPictureBack(Loss::SwitchedOff);
    hidesDuringRendererHandoff(false);
    hidesDuringRendererHandoff(true);
    releasesAChannelWaitingForItsPicture();
    losesTheRendererBetweenFiles();
    quits(argv[0], "--quit", Spool::MpvCore::kHungExitCode);
    quits(argv[0], "--quit-slow", EXIT_SUCCESS);
    return EXIT_SUCCESS;
}

namespace {
int latePlaylists(int argc, char **argv)
{
    qputenv("QSG_RENDER_LOOP", "threaded");
    QQuickWindow::setGraphicsApi(QSGRendererInterface::OpenGL);
    QGuiApplication app(argc, argv);
    std::setlocale(LC_NUMERIC, "C");
    std::signal(SIGPIPE, SIG_IGN);
    editsWhileBusy();
    lateList(false, LeaveList::Back);
    lateList(true, LeaveList::Back);
    quits(argv[0], "--quit-open", Spool::MpvCore::kHungExitCode);
    quits(argv[0], "--quit-append", Spool::MpvCore::kHungExitCode);
    return EXIT_SUCCESS;
}
[[maybe_unused]] const bool lateRegistered = SpoolTests::registerTest("player-late-playlist", latePlaylists);
}

#endif

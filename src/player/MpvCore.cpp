#include "MpvCore.h"

extern "C" {
#include <mpv/client.h>
}

#include <QCoreApplication>
#include <QDeadlineTimer>
#include <QDebug>
#include <QTimer>

#include <algorithm>
#include <cstdlib>
#include <limits>
#include <utility>

namespace Spool {
namespace {
    // The cores with a film still to unload. Only the GUI thread looks here.
    struct Retired {
        std::shared_future<void> unloaded;
        QDeadlineTimer limit { MpvCore::kUnloadLimitMs };
        bool told = false;
    };
    std::vector<Retired> g_retired;

    // Whether one of them hangs. The log gets a word of each.
    bool leftBehind()
    {
        std::erase_if(g_retired, [](const Retired& core) {
            return core.unloaded.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
        });
        bool hangs = false;
        for (Retired& core : g_retired) {
            if (!core.limit.hasExpired())
                continue;
            hangs = true;
            if (!std::exchange(core.told, true))
                qWarning() << "player: left an mpv core behind that has not unloaded its film after"
                           << MpvCore::kUnloadLimitMs << "ms";
        }
        return hangs;
    }
}

// Each core has a thread of its own, so that one that hangs holds up no other.
QThreadPool& MpvCore::threads()
{
    static QThreadPool& pool = []() -> QThreadPool& {
        auto *pool = new QThreadPool;
        pool->setMaxThreadCount(std::numeric_limits<int>::max());
        qAddPostRoutine([] {
            const QDeadlineTimer limit(kQuitLimitMs);
            while (!threads().waitForDone(100)) {
                const bool hangs = leftBehind();
                if (!hangs && !limit.hasExpired())
                    continue;
                if (!hangs)
                    qCritical() << "player: an mpv core still hangs" << kQuitLimitMs
                                << "ms after quitting; leaving without it";
                std::_Exit(kHungExitCode);
            }
        });
        return *pool;
    }();
    return pool;
}

std::shared_ptr<MpvCore> MpvCore::own(mpv_handle *handle)
{
    return { new MpvCore(handle), [](MpvCore *core) { threads().start([core] { delete core; }); } };
}

MpvCore::MpvCore(mpv_handle *handle)
    : m_handle(handle)
{
}

MpvCore::~MpvCore()
{
    qInfo() << "player: calling mpv_terminate_destroy";
    mpv_terminate_destroy(m_handle);
    qInfo() << "player: mpv_terminate_destroy returned";
}

void MpvCore::keep(std::shared_ptr<void> borrowed)
{
    m_borrowed.push_back(std::move(borrowed));
}

void MpvCore::holdHook(uint64_t id)
{
    m_hook = id;
}

void MpvCore::continueHook()
{
    if (const uint64_t id = m_hook.exchange(0))
        threads().start([core = shared_from_this(), id] { mpv_hook_continue(core->m_handle, id); });
}

std::shared_future<void> MpvCore::releaseVideo(std::function<void()> released)
{
    if (m_retired) {
        m_unloaded.then(std::move(released));
        return m_unloaded.future();
    }
    // Without a track mpv closes the video output, and opens none again.
    auto done = std::make_shared<Unloaded>();
    done->then(std::move(released));
    threads().start([core = shared_from_this(), done] {
        if (char *wanted = mpv_get_property_string(core->m_handle, "options/vid")) {
            core->m_wantedVideo = wanted;
            mpv_free(wanted);
        }
        mpv_set_property_string(core->m_handle, "vid", "no");
        done->set();
    });
    return done->future();
}

void MpvCore::videoReleased()
{
    if (const char *wanted = m_wantedVideo.c_str(); !m_wantedVideo.empty())
        mpv_set_property_async(m_handle, 0, "options/vid", MPV_FORMAT_STRING, &wanted);
}

std::shared_future<void> MpvCore::retire(std::shared_ptr<MpvCore> core)
{
    auto unloaded = core->m_unloaded.future();
    core->m_retired = true;
    g_retired.push_back({ unloaded });
    if (auto *app = QCoreApplication::instance())
        QTimer::singleShot(kUnloadLimitMs + 50, Qt::PreciseTimer, app, [] { leftBehind(); });
    if (core.use_count() > 1) {
        threads().start([core = std::move(core)] {
            while (core.use_count() > 1) {
                if (!core->unloading()) {
                    // mpv has closed them, though a renderer may keep the core.
                    core->m_borrowed.clear();
                    core->m_unloaded.set();
                    qInfo() << "player: unloaded an mpv core its renderer still holds";
                    break;
                }
            }
        });
    }
    return unloaded;
}

// One step on the way to an idle core. False once nothing is left of the film.
bool MpvCore::unloading()
{
    constexpr uint64_t StopReply = std::numeric_limits<uint64_t>::max();
    const auto has = [this](const char *name) {
        char *value = mpv_get_property_string(m_handle, name);
        mpv_free(value);
        return value != nullptr;
    };
    // Through the queue, behind a load that may still be in it. A client that
    // left too many events unread is refused until it has read them.
    const char *stop[] = { "stop", nullptr };
    m_stopSent = m_stopSent || mpv_command_async(m_handle, StopReply, stop) >= 0;
    if (const uint64_t id = m_hook.exchange(0))
        mpv_hook_continue(m_handle, id);
    // Gapless playback keeps the audio output open for longer than the file.
    // Without a video output nothing holds the render context any more.
    const bool empty = m_stopped && !has("path") && !has("current-ao") && !has("current-vo");
    // By the time the file is gone, the hook that follows it has been sent.
    const mpv_event *event = mpv_wait_event(m_handle, empty ? 0 : 0.01);
    if (event->event_id == MPV_EVENT_HOOK)
        holdHook(static_cast<mpv_event_hook *>(event->data)->id);
    m_stopped = m_stopped || (event->event_id == MPV_EVENT_COMMAND_REPLY && event->reply_userdata == StopReply);
    return !empty || event->event_id != MPV_EVENT_NONE;
}

} // namespace Spool

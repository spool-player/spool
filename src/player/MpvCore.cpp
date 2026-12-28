#include "MpvCore.h"

#include "../common/TrimHeap.h"

extern "C" {
#include <mpv/client.h>
}

#include <QCoreApplication>
#include <QDeadlineTimer>
#include <QDebug>
#include <QThread>
#include <QThreadPool>
#include <QTimer>

#include <algorithm>
#include <cstdlib>
#include <limits>
#include <utility>

namespace Spool {
namespace {
    // The cores with a film to unload, and until when that is waited for. Only
    // the GUI thread looks here.
    std::vector<std::pair<std::shared_future<void>, QDeadlineTimer>> g_retired;

    bool waiting(const std::shared_future<void>& unloaded)
    {
        return unloaded.wait_for(std::chrono::seconds(0)) != std::future_status::ready;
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
                const auto hangs = [](const auto& core) { return core.second.hasExpired() && waiting(core.first); };
                if (!limit.hasExpired() && std::ranges::none_of(g_retired, hangs))
                    continue;
                qCritical() << "player: an mpv core still hangs; leaving without it";
                std::_Exit(kHungExitCode);
            }
        });
        return *pool;
    }();
    return pool;
}

std::shared_ptr<MpvCore> MpvCore::own(mpv_handle *handle)
{
    return { new MpvCore(handle), [](MpvCore *core) {
                threads().start([core] {
                    // Destruction releases what mpv borrowed and wakes its successor
                    // before we enter the allocator.
                    const bool trim = core->m_trimOnDestroy;
                    delete core;
                    if (trim)
                        trimHeap();
                });
            } };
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

std::shared_future<void> MpvCore::releaseVideo(std::function<void()> lost, std::function<void()> released)
{
    if (m_retired) {
        m_unloaded.then(std::move(released));
        return m_unloaded.future();
    }
    auto done = std::make_shared<std::promise<void>>();
    threads().start([core = shared_from_this(), done, lost = std::move(lost), released = std::move(released)] {
        // Ask before disabling the track. A viewer who turned video off wants it left off.
        char *wanted = mpv_get_property_string(core->m_handle, "options/vid");
        if (qstrcmp(wanted, "no") != 0)
            lost();
        mpv_free(wanted);
        // Without a track mpv closes the video output, and opens none again.
        // Between two files, or for a filter graph, it keeps the open one.
        mpv_set_property_string(core->m_handle, "vid", "no");
        while (core->has("current-vo"))
            QThread::msleep(10);
        done->set_value();
        released();
    });
    return done->get_future().share();
}

bool MpvCore::has(const char *name) const
{
    char *value = mpv_get_property_string(m_handle, name);
    mpv_free(value);
    return value != nullptr;
}

std::shared_future<void> MpvCore::retire(std::shared_ptr<MpvCore> core, Retirement reason)
{
    auto unloaded = core->m_unloaded.future();
    core->m_retired = true;
#if defined(__GLIBC__)
    core->m_trimOnDestroy = reason == Retirement::TrimHeap;
#else
    Q_UNUSED(reason)
#endif
    std::erase_if(g_retired, [](const auto& earlier) { return !waiting(earlier.first); });
    g_retired.emplace_back(unloaded, QDeadlineTimer(kUnloadLimitMs));
    if (auto *app = QCoreApplication::instance())
        QTimer::singleShot(kUnloadLimitMs, Qt::PreciseTimer, app, [unloaded] {
            if (waiting(unloaded))
                qWarning() << "player: left an mpv core behind that has not unloaded its film after" << kUnloadLimitMs
                           << "ms";
        });
    if (core.use_count() > 1) {
        threads().start([core = std::move(core)] {
            while (core.use_count() > 1) {
                if (!core->unloading()) {
                    // mpv has closed them, though a renderer may keep the core.
                    core->m_borrowed.clear();
                    core->m_unloaded.set();
                    qInfo() << "player: unloaded an mpv core its renderer still holds";
                    if (!core->m_trimOnDestroy)
                        return;
                    // Give the renderer time to free its surfaces before we
                    // take arena locks. A hidden window may never draw again.
                    const QDeadlineTimer grace(250);
                    while (core.use_count() > 1 && !grace.hasExpired())
                        QThread::msleep(10);
                    if (core.use_count() > 1) {
                        core->m_trimOnDestroy = false;
                        trimHeap();
                    }
                    return;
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

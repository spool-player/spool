#include "MpvCore.h"

extern "C" {
#include <mpv/client.h>
}

#include <QCoreApplication>
#include <QDeadlineTimer>
#include <QDebug>

#include <chrono>
#include <cstdlib>
#include <limits>
#include <utility>

namespace Spool {
namespace {
    std::atomic<int> g_leftBehind { 0 };
}

// Each core has a thread of its own, so that one that hangs holds up no other.
QThreadPool& MpvCore::threads()
{
    static QThreadPool& pool = []() -> QThreadPool& {
        auto *pool = new QThreadPool;
        pool->setMaxThreadCount(std::numeric_limits<int>::max());
        qAddPostRoutine([] {
            const QDeadlineTimer limit(kQuitLimitMs);
            while (g_leftBehind == 0 && !limit.hasExpired()) {
                if (threads().waitForDone(100) && g_leftBehind == 0)
                    return;
            }
            if (g_leftBehind == 0)
                qCritical() << "player: an mpv core still hangs" << kQuitLimitMs
                            << "ms after quitting; leaving without it";
            std::_Exit(kHungExitCode);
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
    m_steps.setMaxThreadCount(1);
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

bool MpvCore::freesRenderContext(bool wait)
{
    auto answer = unloaded();
    if (!m_retired) {
        const auto asked = std::make_shared<std::promise<void>>();
        answer = asked->get_future().share();
        threads().start([core = shared_from_this(), asked] {
            core->has("vo");
            asked->set_value();
        });
        wait = true;
    }
    return answer.wait_for(std::chrono::milliseconds(wait ? kUnloadLimitMs / 2 : 0)) == std::future_status::ready;
}

void MpvCore::leaveBehind(std::shared_ptr<MpvCore> core)
{
    ++g_leftBehind;
    new std::shared_ptr<MpvCore>(std::move(core));
}

std::shared_future<void> MpvCore::retire(std::shared_ptr<MpvCore> core)
{
    auto unloaded = core->unloaded();
    core->m_retired = true;
    threads().start([unloaded] {
        if (unloaded.wait_for(std::chrono::milliseconds(kUnloadLimitMs)) == std::future_status::ready)
            return;
        qWarning() << "player: left an mpv core behind that has not unloaded its film after" << kUnloadLimitMs << "ms";
        ++g_leftBehind;
        unloaded.wait();
        --g_leftBehind;
    });
    if (core.use_count() > 1) {
        threads().start([core = std::move(core)] {
            while (core.use_count() > 1) {
                if (!core->unloading()) {
                    core->m_unloaded.set();
                    qInfo() << "player: unloaded an mpv core its renderer still holds";
                    break;
                }
            }
        });
    }
    return unloaded;
}

bool MpvCore::has(const char *property) const
{
    char *value = mpv_get_property_string(m_handle, property);
    mpv_free(value);
    return value != nullptr;
}

// One step on the way to an idle core. False once nothing is left of the film.
bool MpvCore::unloading()
{
    constexpr uint64_t StopReply = std::numeric_limits<uint64_t>::max();
    // Through the queue, behind a load that may still be in it. A client that
    // left too many events unread is refused until it has read them.
    const char *stop[] = { "stop", nullptr };
    m_stopSent = m_stopSent || mpv_command_async(m_handle, StopReply, stop) >= 0;
    continueHook();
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

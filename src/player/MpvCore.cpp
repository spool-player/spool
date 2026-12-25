#include "MpvCore.h"

extern "C" {
#include <mpv/client.h>
}

#include <QCoreApplication>
#include <QDebug>
#include <QThreadPool>

#include <cstdlib>
#include <limits>
#include <utility>

namespace Spool {

// Each core has a thread of its own, so that one that hangs holds up no other.
QThreadPool& MpvCore::threads()
{
    static QThreadPool& pool = []() -> QThreadPool& {
        auto *pool = new QThreadPool;
        pool->setMaxThreadCount(std::numeric_limits<int>::max());
        qAddPostRoutine([] {
            if (threads().waitForDone(kQuitLimitMs))
                return;
            qCritical() << "player: an mpv core still hangs" << kQuitLimitMs << "ms after quitting; leaving without it";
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
        mpv_hook_continue(m_handle, id);
}

std::shared_future<void> MpvCore::retire(std::shared_ptr<MpvCore> core)
{
    auto unloaded = core->m_unloaded.future();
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
    continueHook();
    // Gapless playback keeps the audio output open for longer than the file.
    const bool empty = m_stopped && !has("path") && !has("current-ao");
    // By the time the file is gone, the hook that follows it has been sent.
    const mpv_event *event = mpv_wait_event(m_handle, empty ? 0 : 0.01);
    if (event->event_id == MPV_EVENT_HOOK)
        holdHook(static_cast<mpv_event_hook *>(event->data)->id);
    m_stopped = m_stopped || (event->event_id == MPV_EVENT_COMMAND_REPLY && event->reply_userdata == StopReply);
    return !empty || event->event_id != MPV_EVENT_NONE;
}

} // namespace Spool

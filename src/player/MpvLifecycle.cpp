#include "MpvLifecycle.h"
extern "C" {
#include <mpv/client.h>
}

#include <QDebug>

#include <utility>

namespace Spool {

MpvLifecycle::~MpvLifecycle()
{
    destroy();
}

mpv_handle *MpvLifecycle::handle() const
{
    return m_handle.load();
}

bool MpvLifecycle::adopt(std::shared_ptr<MpvCore> core, EventHandler eventHandler)
{
    mpv_handle *handle = core ? core->handle() : nullptr;
    if (!handle || m_core || m_eventThread.joinable())
        return false;

    m_pendingFileLoads = 0;
    m_core = std::move(core);
    m_handle = handle;
    m_stopFlag = std::make_shared<std::atomic_bool>(false);
    m_eventThread = std::thread([handle, eventHandler = std::move(eventHandler), stop = m_stopFlag]() mutable {
        runEventLoop(handle, std::move(eventHandler), stop);
    });
    return true;
}

std::shared_ptr<MpvCore> MpvLifecycle::retire()
{
    mpv_handle *handle = m_handle.exchange(nullptr);
    if (m_stopFlag)
        m_stopFlag->store(true);
    if (handle)
        mpv_wakeup(handle);
    // Once joined, the event handler can no longer run; only the core may
    // outlive this object.
    if (m_eventThread.joinable())
        m_eventThread.join();
    m_stopFlag.reset();
    m_pendingFileLoads = 0;

    if (m_core.use_count() > 1) {
        qInfo() << "player: the renderer still holds the mpv core";
        const char *stop[] = { "stop", nullptr };
        mpv_command_async(handle, 0, stop);
    }
    return std::move(m_core);
}

void MpvLifecycle::destroy()
{
    retire();
}

std::shared_future<void> MpvLifecycle::destroyAsync()
{
    auto core = retire();
    if (!core)
        return {};

    std::promise<void> released;
    std::shared_future<void> retirement = released.get_future().share();
    std::thread([core = std::move(core), released = std::move(released)]() mutable {
        core.reset();
        released.set_value();
    }).detach();
    return retirement;
}

void MpvLifecycle::beginFileLoad()
{
    m_pendingFileLoads.fetch_add(1, std::memory_order_acq_rel);
}

void MpvLifecycle::cancelFileLoad()
{
    int pending = m_pendingFileLoads.load(std::memory_order_acquire);
    while (pending > 0
        && !m_pendingFileLoads.compare_exchange_weak(
            pending, pending - 1, std::memory_order_acq_rel, std::memory_order_acquire)) {
    }
}

void MpvLifecycle::completeFileLoad()
{
    cancelFileLoad();
}

bool MpvLifecycle::hasPendingFileLoads() const
{
    return m_pendingFileLoads.load(std::memory_order_acquire) > 0;
}

void MpvLifecycle::runEventLoop(
    mpv_handle *handle, EventHandler eventHandler, const std::shared_ptr<std::atomic_bool>& stop)
{
    while (!stop->load()) {
        // mpv_wakeup interrupts this wait and remembers a wakeup that arrives
        // just before it. Idle/paused players need no timeout polling, and a
        // teardown need not wait for a polling timeout to expire.
        mpv_event *event = mpv_wait_event(handle, -1);
        if (stop->load())
            break;
        if (event && event->event_id != MPV_EVENT_NONE && eventHandler)
            eventHandler(event);
        if (event && event->event_id == MPV_EVENT_SHUTDOWN)
            break;
    }
}

} // namespace Spool

#pragma once

#include "MpvCore.h"

#include <atomic>
#include <functional>
#include <future>
#include <memory>
#include <thread>

struct mpv_event;
struct mpv_handle;

namespace Spool {

class MpvLifecycle final {
public:
    using EventHandler = std::function<void(mpv_event *)>;

    ~MpvLifecycle();

    mpv_handle *handle() const;
    // The adopted core, for the thread that adopts and destroys.
    const std::shared_ptr<MpvCore>& core() const
    {
        return m_core;
    }
    bool adopt(std::shared_ptr<MpvCore> core, EventHandler eventHandler);
    // Both let go of the core, which destroys it unless a renderer still holds
    // it. That core falls silent here and goes with its render context.
    void destroy();
    // Stops event delivery before returning, then lets go of the core on a
    // detached worker. Event handlers may refer to the owning controller; only
    // destruction of the self-contained mpv core may outlive it. The future is
    // ready once the worker has let go (invalid when there was no core), so a
    // successor can wait for the old core's media resources without blocking
    // the caller.
    std::shared_future<void> destroyAsync();

    void beginFileLoad();
    void cancelFileLoad();
    void completeFileLoad();
    bool hasPendingFileLoads() const;

private:
    std::shared_ptr<MpvCore> retire();
    static void runEventLoop(
        mpv_handle *handle, EventHandler eventHandler, const std::shared_ptr<std::atomic_bool>& stop);

    std::thread m_eventThread;
    // Each adopted core has its own stop flag, shared with its event thread.
    std::shared_ptr<std::atomic_bool> m_stopFlag;
    std::atomic<int> m_pendingFileLoads { 0 };
    std::shared_ptr<MpvCore> m_core;
    // The core's handle, for any thread.
    std::atomic<mpv_handle *> m_handle { nullptr };
};

} // namespace Spool

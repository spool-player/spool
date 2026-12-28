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
    // The adopted core, for its event handler and the thread that adopts it.
    const std::shared_ptr<MpvCore>& core() const
    {
        return m_core;
    }
    bool adopt(std::shared_ptr<MpvCore> core, EventHandler eventHandler);
    // Gives up the core. Event handlers may refer to the owning controller, so
    // the last of them has returned by then; only the self-contained core may
    // outlive it. The future is that of MpvCore::retire(), so that a successor
    // can wait for the old core's media resources (invalid without a core).
    std::shared_future<void> retire(MpvCore::Retirement reason = MpvCore::Retirement::SkipTrim);

    void beginFileLoad();
    void cancelFileLoad();
    void completeFileLoad();
    bool hasPendingFileLoads() const;

private:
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

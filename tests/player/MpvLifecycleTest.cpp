#include "player/MpvLifecycle.h"
#include "common/TrimHeap.h"

#include <mpv/client.h>

#include <QThreadPool>

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <fstream>
#include <future>
#include <iostream>
#include <latch>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace Spool;
using namespace std::chrono_literals;

// This target links the real MpvLifecycle with these fake client API
// functions, not libmpv. The fake exposes the races a real idle core cannot
// reliably schedule for a test: wakeup just before waiting, a busy callback,
// and asynchronous teardown overlapping another adoption.
struct mpv_handle {
    std::mutex mutex;
    std::condition_variable changed;
    std::deque<mpv_event> pending;
    mpv_event event {};
    bool wakePending = false;
    bool holdWaitEntry = false;
    bool holdDestroy = false;
    bool eventThreadExited = false;
    int waitCalls = 0;
    int timedWaits = 0;
    int wakeups = 0;
    int destroyed = 0;
    std::string command;
};

mpv_event *mpv_wait_event(mpv_handle *handle, double timeout)
{
    // Observe actual event-thread termination, including a shutdown event that
    // must exit the loop before teardown sets its stop flag.
    struct ThreadExit {
        mpv_handle *handle;
        ~ThreadExit()
        {
            std::lock_guard lock(handle->mutex);
            handle->eventThreadExited = true;
            handle->changed.notify_all();
        }
    };
    // Only the event thread waits without a limit.
    if (timeout < 0) {
        thread_local ThreadExit threadExit { handle };
    }
    std::unique_lock lock(handle->mutex);
    ++handle->waitCalls;
    if (timeout >= 0)
        ++handle->timedWaits;
    handle->changed.notify_all();
    handle->changed.wait(lock, [&] { return !handle->holdWaitEntry; });
    const auto ready = [&] { return handle->wakePending || !handle->pending.empty(); };
    if (timeout < 0)
        handle->changed.wait(lock, ready);
    else
        handle->changed.wait_for(lock, std::chrono::duration<double>(timeout), ready);
    handle->event = {};
    if (!handle->pending.empty()) {
        handle->event = handle->pending.front();
        handle->pending.pop_front();
    }
    handle->wakePending = false;
    return &handle->event;
}

void mpv_wakeup(mpv_handle *handle)
{
    std::lock_guard lock(handle->mutex);
    ++handle->wakeups;
    handle->wakePending = true;
    handle->changed.notify_all();
}

int mpv_command_async(mpv_handle *handle, uint64_t reply, const char **args)
{
    std::lock_guard lock(handle->mutex);
    handle->command = args[0];
    handle->pending.push_back({ MPV_EVENT_COMMAND_REPLY, 0, reply, nullptr });
    return 0;
}

char *mpv_get_property_string(mpv_handle *, const char *)
{
    return nullptr;
}

void mpv_free(void *) { }

int mpv_set_property_string(mpv_handle *, const char *, const char *)
{
    return 0;
}

int mpv_set_property_async(mpv_handle *, uint64_t, const char *, mpv_format, void *)
{
    return 0;
}

int mpv_hook_continue(mpv_handle *, uint64_t)
{
    return 0;
}

void mpv_terminate_destroy(mpv_handle *handle)
{
    std::unique_lock lock(handle->mutex);
    handle->changed.wait(lock, [&] { return !handle->holdDestroy; });
    ++handle->destroyed;
    handle->changed.notify_all();
}

namespace {

void require(bool condition, const char *message)
{
    if (!condition) {
        std::cerr << message << '\n';
        std::exit(EXIT_FAILURE);
    }
}

template <typename Predicate> void waitFor(mpv_handle& handle, Predicate predicate, const char *message)
{
    std::unique_lock lock(handle.mutex);
    require(handle.changed.wait_for(lock, 2s, predicate), message);
}

void enqueue(mpv_handle& handle, mpv_event_id event)
{
    std::lock_guard lock(handle.mutex);
    handle.pending.push_back({ event, 0, 0, nullptr });
    handle.changed.notify_all();
}

void idleWaitAndTeardown()
{
    mpv_handle handle;
    MpvLifecycle lifecycle;
    std::atomic_int events { 0 };
    require(!lifecycle.adopt(nullptr, {}), "no core must be rejected");
    require(lifecycle.adopt(MpvCore::own(&handle), [&](mpv_event *) { ++events; }), "adoption failed");
    require(!lifecycle.adopt(lifecycle.core(), {}), "an active lifecycle must reject a second adoption");
    waitFor(handle, [&] { return handle.waitCalls == 1; }, "event loop did not start");
    {
        std::unique_lock lock(handle.mutex);
        // The fake is blocked in its first wait under this mutex. Its requested
        // timeout proves the no-polling contract without an observation window.
        require(handle.waitCalls == 1, "an idle player waits until explicitly woken");
        require(handle.timedWaits == 0, "event loop must use an interruptible indefinite wait");
    }
    enqueue(handle, MPV_EVENT_CLIENT_MESSAGE);
    enqueue(handle, MPV_EVENT_PROPERTY_CHANGE);
    waitFor(handle, [&] { return handle.waitCalls >= 3; }, "queued events were not drained");
    require(events == 2, "real events must reach the handler exactly once");
    mpv_wakeup(&handle);
    waitFor(handle, [&] { return handle.waitCalls >= 4; }, "a spurious wakeup stalled the event loop");
    require(events == 2, "a wakeup without an event must not reach the handler");
    lifecycle.retire().wait();
    require(!lifecycle.handle() && handle.destroyed == 1, "synchronous teardown failed");
    require(events == 2, "shutdown wakeup must not dispatch a callback");
    require(!lifecycle.retire().valid(), "no core leaves nothing to wait for");
}

void wakeBeforeWait()
{
    mpv_handle handle;
    handle.holdWaitEntry = true;
    MpvLifecycle lifecycle;
    std::atomic_int events { 0 };
    require(lifecycle.adopt(MpvCore::own(&handle), [&](mpv_event *) { ++events; }), "adoption failed");
    waitFor(handle, [&] { return handle.waitCalls == 1; }, "event loop did not enter the wait");
    std::thread destroyer([&] { lifecycle.retire(); });
    waitFor(handle, [&] { return handle.wakeups == 1; }, "teardown did not wake the event loop");
    {
        std::lock_guard lock(handle.mutex);
        handle.holdWaitEntry = false;
        handle.changed.notify_all();
    }
    waitFor(handle, [&] { return handle.destroyed == 1; }, "a wakeup before the wait was lost");
    destroyer.join();
    require(events == 0, "a stopped loop must not dispatch the wakeup event");
}

void shutdownEventStopsItsOwnLoop()
{
    mpv_handle handle;
    std::atomic_int events { 0 };
    MpvLifecycle lifecycle;
    require(lifecycle.adopt(MpvCore::own(&handle),
                [&](mpv_event *event) {
                    require(event->event_id == MPV_EVENT_SHUTDOWN, "unexpected shutdown event");
                    std::lock_guard lock(handle.mutex);
                    ++events;
                    handle.changed.notify_all();
                }),
        "adoption failed");
    waitFor(handle, [&] { return handle.waitCalls == 1; }, "event loop did not start");
    enqueue(handle, MPV_EVENT_SHUTDOWN);
    waitFor(handle, [&] { return events == 1; }, "shutdown was not dispatched");
    waitFor(handle, [&] { return handle.eventThreadExited; }, "shutdown did not stop its own event thread");
    require(handle.waitCalls == 1, "shutdown must stop without consulting a later adoption's state");
    lifecycle.retire().wait();
    require(handle.destroyed == 1, "shutdown must still release its mpv core");
}

void asynchronousDestroyJoinsCallbacksThenAllowsReuse()
{
    mpv_handle oldHandle;
    mpv_handle newHandle;
    std::mutex callbackMutex;
    std::condition_variable callbackChanged;
    bool callbackStarted = false;
    bool releaseCallback = false;
    {
        MpvLifecycle lifecycle;
        require(lifecycle.adopt(MpvCore::own(&oldHandle),
                    [&](mpv_event *) {
                        std::unique_lock lock(callbackMutex);
                        callbackStarted = true;
                        callbackChanged.notify_all();
                        callbackChanged.wait(lock, [&] { return releaseCallback; });
                    }),
            "old adoption failed");
        enqueue(oldHandle, MPV_EVENT_CLIENT_MESSAGE);
        {
            std::unique_lock lock(callbackMutex);
            require(callbackChanged.wait_for(lock, 2s, [&] { return callbackStarted; }), "callback did not start");
        }
        std::thread destroyer([&] { lifecycle.retire(); });
        // Waking the old core happens after withdrawing the handle and before
        // joining the held callback, providing an explicit teardown barrier.
        waitFor(oldHandle, [&] { return oldHandle.wakeups >= 1; }, "teardown did not wake the event loop");
        require(!lifecycle.handle(), "async teardown must withdraw its handle");
        {
            std::lock_guard lock(callbackMutex);
            releaseCallback = true;
            callbackChanged.notify_all();
        }
        // The event thread's callbacks are joined before the core's
        // destruction is handed to a worker; retire returns with them.
        destroyer.join();
        require(!lifecycle.handle(), "async teardown kept its handle");
        require(lifecycle.adopt(MpvCore::own(&newHandle), {}), "reuse after joined async teardown");
        waitFor(newHandle, [&] { return newHandle.waitCalls == 1; }, "new event loop did not start");
        // The destructor joins the new event thread while the old core may
        // still be on its way out.
    }
    waitFor(newHandle, [&] { return newHandle.destroyed == 1; }, "destructor failed to release the new core");
    waitFor(oldHandle, [&] { return oldHandle.destroyed == 1; }, "old async teardown did not finish");
    require(oldHandle.waitCalls == 1, "old event loop resumed after lifecycle reuse");
}

void asynchronousDestroyReportsRetirement()
{
    mpv_handle handle;
    handle.holdDestroy = true;
    MpvLifecycle lifecycle;
    require(lifecycle.adopt(MpvCore::own(&handle), {}), "retirement adoption failed");
    waitFor(handle, [&] { return handle.waitCalls == 1; }, "retirement event loop did not start");
    // A stalled terminate_destroy stands in for a network core slow to exit.
    auto file = std::make_shared<int>(0);
    const std::weak_ptr<int> held = file;
    lifecycle.core()->keep(std::move(file));
    const std::shared_future<void> retirement = lifecycle.retire();
    require(retirement.valid() && !lifecycle.handle(), "async teardown withdraws the core and reports retirement");
    require(retirement.wait_for(50ms) == std::future_status::timeout,
        "retirement stays pending while terminate_destroy runs");
    require(!held.expired(), "what the core still reads is held while it is destroyed");
    {
        std::lock_guard lock(handle.mutex);
        handle.holdDestroy = false;
        handle.changed.notify_all();
    }
    require(retirement.wait_for(2s) == std::future_status::ready, "retirement resolves once the core is destroyed");
    require(held.expired(), "what the core read is let go with it");
    std::lock_guard lock(handle.mutex);
    require(handle.destroyed == 1, "the retired core is destroyed exactly once");
}

// Stands in for a renderer whose render context the core must not go before.
void rendererDestroysTheCoreItStillHolds()
{
    mpv_handle handle;
    handle.holdDestroy = true;
    MpvLifecycle lifecycle;
    auto renderer = MpvCore::own(&handle);
    require(lifecycle.adopt(renderer, {}), "shared adoption failed");
    require(lifecycle.retire().wait_for(2s) == std::future_status::ready,
        "a successor must not wait for a core its renderer keeps");
    require(!lifecycle.handle() && !lifecycle.core(), "teardown must withdraw a core its renderer keeps");
    require(handle.command == "stop", "a core its renderer keeps must not play on");
    require(MpvCore::threads().waitForDone(2000), "the unload worker releases the core");
    waitFor(handle, [&] { return renderer.use_count() == 1; }, "a core its renderer keeps must have no other owner");
    // mpv is slow to end here, and the renderer draws: it must not wait.
    renderer.reset();
    std::unique_lock lock(handle.mutex);
    require(handle.destroyed == 0, "the end of a core runs on a thread of its own");
    handle.holdDestroy = false;
    handle.changed.notify_all();
    lock.unlock();
    waitFor(handle, [&] { return handle.destroyed == 1; }, "the renderer must destroy the core it held last");
}

// ASan and TSan replace the allocator, so malloc_trim cannot reclaim their pages.
#if defined(__GLIBC__) && defined(__linux__) && !defined(__SANITIZE_ADDRESS__) && !defined(__SANITIZE_THREAD__)        \
    && !__has_feature(address_sanitizer) && !__has_feature(thread_sanitizer)
#define SPOOL_TEST_GLIBC_HEAP

// glibc still counts pages it has returned with madvise as free arena space.
// Count the pages the process actually keeps instead.
long privateDirtyKiB()
{
    std::ifstream rollup("/proc/self/smaps_rollup");
    std::string line;
    while (std::getline(rollup, line)) {
        if (line.starts_with("Private_Dirty:"))
            return std::stol(line.substr(line.find(':') + 1));
    }
    return -1;
}

void returnsFilmMemory(bool keepRenderer)
{
    const long before = privateDirtyKiB();
    if (before < 0)
        return; // No smaps_rollup on older kernels.

    mpv_handle handle;
    auto core = MpvCore::own(&handle);
    // Three short-lived decoders leave 48 MiB between live allocations.
    // Pin the ends of 512 KiB runs so even 64 KiB pages can be returned
    // without shrinking the arena at the top.
    std::vector<std::shared_ptr<int>> pins;
    for (int i = 0; i < 3; ++i) {
        std::thread([&] {
            for (int run = 0; run < 32; ++run) {
                for (int block = 0; block < 16; ++block)
                    core->keep(std::make_shared<std::array<char, 32 * 1024>>());
                pins.push_back(std::make_shared<int>());
            }
        }).join();
    }
    auto renderer = keepRenderer ? core : nullptr;
    MpvCore::retire(std::move(core), MpvCore::Retirement::TrimHeap);
    require(MpvCore::threads().waitForDone(60000), "film teardown finishes");
    const long after = privateDirtyKiB();
    require(after >= 0 && after < before + 16 * 1024, "the unloaded film returns its pages to the system");
    renderer.reset();
    require(MpvCore::threads().waitForDone(60000), "the renderer releases the core");
}

void rapidFilmsReuseArenas()
{
    if (privateDirtyKiB() < 0 || heapArenaLimitOverridden())
        return;

    // Keep the decoders alive together until each has allocated. Otherwise
    // even an uncapped allocator can reuse a single exited thread's arena.
    for (int film = 0; film < 12; ++film) {
        mpv_handle handle;
        auto core = MpvCore::own(&handle);
        std::array<std::shared_ptr<void>, 12> frames;
        std::latch ready(frames.size());
        std::vector<std::thread> decoders;
        for (auto& frame : frames) {
            decoders.emplace_back([&] {
                frame = std::make_shared<std::array<char, 32 * 1024>>();
                ready.arrive_and_wait();
            });
        }
        for (auto& decoder : decoders)
            decoder.join();
        for (auto& frame : frames)
            core->keep(std::move(frame));
        MpvCore::retire(std::move(core), MpvCore::Retirement::TrimHeap);
        require(MpvCore::threads().waitForDone(60000), "rapid film teardown finishes");
    }

    // glibc retains arenas after thread exit. Count them directly so the
    // assertion is independent of page sizes and background memory use.
    char *xml = nullptr;
    size_t length = 0;
    auto *stream = open_memstream(&xml, &length);
    require(stream && malloc_info(0, stream) == 0 && fclose(stream) == 0, "read allocator statistics");
    const std::string_view stats(xml, length);
    require(stats.find("<heap nr=\"0\"") != stats.npos && stats.find("<heap nr=\"4\"") == stats.npos,
        "rapid films use at most four arenas");
    std::free(xml);
}
#endif

} // namespace

int main()
{
    Spool::limitHeapArenas();
    idleWaitAndTeardown();
    wakeBeforeWait();
    shutdownEventStopsItsOwnLoop();
    asynchronousDestroyJoinsCallbacksThenAllowsReuse();
    asynchronousDestroyReportsRetirement();
    rendererDestroysTheCoreItStillHolds();
#if defined(SPOOL_TEST_GLIBC_HEAP)
    returnsFilmMemory(false);
    returnsFilmMemory(true);
    rapidFilmsReuseArenas();
#endif
    return EXIT_SUCCESS;
}

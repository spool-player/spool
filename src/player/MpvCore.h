#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

class QThreadPool;
struct mpv_handle;

namespace Spool {

// An mpv core, destroyed after the last of its owners lets go. The player is
// one. A renderer that has a render context on the core is another, because mpv
// aborts when a core goes before its render context.
class MpvCore final : public std::enable_shared_from_this<MpvCore> {
public:
    // Where cores are made and end. Only the application object waits for these
    // threads, before it goes. When one hangs for longer than this, the process
    // leaves at once, without destructors and with an exit code of its own.
    static constexpr int kQuitLimitMs = 10000;
    static constexpr int kHungExitCode = 86;
    // A core that has not unloaded its film by then is left behind: the next
    // film starts without waiting for it, and so does the app's end. One that
    // was only slow still finishes, and then counts no more.
    static constexpr int kUnloadLimitMs = 4000;
    static QThreadPool& threads();

    // No owner waits for the end of a core: mpv takes its time there, and the
    // last one may be a thread that draws.
    static std::shared_ptr<MpvCore> own(mpv_handle *handle);

    // Only a return to idle warrants the renderer grace period and a trim
    // here. On replacement the player waits until the next film is playing.
    enum class Retirement { SkipTrim, TrimHeap, Replace };

    // For the player, which has stopped reading the core's events. The core
    // unloads what it plays even while a renderer keeps it. The future is ready
    // once that is done, or once the core is gone. On the GUI thread.
    static std::shared_future<void> retire(std::shared_ptr<MpvCore> core, Retirement reason = Retirement::SkipTrim);

    // For the renderer: mpv frees a render context only once the core has let
    // go of it, however long that takes. Ready, and told, once it has.
    // A live core may need a new picture before it lets go of the old one.
    std::shared_future<void> releaseVideo(std::function<void()> lost, std::function<void()> released);

    MpvCore(const MpvCore&) = delete;
    MpvCore& operator=(const MpvCore&) = delete;

    mpv_handle *handle() const
    {
        return m_handle;
    }

    // Holds on to something mpv uses but does not own until the core is gone.
    void keep(std::shared_ptr<void> borrowed);

    // mpv stands still in a hook until somebody continues it: whoever held it,
    // or retire(). Continuing waits for the core, so it happens on a thread of its own.
    void holdHook(uint64_t id);
    void continueHook();

private:
    // Tells whoever waits, at the latest when the core is gone.
    class Unloaded final {
    public:
        ~Unloaded()
        {
            set();
        }
        void set()
        {
            std::function<void()> told;
            {
                const std::lock_guard lock(m_lock);
                if (std::exchange(m_set, true))
                    return;
                m_promise.set_value();
                told.swap(m_told);
            }
            if (told)
                told();
        }
        // One at a time: a core has one render context.
        void then(std::function<void()> told)
        {
            if (const std::lock_guard lock(m_lock); !m_set)
                return m_told.swap(told);
            told();
        }
        std::shared_future<void> future() const
        {
            return m_future;
        }

    private:
        std::promise<void> m_promise;
        const std::shared_future<void> m_future { m_promise.get_future().share() };
        std::mutex m_lock;
        bool m_set = false;
        std::function<void()> m_told;
    };

    explicit MpvCore(mpv_handle *handle);
    ~MpvCore();
    bool unloading();
    bool has(const char *name) const;

    mpv_handle *const m_handle;
    std::atomic<uint64_t> m_hook { 0 };
    std::atomic_bool m_retired { false };
    bool m_trimOnDestroy = false;
    bool m_stopSent = false;
    bool m_stopped = false;
    // The order matters: first mpv goes, then what it borrowed, then the word.
    Unloaded m_unloaded;
    std::vector<std::shared_ptr<void>> m_borrowed;
};

} // namespace Spool

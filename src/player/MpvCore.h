#pragma once

#include <atomic>
#include <cstdint>
#include <future>
#include <memory>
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
    static QThreadPool& threads();

    // No owner waits for the end of a core: mpv takes its time there, and the
    // last one may be a thread that draws.
    static std::shared_ptr<MpvCore> own(mpv_handle *handle);

    // For the player, which has stopped reading the core's events. The core
    // unloads what it plays even while a renderer keeps it. The future is ready
    // once that is done, or once the core is gone.
    static std::shared_future<void> retire(std::shared_ptr<MpvCore> core);

    MpvCore(const MpvCore&) = delete;
    MpvCore& operator=(const MpvCore&) = delete;

    mpv_handle *handle() const
    {
        return m_handle;
    }

    // Holds on to something mpv uses but does not own until the core is gone.
    void keep(std::shared_ptr<void> borrowed);

    // mpv stands still in a hook until somebody continues it: whoever held it,
    // or retire().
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
            if (!std::exchange(m_set, true))
                m_promise.set_value();
        }
        std::shared_future<void> future()
        {
            return m_promise.get_future().share();
        }

    private:
        std::promise<void> m_promise;
        bool m_set = false;
    };

    explicit MpvCore(mpv_handle *handle);
    ~MpvCore();
    bool unloading();

    mpv_handle *const m_handle;
    std::atomic<uint64_t> m_hook { 0 };
    bool m_stopSent = false;
    bool m_stopped = false;
    // The order matters: first mpv goes, then what it borrowed, then the word.
    Unloaded m_unloaded;
    std::vector<std::shared_ptr<void>> m_borrowed;
};

} // namespace Spool

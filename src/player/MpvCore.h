#pragma once

#include <memory>
#include <vector>

struct mpv_handle;

namespace Spool {

// An mpv core, destroyed when the last of its owners lets go. The player is
// one. A renderer that has a render context on the core is another, because mpv
// aborts when a core goes before its render context.
class MpvCore final {
public:
    explicit MpvCore(mpv_handle *handle);
    ~MpvCore();

    MpvCore(const MpvCore&) = delete;
    MpvCore& operator=(const MpvCore&) = delete;

    mpv_handle *handle() const
    {
        return m_handle;
    }

    // Holds on to something mpv uses but does not own until the core is gone.
    void keep(std::shared_ptr<void> borrowed);

    // For an owner whose thread must not wait for a core to finish.
    static void letGoOffThread(std::shared_ptr<MpvCore> core);

private:
    mpv_handle *const m_handle;
    std::vector<std::shared_ptr<void>> m_borrowed;
};

} // namespace Spool

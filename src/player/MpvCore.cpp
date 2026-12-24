#include "MpvCore.h"

extern "C" {
#include <mpv/client.h>
}

#include <QDebug>

#include <thread>
#include <utility>

namespace Spool {

MpvCore::MpvCore(mpv_handle *handle)
    : m_handle(handle)
{
}

MpvCore::~MpvCore()
{
    if (!m_handle)
        return;
    qInfo() << "player: calling mpv_terminate_destroy";
    mpv_terminate_destroy(m_handle);
    qInfo() << "player: mpv_terminate_destroy returned";
}

void MpvCore::keep(std::shared_ptr<void> borrowed)
{
    m_borrowed.push_back(std::move(borrowed));
}

void MpvCore::letGoOffThread(std::shared_ptr<MpvCore> core)
{
    std::thread([core = std::move(core)]() mutable { core.reset(); }).detach();
}

} // namespace Spool

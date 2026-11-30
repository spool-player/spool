#include "platform/PlatformApplicationServices.h"

#include "WindowsLocalMediaSession.h"
#include "platform/LocalPlaybackMediaSession.h"
#include "platform/NativeAppWindow.h"

#include <utility>

namespace Spool {

struct PlatformApplicationServices::PlatformData {
    NativeAppWindow& window;
    ApplicationHooks& hooks;
    std::unique_ptr<LocalPlaybackMediaSession> session;
};

PlatformApplicationServices::PlatformApplicationServices(
    QGuiApplication&, NativeAppWindow& window, ApplicationHooks& hooks, RouterController&)
    : m_platform(std::make_unique<PlatformData>(PlatformData { window, hooks, nullptr }))
{
}

PlatformApplicationServices::~PlatformApplicationServices() = default;

void PlatformApplicationServices::start()
{
    if (auto backend = createWindowsLocalMediaSession(m_platform->window.winId()))
        m_platform->session = std::make_unique<LocalPlaybackMediaSession>(m_platform->hooks, std::move(backend));
}

} // namespace Spool

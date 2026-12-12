#include "platform/PlatformApplicationServices.h"

#include "WindowsLocalMediaSession.h"
#include "platform/LocalPlaybackMediaSession.h"
#include "platform/NativeAppWindow.h"
#include "player/PlayerController.h"

#include <QTimer>
#include <mmdeviceapi.h>
#include <propsys.h>
#include <windows.h>
#include <wrl/client.h>

#include <initguid.h>
#include <propkeydef.h>

#include <functiondiscoverykeys_devpkey.h>

#include <utility>

namespace Spool {

struct PlatformApplicationServices::PlatformData {
    PlatformData(NativeAppWindow& window, ApplicationHooks& hooks)
        : window(window)
        , hooks(hooks)
    {
    }
    ~PlatformData()
    {
        session.reset();
        audioDevices.Reset();
        if (ownsComApartment)
            CoUninitialize();
    }

    NativeAppWindow& window;
    ApplicationHooks& hooks;
    std::unique_ptr<LocalPlaybackMediaSession> session;
    QTimer audioRouteTimer;
    Microsoft::WRL::ComPtr<IMMDeviceEnumerator> audioDevices;
    bool ownsComApartment = false;

    void updateAudioRoute()
    {
        Microsoft::WRL::ComPtr<IMMDevice> endpoint;
        LPWSTR endpointId = nullptr;
        if (FAILED(audioDevices->GetDefaultAudioEndpoint(eRender, eMultimedia, &endpoint))
            || FAILED(endpoint->GetId(&endpointId))) {
            hooks.player->setPlatformAudioRoute({}, {}, true);
            return;
        }
        QString id = QString::fromWCharArray(endpointId);
        CoTaskMemFree(endpointId);
        constexpr QLatin1StringView prefix("{0.0.0.00000000}.");
        if (id.startsWith(prefix))
            id.remove(0, prefix.size());
        QString name;
        Microsoft::WRL::ComPtr<IPropertyStore> properties;
        if (SUCCEEDED(endpoint->OpenPropertyStore(STGM_READ, &properties))) {
            PROPVARIANT description {};
            if (SUCCEEDED(properties->GetValue(PKEY_Device_FriendlyName, &description)) && description.vt == VT_LPWSTR)
                name = QString::fromWCharArray(description.pwszVal);
            PropVariantClear(&description);
        }
        hooks.player->setPlatformAudioRoute(QStringLiteral("wasapi/") + id, name, true);
    }
};

PlatformApplicationServices::PlatformApplicationServices(
    QGuiApplication&, NativeAppWindow& window, ApplicationHooks& hooks, RouterController&)
    : m_platform(std::make_unique<PlatformData>(window, hooks))
{
}

PlatformApplicationServices::~PlatformApplicationServices() = default;

void PlatformApplicationServices::start()
{
    if (auto backend = createWindowsLocalMediaSession(m_platform->window.winId()))
        m_platform->session = std::make_unique<LocalPlaybackMediaSession>(m_platform->hooks, std::move(backend));
    auto *platform = m_platform.get();
    platform->ownsComApartment = SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED));
    if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_INPROC_SERVER,
            IID_PPV_ARGS(platform->audioDevices.ReleaseAndGetAddressOf())))) {
        platform->updateAudioRoute();
        QObject::connect(&platform->audioRouteTimer, &QTimer::timeout, platform->hooks.player,
            [platform] { platform->updateAudioRoute(); });
        platform->audioRouteTimer.start(500);
    }
}

} // namespace Spool

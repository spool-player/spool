#include "platform/ScreenSaverInhibitor.h"

#include <QCoreApplication>
#include <QDebug>

#include <windows.h>

namespace Spool {
namespace {

    class WindowsScreenSaverBackend final : public ScreenSaverBackend {
    public:
        bool acquire() override
        {
            return apply(ES_CONTINUOUS | ES_DISPLAY_REQUIRED | ES_SYSTEM_REQUIRED);
        }

        bool release() override
        {
            return apply(ES_CONTINUOUS);
        }

    private:
        static bool apply(EXECUTION_STATE state)
        {
            if (SetThreadExecutionState(state) != 0)
                return true;
            qWarning() << "screensaver: SetThreadExecutionState failed";
            return false;
        }
    };

} // namespace

std::unique_ptr<ScreenSaverBackend> createPlatformScreenSaverBackend()
{
    return std::make_unique<WindowsScreenSaverBackend>();
}

PowerSupply powerSupply()
{
    SYSTEM_POWER_STATUS status {};
    if (!GetSystemPowerStatus(&status))
        return PowerSupply::Unknown;
    if (status.ACLineStatus == 1)
        return PowerSupply::Mains;
    if (status.BatteryFlag == 128)
        return PowerSupply::NoBattery;
    return status.ACLineStatus == 0 ? PowerSupply::Battery : PowerSupply::Unknown;
}

std::unique_ptr<QObject> preventDownloadSleep()
{
    // A separate handle cannot cancel playback's thread execution state.
    REASON_CONTEXT reason {};
    reason.Version = POWER_REQUEST_CONTEXT_VERSION;
    reason.Flags = POWER_REQUEST_CONTEXT_SIMPLE_STRING;
    auto text = QCoreApplication::translate("Downloads", "Downloading media").toStdWString();
    reason.Reason.SimpleReasonString = text.data();
    HANDLE request = PowerCreateRequest(&reason);
    if (request == INVALID_HANDLE_VALUE)
        return {};
    if (!PowerSetRequest(request, PowerRequestSystemRequired)) {
        CloseHandle(request);
        return {};
    }
    auto lease = std::make_unique<QObject>();
    QObject::connect(lease.get(), &QObject::destroyed, [request] {
        PowerClearRequest(request, PowerRequestSystemRequired);
        CloseHandle(request);
    });
    return lease;
}

} // namespace Spool

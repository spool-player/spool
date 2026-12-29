#include "platform/ScreenSaverInhibitor.h"

#include <QCoreApplication>
#include <QDebug>

#include <IOKit/ps/IOPSKeys.h>
#include <IOKit/ps/IOPowerSources.h>
#include <IOKit/pwr_mgt/IOPMLib.h>

namespace Spool {
namespace {

    class MacOSScreenSaverBackend final : public ScreenSaverBackend {
    public:
        bool acquire() override
        {
            const IOReturn result = IOPMAssertionCreateWithName(kIOPMAssertionTypePreventUserIdleDisplaySleep,
                kIOPMAssertionLevelOn, CFSTR("Spool media playback"), &m_assertion);
            if (result == kIOReturnSuccess)
                return true;
            qWarning() << "screensaver: macOS idle assertion failed" << result;
            return false;
        }

        bool release() override
        {
            if (m_assertion == kIOPMNullAssertionID)
                return true;
            const IOReturn result = IOPMAssertionRelease(m_assertion);
            if (result != kIOReturnSuccess) {
                qWarning() << "screensaver: macOS idle assertion release failed" << result;
                return false;
            }
            m_assertion = kIOPMNullAssertionID;
            return true;
        }

    private:
        IOPMAssertionID m_assertion = kIOPMNullAssertionID;
    };

} // namespace

std::unique_ptr<ScreenSaverBackend> createPlatformScreenSaverBackend()
{
    return std::make_unique<MacOSScreenSaverBackend>();
}

PowerSupply powerSupply()
{
    const auto info = IOPSCopyPowerSourcesInfo();
    if (!info)
        return PowerSupply::Unknown;
    const auto source = IOPSGetProvidingPowerSourceType(info);
    const bool mains = source && CFEqual(source, CFSTR(kIOPSACPowerValue));
    CFRelease(info);
    return mains ? PowerSupply::Mains : PowerSupply::Unknown;
}

std::unique_ptr<QObject> preventDownloadSleep()
{
    IOPMAssertionID assertion = kIOPMNullAssertionID;
    const auto reason = QCoreApplication::translate("Downloads", "Downloading media").toCFString();
    const auto result = IOPMAssertionCreateWithName(
        kIOPMAssertionTypePreventUserIdleSystemSleep, kIOPMAssertionLevelOn, reason, &assertion);
    CFRelease(reason);
    if (result != kIOReturnSuccess)
        return {};
    auto lease = std::make_unique<QObject>();
    QObject::connect(lease.get(), &QObject::destroyed, [assertion] { IOPMAssertionRelease(assertion); });
    return lease;
}

} // namespace Spool

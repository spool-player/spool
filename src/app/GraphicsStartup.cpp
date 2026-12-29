#include "GraphicsStartup.h"

#include "platform/NativeAppWindow.h"
#include "platform/PlatformDisplayOutput.h"
#include "platform/PlatformStartup.h"
#include "player/RenderTargetProfile.h"
#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID) && !defined(SPOOL_WEBOS)
#include "platform/linux/WaylandColorInfo.h"
#if QT_CONFIG(vulkan)
#include <QCryptographicHash>
#include <QDeadlineTimer>
#include <QDir>
#include <QLibrary>
#include <QProcessEnvironment>
#include <QSaveFile>
#include <QStandardPaths>
#include <fcntl.h>
#include <poll.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>
#include <vulkan/vulkan.h>
#ifndef SPOOL_VULKAN_LOADER
#define SPOOL_VULKAN_LOADER "libvulkan.so.1"
#endif
#endif
#endif

#include <QDebug>
#include <QGuiApplication>
#include <QMetaObject>
#include <QQuickWindow>
#include <QSurfaceFormat>

namespace Spool {

#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID) && !defined(SPOOL_WEBOS) && QT_CONFIG(vulkan)
namespace {
    bool enumerateDevices()
    {
        QLibrary loader(qEnvironmentVariable("QT_VULKAN_LIB", QStringLiteral(SPOOL_VULKAN_LOADER)));
        const auto create = reinterpret_cast<PFN_vkCreateInstance>(loader.resolve("vkCreateInstance"));
        const auto enumerate
            = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(loader.resolve("vkEnumeratePhysicalDevices"));
        VkInstanceCreateInfo info {};
        info.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
        VkInstance instance {};
        uint32_t count = 0;
        const auto properties
            = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(loader.resolve("vkGetPhysicalDeviceProperties"));
        if (!create || !enumerate || !properties || create(&info, nullptr, &instance) != VK_SUCCESS
            || enumerate(instance, &count, nullptr) != VK_SUCCESS || !count)
            return false;
        std::vector<VkPhysicalDevice> devices(count);
        if (enumerate(instance, &count, devices.data()) != VK_SUCCESS)
            return false;
        for (uint32_t i = 0; i < count; ++i) {
            VkPhysicalDeviceProperties device {};
            properties(devices[i], &device);
            if (device.deviceType != VK_PHYSICAL_DEVICE_TYPE_CPU)
                return true;
        }
        return false;
    }

    enum class Probe { Failed, Available, Timeout };

    // Before Qt starts threads, isolate driver initialization in a short-lived
    // child. A driver can crash or deadlock even while listing its adapters.
    Probe probeVulkanDevice()
    {
        int ends[2];
        if (pipe2(ends, O_CLOEXEC) != 0)
            return Probe::Failed;
        // A launcher may ignore SIGCHLD, which discards the exit status.
        struct sigaction previous {}, action {};
        action.sa_handler = SIG_DFL;
        sigemptyset(&action.sa_mask);
        sigaction(SIGCHLD, &action, &previous);
        const pid_t child = fork();
        if (child == 0) {
            prctl(PR_SET_DUMPABLE, 0);
            close(ends[0]);
            _exit(enumerateDevices() ? 0 : 1);
        }
        close(ends[1]);
        pollfd done { ends[0], POLLIN, 0 };
        int result = -1;
        int status = 0;
        if (child > 0) {
            QDeadlineTimer deadline(10'000);
            do {
                result = poll(&done, 1, int(deadline.remainingTime()));
            } while (result < 0 && errno == EINTR);
            if (result <= 0)
                kill(child, SIGKILL);
            while (waitpid(child, &status, 0) < 0) {
                if (errno != EINTR) {
                    result = -1;
                    break;
                }
            }
        }
        close(ends[0]);
        sigaction(SIGCHLD, &previous, nullptr);
        if (result == 0)
            return Probe::Timeout;
        return result > 0 && WIFEXITED(status) && WEXITSTATUS(status) == 0 ? Probe::Available : Probe::Failed;
    }

    // Driver initialization can take over 100 ms. Remember success and timeout,
    // only for this login, and always probe explicit loader/driver overrides.
    QByteArray driverState()
    {
        if (qEnvironmentVariableIsEmpty("XDG_RUNTIME_DIR") || qEnvironmentVariableIsSet("QT_VULKAN_LIB")
            || qEnvironmentVariableIsSet("LD_PRELOAD"))
            return {};
        const auto env = QProcessEnvironment::systemEnvironment();
        for (const auto& name : env.keys())
            if (name.startsWith(QLatin1String("VK_")))
                return {};

        QByteArray state;
        for (const char *name : { "LD_LIBRARY_PATH", "DRI_PRIME", "XDG_DATA_DIRS", "XDG_CONFIG_DIRS" })
            state += qgetenv(name) + '\0';
        // Package updates, NixOS switches, hotplug and device access changes.
        QStringList paths { QStringLiteral("/etc/ld.so.cache"), QStringLiteral("/run/opengl-driver"),
            QStringLiteral("/dev/nvidiactl"), QStringLiteral("/dev/dri") };
        for (const auto& node : QDir(QStringLiteral("/dev/dri")).entryInfoList(QDir::System))
            paths.append(node.absoluteFilePath());
        for (auto location : { QStandardPaths::GenericDataLocation, QStandardPaths::GenericConfigLocation }) {
            for (const auto& root : QStandardPaths::standardLocations(location)) {
                const QDir dir(root + QStringLiteral("/vulkan/icd.d"));
                paths.append(dir.absolutePath());
                for (const auto& file : dir.entryInfoList(QDir::Files))
                    paths.append(file.absoluteFilePath());
            }
        }
        for (const auto& path : paths) {
            struct stat info {};
            if (stat(QFile::encodeName(path).constData(), &info) == 0) {
                state += path.toUtf8() + '\0';
                state += QByteArray::number(qulonglong(info.st_ino)) + ':';
                state += QByteArray::number(qlonglong(info.st_ctim.tv_sec)) + ':';
                state += QByteArray::number(qlonglong(info.st_ctim.tv_nsec)) + '\n';
            }
        }
        return QCryptographicHash::hash(state, QCryptographicHash::Sha256);
    }

    bool hasVulkanDevice()
    {
        const auto state = driverState();
        if (state.isEmpty())
            return probeVulkanDevice() == Probe::Available;
        const auto runtime = QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation);
        if (runtime.isEmpty())
            return probeVulkanDevice() == Probe::Available;
        QFile marker(runtime + QStringLiteral("/spool-vulkan"));
        if (marker.open(QIODevice::ReadOnly)) {
            const auto saved = marker.read(state.size() + 2);
            if (saved == state + '1')
                return true;
            if (saved == state + '0')
                return false;
            marker.close();
        }
        const auto result = probeVulkanDevice();
        if (result == Probe::Failed)
            return false;
        const auto record = state + (result == Probe::Available ? '1' : '0');
        QSaveFile save(marker.fileName());
        if (save.open(QIODevice::WriteOnly) && save.write(record) == record.size())
            save.commit();
        return result == Probe::Available;
    }
}
#endif

QSGRendererInterface::GraphicsApi GraphicsStartup::configureBeforeApplication(bool launchTest)
{
    // Keep Qt and mpv on the same API. OpenGL remains the explicit SDR
    // compatibility path; Linux and macOS use Vulkan for HDR-capable rendering.
#if defined(Q_OS_WIN)
    auto graphicsApi = QSGRendererInterface::Direct3D11;
#elif defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID) && !defined(SPOOL_WEBOS) && QT_CONFIG(vulkan)
    auto graphicsApi = QSGRendererInterface::Vulkan;
#elif defined(Q_OS_MACOS) && QT_CONFIG(vulkan)
    auto graphicsApi = QSGRendererInterface::Vulkan;
#else
    auto graphicsApi = QSGRendererInterface::OpenGL;
#endif

    // The persisted Auto choice keeps the platform default. A developer's
    // environment override wins, including when inherited by a self-restart.
    QByteArray requestedApi = qgetenv("SPOOL_RENDER_API").toLower();
    if (!requestedApi.isEmpty()) {
        qInfo("startup: SPOOL_RENDER_API=%s overrides the graphics backend setting", requestedApi.constData());
    } else {
        const auto stored = RenderTargetPolicy::startupGraphicsApi();
        if (stored != RenderTargetPolicy::GraphicsApiPreference::Automatic) {
            requestedApi = RenderTargetPolicy::graphicsApiName(stored);
            qInfo("startup: graphics backend setting asks for %s", requestedApi.constData());
        }
    }
#if defined(SPOOL_APPLE_MOBILE)
    // The UIKit simulator/device is a real native surface. Its smoke must
    // exercise the GLES scene graph used by the embedded mpv framebuffer.
    const bool softwareLaunchTest = false;
    Q_UNUSED(launchTest);
#else
    const bool softwareLaunchTest = launchTest;
#endif
    if (softwareLaunchTest) {
        // Headless launch tests cannot assume any graphics adapter exists.
        graphicsApi = QSGRendererInterface::Software;
    } else if (requestedApi == "opengl") {
        graphicsApi = QSGRendererInterface::OpenGL;
    } else if (requestedApi == "d3d11" || requestedApi == "direct3d11") {
#if defined(Q_OS_WIN)
        graphicsApi = QSGRendererInterface::Direct3D11;
#else
        qInfo("startup: SPOOL_RENDER_API asked for Direct3D 11, which only Windows has");
#endif
    } else if (requestedApi == "vulkan") {
#if QT_CONFIG(vulkan)
        graphicsApi = QSGRendererInterface::Vulkan;
#else
        qInfo("startup: SPOOL_RENDER_API asked for Vulkan, which this build has no support for");
#endif
    }
#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID) && !defined(SPOOL_WEBOS) && QT_CONFIG(vulkan)
    if (graphicsApi == QSGRendererInterface::Vulkan && requestedApi != "vulkan" && !hasVulkanDevice())
        graphicsApi = QSGRendererInterface::OpenGL;
#endif
#if defined(Q_OS_MACOS)
    if (graphicsApi == QSGRendererInterface::Vulkan) {
        // QTBUG-149443: MoltenVK must present through a plain CAMetalLayer.
        qputenv("QT_MTL_NO_TRANSACTION", QByteArrayLiteral("1"));
    }
#endif
#if defined(SPOOL_APPLE_MOBILE)
    graphicsApi = QSGRendererInterface::OpenGL;
#endif
    QQuickWindow::setGraphicsApi(graphicsApi);
    qInfo("startup: scene graph on %s",
        graphicsApi == QSGRendererInterface::Vulkan           ? "Vulkan"
            : graphicsApi == QSGRendererInterface::Direct3D11 ? "Direct3D 11"
            : graphicsApi == QSGRendererInterface::Software   ? "software"
                                                              : "OpenGL");
    QSurfaceFormat::setDefaultFormat(platformSurfaceFormat());
    return graphicsApi;
}

QByteArray GraphicsStartup::prepareBeforeWindow(QSGRendererInterface::GraphicsApi graphicsApi, bool launchTest)
{
    bool automaticHdr = false;
    bool allowHdrRequest = !launchTest
        && (graphicsApi == QSGRendererInterface::Vulkan || graphicsApi == QSGRendererInterface::Direct3D11);
#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID) && !defined(SPOOL_WEBOS)
    allowHdrRequest = allowHdrRequest && QGuiApplication::platformName().startsWith(QLatin1String("wayland"));
    automaticHdr = allowHdrRequest;
#elif defined(Q_OS_WIN)
    // Check Windows' current desktop HDR mode before asking Qt for FP16.
    // Backend support alone also exists on SDR desktops.
    automaticHdr = allowHdrRequest;
#endif
    const bool desktopHdr
        = allowHdrRequest && PlatformDisplayOutput::desktopHdrEnabled(QGuiApplication::primaryScreen());
    const QByteArray hdrRequest
        = allowHdrRequest ? RenderTargetPolicy::startupSwapChainRequest(desktopHdr, automaticHdr) : QByteArray();
#if !defined(Q_OS_ANDROID) && !defined(SPOOL_WEBOS)
    if (!hdrRequest.isEmpty()) {
        qputenv("QSG_RHI_HDR", hdrRequest);
        qInfo("startup: set QSG_RHI_HDR=%s in environment", hdrRequest.constData());
    } else {
        qunsetenv("QSG_RHI_HDR");
    }
#endif
    return hdrRequest;
}

void GraphicsStartup::attachToWindow(NativeAppWindow& window, const QByteArray& hdrRequest)
{
    new GraphicsStartup(window, hdrRequest);
}

GraphicsStartup::GraphicsStartup(NativeAppWindow& window, const QByteArray& hdrRequest)
    : QObject(&window)
    , m_window(window)
{
#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID) && !defined(SPOOL_WEBOS)
    m_waylandHdrSurface = std::make_unique<WaylandHdrSurface>(&window);
#endif
    window.setProperty("_qt_sg_hdr_format", hdrRequest);
    qInfo("startup: output request=%s qpa=%s", hdrRequest.isEmpty() ? "SDR" : hdrRequest.constData(),
        qPrintable(QGuiApplication::platformName()));
#if !defined(Q_OS_ANDROID) && !defined(SPOOL_WEBOS)
    // QQuickWindow stops its scene graph before destroying its QObject children.
    // Direct callbacks therefore retain a live owner through render shutdown;
    // queued GUI updates are cancelled automatically when the owner dies.
    connect(
        &window, &QQuickWindow::sceneGraphInitialized, this, [this] { m_outputSnapshotPending = true; },
        Qt::DirectConnection);
    connect(&window, &QQuickWindow::beforeSynchronizing, this, &GraphicsStartup::probeSwapchain, Qt::DirectConnection);
#endif
}

GraphicsStartup::~GraphicsStartup() = default;

void GraphicsStartup::probeSwapchain()
{
#if !defined(Q_OS_ANDROID) && !defined(SPOOL_WEBOS)
    // QRhi access stays on the render thread. Retry until the swapchain exists,
    // then snapshot once per scene graph, not on every frame. Output-change
    // subscriptions are deliberately separate from this startup observation.
    if (!m_outputSnapshotPending)
        return;
    auto display = PlatformDisplayOutput::probe(&m_window);
    if (!display.surfaceReady)
        return;
    m_outputSnapshotPending = false;
    QMetaObject::invokeMethod(
        this,
        [this, display]() mutable {
            // Native display queries, Wayland protocol ownership and QML
            // notifications belong to the GUI thread, never the render thread.
            PlatformDisplayOutput::updateDisplayLuminance(display, &m_window);
            bool scrgb = display.desktopHdrEnabled && display.hdrAvailable
                && display.preferredFormat == RenderTargetProfile::Format::ExtendedSrgbLinear;
#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID) && !defined(SPOOL_WEBOS)
            if (!m_waylandHdrSurface->setEnabled(scrgb && display.needsWaylandDescription))
                scrgb = false;
#endif
            const qreal peak = display.luminanceMeasured ? display.maxLuminanceNits : 0.0;
            m_window.setHdrOutput(scrgb, display.sdrWhiteNits, peak);
            qInfo("output: swapchain=%s supported=%d sdrWhite=%.1f peak=%.1f luminanceReported=%s",
                scrgb ? "scRGB" : "SDR", static_cast<int>(display.supportedFormat), double(display.sdrWhiteNits),
                double(peak), display.luminanceMeasured ? "yes" : "no");
        },
        Qt::QueuedConnection);
#endif
}

} // namespace Spool

#include "player/AndroidZeroCopyPolicy.h"

#include "TestMain.h"
#include "TestRequire.h"

#include <initializer_list>

namespace {

using Policy = Spool::AndroidZeroCopyPolicy;
using enum Policy::Color;
using enum Policy::Path;
using enum Policy::Reason;
using SpoolTests::require;

constexpr Policy::StreamTraits sdr { .color = Sdr, .bitDepth = 8 };
constexpr Policy::StreamTraits hdr10 { .color = Hdr10, .bitDepth = 10 };
constexpr Policy::StreamTraits fel {
    .color = DolbyVisionProfile7Fel,
    .bitDepth = 10,
    .enhancementLayer = Policy::EnhancementLayer::SingleTrack,
};

constexpr Policy::SurfaceCapabilities verifiedSurface {
    .bitDepth = 10,
    .colorOutputValidated = true,
    .rotationSupported = true,
    .cropSupported = true,
};

constexpr Policy::DeviceCapabilities verifiedDevice {
    .gles = {
        .mediaCodecSupported = true,
        .imageReaderAvailable = true,
        .eglAndroidImageNativeBuffer = true,
        .externalSamplerSupported = true,
        .hardwareBufferImport = Policy::BufferImport::Verified,
        .importedBitDepth = 10,
        .surface = verifiedSurface,
    },
    .direct = { .mediaCodecSurfaceSupported = true, .surface = verifiedSurface },
    .fel = { .plHaveDovi = true, .doviSplit = true, .originalYuvSamples = true, .hardwareValidated = true },
};

constexpr Policy::Preferences enhanced;
constexpr Policy::Preferences direct { .output = Policy::Output::Direct };
constexpr Policy::Preferences enabledFel { .allowDolbyVisionFel = true };

void expect(Policy::Decision decision, Policy::Reason reason, Policy::Path path = SoftwareOrCopyback, bool fel = false)
{
    if (decision.reason != reason || decision.path != path || decision.enableDolbyVisionFel != fel) {
        std::cerr << "expected " << Policy::reasonCode(reason) << " (path " << int(path) << ", FEL " << fel << "), got "
                  << Policy::reasonCode(decision.reason) << " (path " << int(decision.path) << ", FEL "
                  << decision.enableDolbyVisionFel << ")\n";
        require(false, "zero-copy decision differs from expectation");
    }
}

void checkGlesImport()
{
    auto sdrOnly = verifiedDevice;
    sdrOnly.gles.importedBitDepth = 8;
    sdrOnly.gles.surface.bitDepth = 8;
    expect(Policy::choose(sdr, sdrOnly, enhanced), VerifiedGlesImport, GlesZeroCopy);
    expect(Policy::choose(hdr10, sdrOnly, enhanced), InsufficientImportBitDepth);
    expect(Policy::choose({ .color = Sdr, .bitDepth = 10 }, sdrOnly, enhanced), InsufficientImportBitDepth);

    auto directOnly = verifiedDevice;
    directOnly.gles = {};
    expect(Policy::choose(sdr, directOnly, enhanced), MediaCodecUnsupported);
    expect(Policy::choose(sdr, verifiedDevice, { .allowGlesZeroCopy = false }), GlesZeroCopyDisabled);

    struct Gate {
        bool Policy::GlesCapabilities::*capability;
        Policy::Reason reason;
    };
    constexpr Gate gates[] = {
        { &Policy::GlesCapabilities::mediaCodecSupported, MediaCodecUnsupported },
        { &Policy::GlesCapabilities::imageReaderAvailable, ImageReaderUnavailable },
        { &Policy::GlesCapabilities::eglAndroidImageNativeBuffer, EglNativeBufferMissing },
        { &Policy::GlesCapabilities::externalSamplerSupported, ExternalSamplerUnsupported },
    };
    for (const auto& [capability, reason] : gates) {
        auto device = verifiedDevice;
        device.gles.*capability = false;
        expect(Policy::choose(sdr, device, enhanced), reason);
    }

    auto device = verifiedDevice;
    device.gles.hardwareBufferImport = Policy::BufferImport::Unverified;
    expect(Policy::choose(sdr, device, enhanced), HardwareBufferImportUnverified);
    device.gles.hardwareBufferImport = Policy::BufferImport::Failed;
    expect(Policy::choose(sdr, device, enhanced), HardwareBufferImportFailed);
    require(Policy::reasonCode(HardwareBufferImportUnverified) == "hardware-buffer-import-unverified"
            && Policy::reasonCode(HardwareBufferImportFailed) == "hardware-buffer-import-failed",
        "unprobed and failed actual imports need distinct diagnostic codes");
}

void checkFormatsAndSurfaces()
{
    for (const auto preferences : { enhanced, direct }) {
        const bool useDirect = preferences.output == Policy::Output::Direct;
        const auto path = useDirect ? DirectMediaCodec : GlesZeroCopy;
        const auto reason = useDirect ? VerifiedDirectSurface : VerifiedGlesImport;
        auto device = verifiedDevice;
        auto& surface = useDirect ? device.direct.surface : device.gles.surface;

        expect(Policy::choose({}, device, preferences), UnknownStreamFormat);
        expect(Policy::choose({ .color = Unknown, .bitDepth = 10 }, device, preferences), UnknownStreamFormat);
        expect(Policy::choose({ .color = Sdr, .bitDepth = 0 }, device, preferences), UnknownStreamFormat);
        expect(Policy::choose({ .color = Hlg, .bitDepth = 8 }, device, preferences), UnknownStreamFormat);

        for (const auto color : { Hdr10, Hlg, DolbyVisionProfile5, DolbyVisionProfile7Mel, DolbyVisionProfile8 }) {
            const Policy::StreamTraits stream { .color = color, .bitDepth = 10 };
            expect(Policy::choose(stream, device, preferences), reason, path);
            surface.bitDepth = 8;
            expect(Policy::choose(stream, device, preferences), InsufficientSurfaceBitDepth);
            surface.bitDepth = 10;
            surface.colorOutputValidated = false;
            expect(Policy::choose(stream, device, preferences), ColorOutputUnverified);
            surface.colorOutputValidated = true;
        }

        const Policy::StreamTraits transformed {
            .color = Sdr, .bitDepth = 8, .requiresRotation = true, .requiresCrop = true
        };
        expect(Policy::choose(transformed, device, preferences), reason, path);
        surface.rotationSupported = false;
        expect(Policy::choose(transformed, device, preferences), RotationUnsupported);
        surface.rotationSupported = true;
        surface.cropSupported = false;
        expect(Policy::choose(transformed, device, preferences), CropUnsupported);
        surface.rotationSupported = false;
        expect(Policy::choose(sdr, device, preferences), reason, path);
        surface.bitDepth = 0;
        expect(Policy::choose(sdr, device, preferences), InsufficientSurfaceBitDepth);
    }

    // Preserving the source precision on import is separate from the validated display target.
    const Policy::StreamTraits highPrecision { .color = Hdr10, .bitDepth = 12 };
    expect(Policy::choose(highPrecision, verifiedDevice, enhanced), InsufficientImportBitDepth);
    auto device = verifiedDevice;
    device.gles.importedBitDepth = 12;
    expect(Policy::choose(highPrecision, device, enhanced), VerifiedGlesImport, GlesZeroCopy);
}

void checkFel()
{
    expect(Policy::choose(fel, verifiedDevice, enhanced), FelOptInRequired);
    expect(Policy::choose(fel, verifiedDevice, enabledFel), VerifiedGlesImport, GlesZeroCopy, true);
    expect(Policy::choose(hdr10, verifiedDevice, enabledFel), VerifiedGlesImport, GlesZeroCopy);

    auto stream = fel;
    stream.enhancementLayer = Policy::EnhancementLayer::Unknown;
    expect(Policy::choose(stream, verifiedDevice, enabledFel), FelLayerLayoutUnknown);

    auto device = verifiedDevice;
    device.fel.plHaveDovi = false;
    expect(Policy::choose(fel, device, enabledFel), FelShadersUnavailable);
    device = verifiedDevice;
    device.fel.doviSplit = false;
    expect(Policy::choose(fel, device, enabledFel), FelSplitterUnavailable);
    stream.enhancementLayer = Policy::EnhancementLayer::SeparateTrack;
    expect(Policy::choose(stream, device, enabledFel), VerifiedGlesImport, GlesZeroCopy, true);
    device.fel.originalYuvSamples = false;
    expect(Policy::choose(stream, device, enabledFel), FelOriginalYuvUnavailable);
    device.fel.originalYuvSamples = true;
    device.fel.hardwareValidated = false;
    expect(Policy::choose(stream, device, enabledFel), FelHardwareUnverified);

    device = verifiedDevice;
    device.gles.hardwareBufferImport = Policy::BufferImport::Failed;
    expect(Policy::choose(fel, device, enabledFel), HardwareBufferImportFailed);
    device = verifiedDevice;
    device.gles.surface.colorOutputValidated = false;
    expect(Policy::choose(fel, device, enabledFel), ColorOutputUnverified);
}

void checkDirect()
{
    auto device = verifiedDevice;
    device.gles = {};
    device.fel = {};
    expect(Policy::choose(fel, device, { .output = Policy::Output::Direct, .allowGlesZeroCopy = false }),
        VerifiedDirectSurface, DirectMediaCodec);
    expect(Policy::choose(fel, verifiedDevice, { .output = Policy::Output::Direct, .allowDolbyVisionFel = true }),
        VerifiedDirectSurface, DirectMediaCodec);

    device = verifiedDevice;
    device.direct.mediaCodecSurfaceSupported = false;
    expect(Policy::choose(sdr, device, direct), DirectSurfaceUnsupported);
}

} // namespace

SPOOL_TEST_MAIN("android-zero-copy-policy")
{
    checkGlesImport();
    checkFormatsAndSurfaces();
    checkFel();
    checkDirect();
    return 0;
}

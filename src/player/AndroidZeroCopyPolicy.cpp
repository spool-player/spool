#include "AndroidZeroCopyPolicy.h"

#include <optional>

namespace Spool {
namespace {

    using Policy = AndroidZeroCopyPolicy;
    using Reason = Policy::Reason;

    std::optional<Reason> surfaceFailure(const Policy::StreamTraits& stream, const Policy::SurfaceCapabilities& surface)
    {
        // The display transform can quantize high-precision samples to a validated
        // 10-bit target; the GLES import itself must keep the full source precision.
        const int requiredBitDepth = stream.bitDepth > 8 ? 10 : 8;
        if (surface.bitDepth < requiredBitDepth)
            return Reason::InsufficientSurfaceBitDepth;
        if (!surface.colorOutputValidated)
            return Reason::ColorOutputUnverified;
        if (stream.requiresRotation && !surface.rotationSupported)
            return Reason::RotationUnsupported;
        if (stream.requiresCrop && !surface.cropSupported)
            return Reason::CropUnsupported;
        return std::nullopt;
    }

    std::optional<Reason> felFailure(
        const Policy::StreamTraits& stream, const Policy::FelCapabilities& fel, const Policy::Preferences& preferences)
    {
        if (!preferences.allowDolbyVisionFel)
            return Reason::FelOptInRequired;
        if (stream.enhancementLayer == Policy::EnhancementLayer::Unknown)
            return Reason::FelLayerLayoutUnknown;
        if (!fel.plHaveDovi)
            return Reason::FelShadersUnavailable;
        if (stream.enhancementLayer == Policy::EnhancementLayer::SingleTrack && !fel.doviSplit)
            return Reason::FelSplitterUnavailable;
        if (!fel.originalYuvSamples)
            return Reason::FelOriginalYuvUnavailable;
        if (!fel.hardwareValidated)
            return Reason::FelHardwareUnverified;
        return std::nullopt;
    }

} // namespace

AndroidZeroCopyPolicy::Decision AndroidZeroCopyPolicy::choose(
    const StreamTraits& stream, const DeviceCapabilities& device, const Preferences& preferences)
{
    constexpr auto fallback = Path::SoftwareOrCopyback;
    const int minimumBitDepth = stream.color == Color::Sdr ? 8 : 10;
    if (stream.color == Color::Unknown || stream.bitDepth < minimumBitDepth)
        return { fallback, Reason::UnknownStreamFormat };

    if (preferences.output == Output::Direct) {
        if (!device.direct.mediaCodecSurfaceSupported)
            return { fallback, Reason::DirectSurfaceUnsupported };
        if (const auto failure = surfaceFailure(stream, device.direct.surface))
            return { fallback, *failure };
        // A vendor surface may handle Dolby Vision natively, but it never
        // enables Spool's libplacebo FEL reconstruction.
        return { Path::DirectMediaCodec, Reason::VerifiedDirectSurface };
    }

    if (!preferences.allowGlesZeroCopy)
        return { fallback, Reason::GlesZeroCopyDisabled };

    const bool isFel = stream.color == Color::DolbyVisionProfile7Fel;
    if (isFel) {
        if (const auto failure = felFailure(stream, device.fel, preferences))
            return { fallback, *failure };
    }

    const auto& gles = device.gles;
    if (!gles.mediaCodecSupported)
        return { fallback, Reason::MediaCodecUnsupported };
    if (!gles.imageReaderAvailable)
        return { fallback, Reason::ImageReaderUnavailable };
    if (!gles.eglAndroidImageNativeBuffer)
        return { fallback, Reason::EglNativeBufferMissing };
    if (!gles.externalSamplerSupported)
        return { fallback, Reason::ExternalSamplerUnsupported };
    if (gles.hardwareBufferImport == BufferImport::Failed)
        return { fallback, Reason::HardwareBufferImportFailed };
    if (gles.hardwareBufferImport != BufferImport::Verified)
        return { fallback, Reason::HardwareBufferImportUnverified };
    if (gles.importedBitDepth < stream.bitDepth)
        return { fallback, Reason::InsufficientImportBitDepth };
    if (const auto failure = surfaceFailure(stream, gles.surface))
        return { fallback, *failure };

    return { Path::GlesZeroCopy, Reason::VerifiedGlesImport, isFel };
}

std::string_view AndroidZeroCopyPolicy::reasonCode(Reason reason)
{
    switch (reason) {
    case Reason::VerifiedGlesImport:
        return "verified-gles-import";
    case Reason::VerifiedDirectSurface:
        return "verified-direct-surface";
    case Reason::UnknownStreamFormat:
        return "unknown-stream-format";
    case Reason::GlesZeroCopyDisabled:
        return "gles-zero-copy-disabled";
    case Reason::DirectSurfaceUnsupported:
        return "direct-surface-unsupported";
    case Reason::MediaCodecUnsupported:
        return "mediacodec-unsupported";
    case Reason::ImageReaderUnavailable:
        return "imagereader-unavailable";
    case Reason::EglNativeBufferMissing:
        return "egl-android-image-native-buffer-missing";
    case Reason::ExternalSamplerUnsupported:
        return "external-sampler-unsupported";
    case Reason::HardwareBufferImportUnverified:
        return "hardware-buffer-import-unverified";
    case Reason::HardwareBufferImportFailed:
        return "hardware-buffer-import-failed";
    case Reason::InsufficientImportBitDepth:
        return "insufficient-import-bit-depth";
    case Reason::InsufficientSurfaceBitDepth:
        return "insufficient-surface-bit-depth";
    case Reason::ColorOutputUnverified:
        return "color-output-unverified";
    case Reason::RotationUnsupported:
        return "rotation-unsupported";
    case Reason::CropUnsupported:
        return "crop-unsupported";
    case Reason::FelOptInRequired:
        return "fel-opt-in-required";
    case Reason::FelLayerLayoutUnknown:
        return "fel-layer-layout-unknown";
    case Reason::FelShadersUnavailable:
        return "fel-shaders-unavailable";
    case Reason::FelSplitterUnavailable:
        return "fel-splitter-unavailable";
    case Reason::FelOriginalYuvUnavailable:
        return "fel-original-yuv-unavailable";
    case Reason::FelHardwareUnverified:
        return "fel-hardware-unverified";
    }
    return "unknown-reason";
}

} // namespace Spool

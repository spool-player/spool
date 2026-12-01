#pragma once

#include <string_view>

namespace Spool {

class AndroidZeroCopyPolicy final {
public:
    enum class Color {
        Unknown,
        Sdr,
        Hdr10,
        Hlg,
        DolbyVisionProfile5,
        DolbyVisionProfile7Mel,
        DolbyVisionProfile7Fel,
        DolbyVisionProfile8,
    };
    enum class EnhancementLayer { Unknown, SingleTrack, SeparateTrack };

    struct StreamTraits {
        Color color = Color::Unknown;
        int bitDepth = 0;
        bool requiresRotation = false;
        bool requiresCrop = false;
        EnhancementLayer enhancementLayer = EnhancementLayer::Unknown;
    };

    struct SurfaceCapabilities {
        // Precision of the final output, not of the imported decoder samples.
        int bitDepth = 0;
        // Validates the intended display transform, including transfer and range.
        bool colorOutputValidated = false;
        bool rotationSupported = false;
        bool cropSupported = false;
    };

    enum class BufferImport { Unverified, Failed, Verified };

    struct GlesCapabilities {
        bool mediaCodecSupported = false;
        bool imageReaderAvailable = false;
        bool eglAndroidImageNativeBuffer = false;
        bool externalSamplerSupported = false;
        // Verified requires actual AHardwareBuffer -> EGLImage import and
        // sustained decoding with correct buffer ownership and synchronization.
        BufferImport hardwareBufferImport = BufferImport::Unverified;
        // Actual precision after import/sampling, not the nominal buffer format.
        int importedBitDepth = 0;
        SurfaceCapabilities surface;
    };

    struct DirectCapabilities {
        bool mediaCodecSurfaceSupported = false;
        SurfaceCapabilities surface;
    };

    struct FelCapabilities {
        bool plHaveDovi = false;
        bool doviSplit = false;
        // Both layers preserve original sample values, not vendor-converted RGB.
        bool originalYuvSamples = false;
        // Real-device validation includes concurrent BL/EL decoding, exact PTS
        // pairing, buffer lifetime, reconstruction and HDR presentation.
        bool hardwareValidated = false;
    };

    // Supply results for the delivered codec/profile, size and color format,
    // on the active device/driver, renderer, buffer format and output surface.
    // Leave unknown or unprobed capabilities at their defaults.
    struct DeviceCapabilities {
        GlesCapabilities gles;
        DirectCapabilities direct;
        FelCapabilities fel;
    };

    enum class Output { Enhanced, Direct };

    struct Preferences {
        Output output = Output::Enhanced;
        bool allowGlesZeroCopy = true;
        bool allowDolbyVisionFel = false;
    };

    enum class Path { GlesZeroCopy, DirectMediaCodec, SoftwareOrCopyback };

    enum class Reason {
        VerifiedGlesImport,
        VerifiedDirectSurface,
        UnknownStreamFormat,
        GlesZeroCopyDisabled,
        DirectSurfaceUnsupported,
        MediaCodecUnsupported,
        ImageReaderUnavailable,
        EglNativeBufferMissing,
        ExternalSamplerUnsupported,
        HardwareBufferImportUnverified,
        HardwareBufferImportFailed,
        InsufficientImportBitDepth,
        InsufficientSurfaceBitDepth,
        ColorOutputUnverified,
        RotationUnsupported,
        CropUnsupported,
        FelOptInRequired,
        FelLayerLayoutUnknown,
        FelShadersUnavailable,
        FelSplitterUnavailable,
        FelOriginalYuvUnavailable,
        FelHardwareUnverified,
    };

    struct Decision {
        Path path;
        Reason reason;
        bool enableDolbyVisionFel = false;
    };

    // Evaluate only the requested output. A rendered-path failure never silently
    // switches to Direct; playback policy may request Direct separately.
    static Decision choose(
        const StreamTraits& stream, const DeviceCapabilities& device, const Preferences& preferences);
    static std::string_view reasonCode(Reason reason);
};

} // namespace Spool

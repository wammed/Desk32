#pragma once

#include <QString>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <functional>

namespace desk32::engine::render {

enum class RenderBitDepth {
    Int16 = 0,
    Int24 = 1,
    Float32 = 2
};

enum class RenderOutputFormat {
    Wav = 0,
    Flac = 1,
    Alac = 2,
    WavPack = 3
};

/// Standalone offline format converter for the WAV-first render pipeline.
/// Reads a 32-bit IEEE Float stereo staging WAV file, performs single-pass quantization
/// with optional TPDF dither (or bit-exact float32 pass-through for WavPack Float32),
/// and encodes audio-only output via FFmpeg (libavcodec / libavformat).
/// Completely independent of RenderEngine state for direct unit testing.
class RenderFormatConverter {
public:
    static constexpr uint32_t kDefaultDitherSeed = 0x853c49e6u;

    struct Options {
        RenderOutputFormat outputFormat = RenderOutputFormat::Flac;
        RenderBitDepth bitDepth = RenderBitDepth::Int24;
        bool applyDither = true;
        uint32_t ditherSeed = kDefaultDitherSeed;
    };

    struct ConversionStats {
        uint32_t sampleRate = 0;
        uint16_t channels = 0;
        uint64_t framesConverted = 0;
        QString encoderName;
        QString muxerName;
    };

    /// Returns whether the given bit depth is valid for the output format.
    [[nodiscard]] static constexpr bool isBitDepthSupported(RenderOutputFormat format,
                                                            RenderBitDepth bitDepth) noexcept {
        switch (format) {
            case RenderOutputFormat::Wav:
            case RenderOutputFormat::WavPack:
                return true;
            case RenderOutputFormat::Flac:
            case RenderOutputFormat::Alac:
                return bitDepth != RenderBitDepth::Float32;
        }
        return false;
    }

    /// Returns canonical lowercase file extension without leading dot.
    [[nodiscard]] static QString extensionForFormat(RenderOutputFormat format);

    /// Returns canonical FFmpeg encoder name for non-WAV formats (empty for WAV).
    [[nodiscard]] static QString encoderNameForFormat(RenderOutputFormat format);

    /// Single-step Xorshift32 TPDF dither value in [-1.0, 1.0], matching FormatConverter.
    [[nodiscard]] static inline double nextTpdf(uint32_t& prngState) noexcept {
        prngState ^= prngState << 13;
        prngState ^= prngState >> 17;
        prngState ^= prngState << 5;
        const double r1 = static_cast<double>(prngState) * (1.0 / 4294967296.0) - 0.5;
        prngState ^= prngState << 13;
        prngState ^= prngState >> 17;
        prngState ^= prngState << 5;
        const double r2 = static_cast<double>(prngState) * (1.0 / 4294967296.0) - 0.5;
        return r1 + r2;
    }

    /// Quantize a single float32 sample to signed 16-bit integer PCM with optional TPDF dither.
    [[nodiscard]] static inline int16_t quantizeFloat32ToInt16(float sample,
                                                               bool applyDither,
                                                               uint32_t& prngState) noexcept {
        const double dither = applyDither ? nextTpdf(prngState) : 0.0;
        const double s = std::isfinite(sample) ? static_cast<double>(sample) : 0.0;
        const double scaled = s * 32767.0 + dither;
        return static_cast<int16_t>(std::lrint(std::clamp(scaled, -32768.0, 32767.0)));
    }

    /// Quantize a single float32 sample to signed 24-bit integer PCM in [-8388608, 8388607]
    /// with optional TPDF dither.
    [[nodiscard]] static inline int32_t quantizeFloat32ToInt24(float sample,
                                                               bool applyDither,
                                                               uint32_t& prngState) noexcept {
        const double dither = applyDither ? nextTpdf(prngState) : 0.0;
        const double s = std::isfinite(sample) ? static_cast<double>(sample) : 0.0;
        const double scaled = s * 8388607.0 + dither;
        return static_cast<int32_t>(std::lrint(std::clamp(scaled, -8388608.0, 8388607.0)));
    }

    /// Convert a 32-bit IEEE Float stereo WAV file to FLAC, ALAC (.m4a), or WavPack (.wv).
    /// Returns true on success. On failure or cancellation, deletes any partial output file
    /// and populates outError.
    static bool convert(const QString& inputFloatWavPath,
                        const QString& outputFilePath,
                        const Options& options,
                        std::atomic<bool>& cancelFlag,
                        QString& outError,
                        const std::function<void(double)>& onProgress = nullptr,
                        ConversionStats* outStats = nullptr);
};

} // namespace desk32::engine::render

#pragma once

#include "AudioDecoder.hpp"
#include "core/log/LogErrorCodes.hpp"
#include <array>
#include <functional>
#include <map>
#include <memory>
#include <vector>

// Forward declare FFmpeg opaque structs to keep header C++ clean
struct AVFormatContext;
struct AVCodecContext;
struct AVFrame;
struct AVPacket;
struct SwrContext;

namespace desk32::engine::decoder {

enum class RejectedAudioCodec {
    None = 0,
    Aac,
    Wma,
    Dsd
};

[[nodiscard]] inline RejectedAudioCodec detectRejectedCodecFromError(const std::string& msg) noexcept {
    if (msg.find("AAC_UNSUPPORTED") != std::string::npos ||
        msg.find("AAC audio codec is not supported") != std::string::npos ||
        msg.find("AAC audio format is not supported") != std::string::npos) {
        return RejectedAudioCodec::Aac;
    }
    if (msg.find("WMA_UNSUPPORTED") != std::string::npos ||
        msg.find("WMA audio codec is not supported") != std::string::npos ||
        msg.find("WMA audio format is not supported") != std::string::npos) {
        return RejectedAudioCodec::Wma;
    }
    if (msg.find("DSD_UNSUPPORTED") != std::string::npos ||
        msg.find("DSD audio codec is not supported") != std::string::npos ||
        msg.find("DSD audio format is not supported") != std::string::npos) {
        return RejectedAudioCodec::Dsd;
    }
    return RejectedAudioCodec::None;
}

[[nodiscard]] inline int32_t rejectedCodecErrorCode(RejectedAudioCodec codec, int32_t fallbackCode) noexcept {
    switch (codec) {
    case RejectedAudioCodec::Aac:
        return core::log::ErrorCode::TrackAacCodecRejected;
    case RejectedAudioCodec::Wma:
        return core::log::ErrorCode::TrackWmaCodecRejected;
    case RejectedAudioCodec::Dsd:
        return core::log::ErrorCode::TrackDsdCodecRejected;
    case RejectedAudioCodec::None:
        break;
    }
    return fallbackCode;
}

[[nodiscard]] inline int32_t rejectedCodecErrorCodeFromError(const std::string& msg, int32_t fallbackCode) noexcept {
    return rejectedCodecErrorCode(detectRejectedCodecFromError(msg), fallbackCode);
}

[[nodiscard]] inline const char* rejectedCodecLogReason(RejectedAudioCodec codec) noexcept {
    switch (codec) {
    case RejectedAudioCodec::Aac:
        return "aac_codec_rejected";
    case RejectedAudioCodec::Wma:
        return "wma_codec_rejected";
    case RejectedAudioCodec::Dsd:
        return "dsd_codec_rejected";
    case RejectedAudioCodec::None:
        break;
    }
    return "open_failed";
}

struct FfmpegDiagnosticReport {
    std::string filePath;
    std::string representativeMessage;
    size_t totalCount = 0;
    std::map<std::string, size_t> messageCounts;
};

/// Unified high-performance audio decoder based on FFmpeg (libavcodec / libavformat)
/// Handles supported formats (FLAC, WAV/RF64, AIFF, ALAC, WavPack, MP3, Vorbis, Opus);
/// explicitly rejects AAC, WMA, and DSD/DST codec families.
/// Enforces Section 2.5: Zero extraction, zero decoding, zero caching of Artwork.
class FFmpegAudioDecoder : public AudioDecoder {
public:
    using DiagnosticCallback = std::function<void(const FfmpegDiagnosticReport&)>;
    static void setDiagnosticCallback(DiagnosticCallback cb);
    static void ensureFfmpegLogControlInstalled();

    FFmpegAudioDecoder();
    ~FFmpegAudioDecoder() override;

    bool open(const std::string& filePath) override;
    void close() override;
    [[nodiscard]] bool isOpen() const noexcept override { return m_isOpen; }
    [[nodiscard]] bool hasDecodeError() const noexcept override { return m_hasDecodeError; }
    [[nodiscard]] std::string lastError() const override { return m_lastError; }

    [[nodiscard]] const AudioFormatInfo& formatInfo() const noexcept override { return m_formatInfo; }
    [[nodiscard]] const metadata::TrackMetadata& metadata() const noexcept override { return m_metadata; }

    size_t readFrames(double* left, double* right, size_t maxFrames) override;
    bool seek(int64_t targetFrame) override;
    [[nodiscard]] int64_t currentFrame() const noexcept override { return m_currentFrame; }
    [[nodiscard]] int64_t lastSeekActualFrame() const noexcept override { return m_seekActualFrame; }

    // Instrumentation (read-only timing stats for av_read_frame)
    [[nodiscard]] uint64_t lastReadPacketNs() const noexcept { return m_lastReadPacketNs; }
    [[nodiscard]] uint64_t maxReadPacketNs() const noexcept { return m_maxReadPacketNs; }
    [[nodiscard]] uint64_t totalReadPacketNs() const noexcept { return m_totalReadPacketNs; }
    void resetReadPacketStats() noexcept {
        m_lastReadPacketNs = 0;
        m_maxReadPacketNs = 0;
        m_totalReadPacketNs = 0;
    }

private:
    struct ActiveDiagCollector {
        std::string firstMessage;
        std::map<std::string, size_t> messageCounts;
        size_t totalCount = 0;
    };

    void cleanup();
    void flushDiagnosticReport();
    bool decodeNextPacket();
    void extractMetadata();

    bool m_isOpen = false;
    bool m_hasDecodeError = false;
    std::string m_filePath;
    std::string m_lastError;

    AVFormatContext* m_formatCtx = nullptr;
    AVCodecContext* m_codecCtx = nullptr;
    AVFrame* m_decodedFrame = nullptr;
    AVPacket* m_packet = nullptr;
    SwrContext* m_swrCtx = nullptr;

    int m_audioStreamIndex = -1;
    int64_t m_currentFrame = 0;
    int64_t m_seekActualFrame = 0;
    int64_t m_seekTargetFrame = 0;
    int64_t m_seekDiscardRemaining = 0;
    bool m_seekPending = false;
    bool m_hasPendingFrame = false;
    int m_decodedFrameOffset = 0;

    // Safety cap for pre-target sample discard after av_seek_frame().
    // Ogg Opus/Vorbis pages typically span ~0.5-2 s (real-world observations up to ~0.83 s),
    // while FLAC/ALAC/WavPack/MP3 land within ~60 ms. A 5-second limit accommodates coarse
    // container seek granularity with generous margin while keeping worst-case decode latency
    // well below DecoderWorker's 250 ms seek timeout and avoiding full-file scans on corrupt PTS.
    static constexpr double MAX_SEEK_DISCARD_SECONDS = 5.0;

    AudioFormatInfo m_formatInfo;
    metadata::TrackMetadata m_metadata;

    // Pre-allocated internal planar double FIFO buffers for smooth, zero-allocation block delivery
    static constexpr size_t FIFO_CAPACITY = 65536;
    alignas(64) std::array<double, FIFO_CAPACITY> m_fifoL{};
    alignas(64) std::array<double, FIFO_CAPACITY> m_fifoR{};
    size_t m_fifoReadPos = 0;
    size_t m_fifoWritePos = 0;

    uint64_t m_lastReadPacketNs = 0;
    uint64_t m_maxReadPacketNs = 0;
    uint64_t m_totalReadPacketNs = 0;

    ActiveDiagCollector m_diagCollector;
    bool m_diagReported = false;
};

} // namespace desk32::engine::decoder


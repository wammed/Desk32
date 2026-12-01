#include "RenderFormatConverter.hpp"

#include <QFile>
#include <QFileInfo>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <mutex>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/dict.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/log.h>
#include <libavutil/opt.h>
#include <libavutil/samplefmt.h>
}

namespace desk32::engine::render {

namespace {

constexpr uint16_t kWaveFormatIeeeFloat = 3;
constexpr uint16_t kWaveFormatExtensible = 0xFFFE;
// KSDATAFORMAT_SUBTYPE_IEEE_FLOAT: 00000003-0000-0010-8000-00aa00389b71
constexpr uint8_t kIeeeFloatSubFormatGuid[16] = {
    0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00,
    0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71
};

QString avErrToQString(int errnum) {
    char buf[AV_ERROR_MAX_STRING_SIZE]{};
    av_strerror(errnum, buf, sizeof(buf));
    return QString::fromUtf8(buf);
}

constexpr int32_t packInt24Msb32(int32_t s24) noexcept {
    return static_cast<int32_t>(static_cast<uint32_t>(s24) << 8);
}

struct FloatWavHeader {
    uint32_t sampleRate = 0;
    uint16_t channels = 0;
    qint64 dataOffset = 0;
    qint64 dataSize = 0;
    uint64_t totalFrames = 0;
};

bool parseFloat32WavHeader(QFile& file, FloatWavHeader& outHeader, QString& outError) {
    char riffHdr[12]{};
    if (file.read(riffHdr, 12) != 12) {
        outError = QStringLiteral("Intermediate WAV file is too small to contain RIFF/RF64 header.");
        return false;
    }
    const bool isRiff = (std::memcmp(riffHdr, "RIFF", 4) == 0);
    const bool isRf64 = (std::memcmp(riffHdr, "RF64", 4) == 0);
    if ((!isRiff && !isRf64) || std::memcmp(riffHdr + 8, "WAVE", 4) != 0) {
        outError = QStringLiteral("Intermediate file is not a valid RIFF/RF64 WAVE file.");
        return false;
    }

    bool foundDs64 = false;
    uint64_t ds64DataSize = 0;
    bool foundFmt = false;
    bool foundData = false;
    uint16_t formatTag = 0;
    uint16_t channels = 0;
    uint32_t sampleRate = 0;
    uint16_t bitsPerSample = 0;

    while (!file.atEnd() && (!foundFmt || !foundData)) {
        char chunkHdr[8]{};
        const qint64 hdrRead = file.read(chunkHdr, 8);
        if (hdrRead < 8) {
            break;
        }
        uint32_t chunkSize = 0;
        std::memcpy(&chunkSize, chunkHdr + 4, 4);
        const qint64 chunkDataPos = file.pos();

        if (std::memcmp(chunkHdr, "ds64", 4) == 0) {
            if (chunkSize < 28) {
                outError = QStringLiteral("Invalid RF64 'ds64' chunk size.");
                return false;
            }
            char ds64Buf[28]{};
            if (file.read(ds64Buf, 28) != 28) {
                outError = QStringLiteral("Truncated RF64 'ds64' chunk.");
                return false;
            }
            std::memcpy(&ds64DataSize, ds64Buf + 8, 8);
            foundDs64 = true;
        } else if (std::memcmp(chunkHdr, "fmt ", 4) == 0) {
            if (chunkSize < 16) {
                outError = QStringLiteral("Invalid WAV 'fmt ' chunk size.");
                return false;
            }
            std::vector<uint8_t> fmtBuf(chunkSize);
            if (file.read(reinterpret_cast<char*>(fmtBuf.data()), static_cast<qint64>(chunkSize)) !=
                static_cast<qint64>(chunkSize)) {
                outError = QStringLiteral("Truncated WAV 'fmt ' chunk.");
                return false;
            }
            std::memcpy(&formatTag, fmtBuf.data() + 0, 2);
            std::memcpy(&channels, fmtBuf.data() + 2, 2);
            std::memcpy(&sampleRate, fmtBuf.data() + 4, 4);
            std::memcpy(&bitsPerSample, fmtBuf.data() + 14, 2);

            bool isIeeeFloat = (formatTag == kWaveFormatIeeeFloat);
            if (formatTag == kWaveFormatExtensible && chunkSize >= 40) {
                isIeeeFloat = (std::memcmp(fmtBuf.data() + 24, kIeeeFloatSubFormatGuid, 16) == 0);
            }
            if (!isIeeeFloat || bitsPerSample != 32) {
                outError = QStringLiteral("Intermediate WAV must be 32-bit IEEE Float (got formatTag=%1, bits=%2).")
                               .arg(formatTag)
                               .arg(bitsPerSample);
                return false;
            }
            if (channels != 2) {
                outError = QStringLiteral("Intermediate WAV must be stereo 2-channel (got %1 channels).").arg(channels);
                return false;
            }
            if (sampleRate == 0) {
                outError = QStringLiteral("Intermediate WAV has invalid 0 Hz sample rate.");
                return false;
            }
            foundFmt = true;
        } else if (std::memcmp(chunkHdr, "data", 4) == 0) {
            outHeader.dataOffset = chunkDataPos;
            if (isRf64 && chunkSize == 0xFFFFFFFFu) {
                if (!foundDs64) {
                    outError = QStringLiteral("RF64 intermediate WAV is missing required 'ds64' chunk.");
                    return false;
                }
                if (ds64DataSize > static_cast<uint64_t>(std::numeric_limits<qint64>::max())) {
                    outError = QStringLiteral("RF64 intermediate WAV 'ds64' dataSize exceeds supported range.");
                    return false;
                }
                outHeader.dataSize = static_cast<qint64>(ds64DataSize);
            } else if (isRf64 && foundDs64 && ds64DataSize > static_cast<uint64_t>(chunkSize)) {
                outHeader.dataSize = static_cast<qint64>(ds64DataSize);
            } else {
                outHeader.dataSize = static_cast<qint64>(chunkSize);
            }
            foundData = true;
            break;
        }

        const qint64 paddedSize = static_cast<qint64>(chunkSize) + (chunkSize & 1U);
        if (!file.seek(chunkDataPos + paddedSize)) {
            break;
        }
    }

    if (isRf64 && !foundDs64) {
        outError = QStringLiteral("RF64 intermediate WAV is missing required 'ds64' chunk.");
        return false;
    }
    if (!foundFmt || !foundData) {
        outError = QStringLiteral("Intermediate WAV is missing required 'fmt ' or 'data' chunk.");
        return false;
    }

    const qint64 availableBytes = std::max<qint64>(0, file.size() - outHeader.dataOffset);
    if (outHeader.dataSize > availableBytes) {
        outHeader.dataSize = availableBytes;
    }
    const qint64 bytesPerFrame = static_cast<qint64>(channels) * static_cast<qint64>(sizeof(float));
    if (outHeader.dataSize < bytesPerFrame) {
        outError = QStringLiteral("Intermediate WAV 'data' chunk contains no audio frames.");
        return false;
    }

    outHeader.sampleRate = sampleRate;
    outHeader.channels = channels;
    outHeader.totalFrames = static_cast<uint64_t>(outHeader.dataSize / bytesPerFrame);
    return file.seek(outHeader.dataOffset);
}

struct EncoderSpec {
    AVCodecID codecId = AV_CODEC_ID_NONE;
    const char* muxerName = nullptr;
    AVSampleFormat sampleFmt = AV_SAMPLE_FMT_NONE;
    int bitsPerRawSample = 0;
    int compressionLevel = FF_COMPRESSION_DEFAULT;
};

bool resolveEncoderSpec(RenderOutputFormat format,
                        RenderBitDepth bitDepth,
                        EncoderSpec& outSpec,
                        QString& outError) {
    if (!RenderFormatConverter::isBitDepthSupported(format, bitDepth)) {
        outError = QStringLiteral("Selected bit depth is not supported for target output format.");
        return false;
    }

    switch (format) {
        case RenderOutputFormat::Flac:
            outSpec.codecId = AV_CODEC_ID_FLAC;
            outSpec.muxerName = "flac";
            outSpec.compressionLevel = 5;
            if (bitDepth == RenderBitDepth::Int16) {
                outSpec.sampleFmt = AV_SAMPLE_FMT_S16;
                outSpec.bitsPerRawSample = 16;
            } else {
                outSpec.sampleFmt = AV_SAMPLE_FMT_S32;
                outSpec.bitsPerRawSample = 24;
            }
            return true;

        case RenderOutputFormat::Alac:
            outSpec.codecId = AV_CODEC_ID_ALAC;
            outSpec.muxerName = "ipod";
            outSpec.compressionLevel = FF_COMPRESSION_DEFAULT;
            if (bitDepth == RenderBitDepth::Int16) {
                outSpec.sampleFmt = AV_SAMPLE_FMT_S16P;
                outSpec.bitsPerRawSample = 16;
            } else {
                outSpec.sampleFmt = AV_SAMPLE_FMT_S32P;
                outSpec.bitsPerRawSample = 24;
            }
            return true;

        case RenderOutputFormat::WavPack:
            outSpec.codecId = AV_CODEC_ID_WAVPACK;
            outSpec.muxerName = "wv";
            outSpec.compressionLevel = FF_COMPRESSION_DEFAULT;
            if (bitDepth == RenderBitDepth::Int16) {
                outSpec.sampleFmt = AV_SAMPLE_FMT_S16P;
                outSpec.bitsPerRawSample = 16;
            } else if (bitDepth == RenderBitDepth::Int24) {
                outSpec.sampleFmt = AV_SAMPLE_FMT_S32P;
                outSpec.bitsPerRawSample = 24;
            } else {
                outSpec.sampleFmt = AV_SAMPLE_FMT_FLTP;
                outSpec.bitsPerRawSample = 32;
            }
            return true;

        case RenderOutputFormat::Wav:
            outError = QStringLiteral("RenderFormatConverter does not convert to WAV directly.");
            return false;
    }

    outError = QStringLiteral("Unknown output format.");
    return false;
}

struct FFmpegEncodeContext {
    AVFormatContext* fmtCtx = nullptr;
    AVCodecContext* codecCtx = nullptr;
    AVFrame* frame = nullptr;
    AVPacket* packet = nullptr;

    ~FFmpegEncodeContext() {
        if (packet) av_packet_free(&packet);
        if (frame) av_frame_free(&frame);
        if (codecCtx) avcodec_free_context(&codecCtx);
        if (fmtCtx) {
            if (fmtCtx->pb && !(fmtCtx->oformat->flags & AVFMT_NOFILE)) {
                avio_closep(&fmtCtx->pb);
            }
            avformat_free_context(fmtCtx);
        }
    }
};

bool drainEncodedPackets(AVFormatContext* fmtCtx,
                         AVCodecContext* codecCtx,
                         AVStream* stream,
                         AVPacket* packet,
                         QString& outError) {
    while (true) {
        const int ret = avcodec_receive_packet(codecCtx, packet);
        if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) {
            return true;
        }
        if (ret < 0) {
            outError = QStringLiteral("FFmpeg avcodec_receive_packet failed: %1").arg(avErrToQString(ret));
            return false;
        }

        av_packet_rescale_ts(packet, codecCtx->time_base, stream->time_base);
        packet->stream_index = stream->index;

        const int writeRet = av_interleaved_write_frame(fmtCtx, packet);
        av_packet_unref(packet);
        if (writeRet < 0) {
            outError = QStringLiteral("FFmpeg av_interleaved_write_frame failed: %1").arg(avErrToQString(writeRet));
            return false;
        }
    }
}

} // namespace

QString RenderFormatConverter::extensionForFormat(RenderOutputFormat format) {
    switch (format) {
        case RenderOutputFormat::Wav:     return QStringLiteral("wav");
        case RenderOutputFormat::Flac:    return QStringLiteral("flac");
        case RenderOutputFormat::Alac:    return QStringLiteral("m4a");
        case RenderOutputFormat::WavPack: return QStringLiteral("wv");
    }
    return QStringLiteral("wav");
}

QString RenderFormatConverter::encoderNameForFormat(RenderOutputFormat format) {
    switch (format) {
        case RenderOutputFormat::Wav:     return QString();
        case RenderOutputFormat::Flac:    return QStringLiteral("flac");
        case RenderOutputFormat::Alac:    return QStringLiteral("alac");
        case RenderOutputFormat::WavPack: return QStringLiteral("wavpack");
    }
    return QString();
}

bool RenderFormatConverter::convert(const QString& inputFloatWavPath,
                                    const QString& outputFilePath,
                                    const Options& options,
                                    std::atomic<bool>& cancelFlag,
                                    QString& outError,
                                    const std::function<void(double)>& onProgress,
                                    ConversionStats* outStats) {
    outError.clear();

    // Suppress FFmpeg AV_LOG_INFO chatter (e.g. ipod muxer +faststart second-pass notice)
    // while keeping WARNING and ERROR diagnostics visible.
    static std::once_flag s_ffmpegLogOnce;
    std::call_once(s_ffmpegLogOnce, []() {
        av_log_set_level(AV_LOG_WARNING);
    });

    if (cancelFlag.load(std::memory_order_acquire)) {
        outError = QStringLiteral("Format conversion cancelled before start.");
        return false;
    }

    EncoderSpec spec;
    if (!resolveEncoderSpec(options.outputFormat, options.bitDepth, spec, outError)) {
        return false;
    }

    // 1. Open and validate intermediate 32-bit IEEE Float WAV
    QFile inFile(inputFloatWavPath);
    if (!inFile.open(QIODevice::ReadOnly)) {
        outError = QStringLiteral("Failed to open intermediate WAV for reading: %1 (%2)")
                       .arg(inputFloatWavPath, inFile.errorString());
        return false;
    }

    FloatWavHeader wavHdr;
    if (!parseFloat32WavHeader(inFile, wavHdr, outError)) {
        return false;
    }

    // 2. Setup FFmpeg output container and encoder
    FFmpegEncodeContext ctx;
    const QByteArray outPathUtf8 = QFile::encodeName(outputFilePath);

    const int allocFmtRet = avformat_alloc_output_context2(
        &ctx.fmtCtx, nullptr, spec.muxerName, outPathUtf8.constData());
    if (allocFmtRet < 0 || !ctx.fmtCtx) {
        outError = QStringLiteral("Failed to allocate FFmpeg output context (%1): %2")
                       .arg(QString::fromLatin1(spec.muxerName), avErrToQString(allocFmtRet));
        return false;
    }

    const AVCodec* encoder = avcodec_find_encoder(spec.codecId);
    if (!encoder) {
        outError = QStringLiteral("Required FFmpeg encoder is not available for target format.");
        return false;
    }

    AVStream* stream = avformat_new_stream(ctx.fmtCtx, nullptr);
    if (!stream) {
        outError = QStringLiteral("Failed to create FFmpeg output audio stream.");
        return false;
    }

    ctx.codecCtx = avcodec_alloc_context3(encoder);
    if (!ctx.codecCtx) {
        outError = QStringLiteral("Failed to allocate FFmpeg AVCodecContext.");
        return false;
    }

    av_channel_layout_default(&ctx.codecCtx->ch_layout, static_cast<int>(wavHdr.channels));
    ctx.codecCtx->sample_rate = static_cast<int>(wavHdr.sampleRate);
    ctx.codecCtx->sample_fmt = spec.sampleFmt;
    ctx.codecCtx->bits_per_raw_sample = spec.bitsPerRawSample;
    ctx.codecCtx->time_base = AVRational{1, ctx.codecCtx->sample_rate};
    if (spec.compressionLevel != FF_COMPRESSION_DEFAULT) {
        ctx.codecCtx->compression_level = spec.compressionLevel;
    }
    if (ctx.fmtCtx->oformat->flags & AVFMT_GLOBALHEADER) {
        ctx.codecCtx->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    }

    const int openCodecRet = avcodec_open2(ctx.codecCtx, encoder, nullptr);
    if (openCodecRet < 0) {
        outError = QStringLiteral("Failed to open FFmpeg encoder '%1': %2")
                       .arg(QString::fromLatin1(encoder->name), avErrToQString(openCodecRet));
        return false;
    }

    const int copyParRet = avcodec_parameters_from_context(stream->codecpar, ctx.codecCtx);
    if (copyParRet < 0) {
        outError = QStringLiteral("Failed to copy codec parameters to output stream: %1")
                       .arg(avErrToQString(copyParRet));
        return false;
    }
    stream->time_base = ctx.codecCtx->time_base;

    auto cleanupPartialOutput = [&]() {
        if (ctx.fmtCtx && ctx.fmtCtx->pb && !(ctx.fmtCtx->oformat->flags & AVFMT_NOFILE)) {
            avio_closep(&ctx.fmtCtx->pb);
        }
        QFile::remove(outputFilePath);
    };

    if (!(ctx.fmtCtx->oformat->flags & AVFMT_NOFILE)) {
        const int avioRet = avio_open(&ctx.fmtCtx->pb, outPathUtf8.constData(), AVIO_FLAG_WRITE);
        if (avioRet < 0) {
            outError = QStringLiteral("Failed to open output file for encoding '%1': %2")
                           .arg(outputFilePath, avErrToQString(avioRet));
            return false;
        }
    }

    AVDictionary* muxOpts = nullptr;
    if (options.outputFormat == RenderOutputFormat::Alac) {
        av_dict_set(&muxOpts, "movflags", "+faststart", 0);
    }
    const int hdrRet = avformat_write_header(ctx.fmtCtx, &muxOpts);
    av_dict_free(&muxOpts);
    if (hdrRet < 0) {
        outError = QStringLiteral("Failed to write output container header: %1").arg(avErrToQString(hdrRet));
        cleanupPartialOutput();
        return false;
    }

    ctx.frame = av_frame_alloc();
    ctx.packet = av_packet_alloc();
    if (!ctx.frame || !ctx.packet) {
        outError = QStringLiteral("Failed to allocate FFmpeg frame/packet.");
        cleanupPartialOutput();
        return false;
    }

    const int targetFrameSize = (ctx.codecCtx->frame_size > 0) ? ctx.codecCtx->frame_size : 4096;
    const size_t chunkFramesCap = static_cast<size_t>(targetFrameSize);
    std::vector<float> readBuf(chunkFramesCap * 2);

    uint32_t prngState = (options.ditherSeed != 0u) ? options.ditherSeed : kDefaultDitherSeed;
    const bool useDither = options.applyDither && (options.bitDepth != RenderBitDepth::Float32);

    uint64_t framesRemaining = wavHdr.totalFrames;
    uint64_t framesConverted = 0;
    int64_t nextPts = 0;

    while (framesRemaining > 0) {
        if (cancelFlag.load(std::memory_order_acquire)) {
            outError = QStringLiteral("Format conversion cancelled during encoding.");
            cleanupPartialOutput();
            return false;
        }

        const size_t framesToRead = static_cast<size_t>(
            std::min<uint64_t>(framesRemaining, static_cast<uint64_t>(chunkFramesCap)));
        const qint64 bytesToRead = static_cast<qint64>(framesToRead * 2 * sizeof(float));
        const qint64 bytesRead = inFile.read(reinterpret_cast<char*>(readBuf.data()), bytesToRead);
        if (bytesRead != bytesToRead) {
            outError = QStringLiteral("Unexpected EOF or read error in intermediate WAV at frame %1.")
                           .arg(framesConverted);
            cleanupPartialOutput();
            return false;
        }

        av_frame_unref(ctx.frame);
        ctx.frame->nb_samples = static_cast<int>(framesToRead);
        ctx.frame->format = ctx.codecCtx->sample_fmt;
        ctx.frame->sample_rate = ctx.codecCtx->sample_rate;
        if (av_channel_layout_copy(&ctx.frame->ch_layout, &ctx.codecCtx->ch_layout) < 0) {
            outError = QStringLiteral("Failed to assign channel layout to encode frame.");
            cleanupPartialOutput();
            return false;
        }
        const int bufRet = av_frame_get_buffer(ctx.frame, 0);
        if (bufRet < 0) {
            outError = QStringLiteral("Failed to allocate encode frame buffer: %1").arg(avErrToQString(bufRet));
            cleanupPartialOutput();
            return false;
        }
        if (av_frame_make_writable(ctx.frame) < 0) {
            outError = QStringLiteral("Failed to make encode frame writable.");
            cleanupPartialOutput();
            return false;
        }

        // Single-pass quantization + optional TPDF dither (or exact float32 copy for WavPack Float32)
        switch (spec.sampleFmt) {
            case AV_SAMPLE_FMT_S16: {
                auto* dst = reinterpret_cast<int16_t*>(ctx.frame->data[0]);
                for (size_t i = 0; i < framesToRead; ++i) {
                    dst[i * 2]     = quantizeFloat32ToInt16(readBuf[i * 2], useDither, prngState);
                    dst[i * 2 + 1] = quantizeFloat32ToInt16(readBuf[i * 2 + 1], useDither, prngState);
                }
                break;
            }
            case AV_SAMPLE_FMT_S16P: {
                auto* dstL = reinterpret_cast<int16_t*>(ctx.frame->data[0]);
                auto* dstR = reinterpret_cast<int16_t*>(ctx.frame->data[1]);
                for (size_t i = 0; i < framesToRead; ++i) {
                    dstL[i] = quantizeFloat32ToInt16(readBuf[i * 2], useDither, prngState);
                    dstR[i] = quantizeFloat32ToInt16(readBuf[i * 2 + 1], useDither, prngState);
                }
                break;
            }
            case AV_SAMPLE_FMT_S32: {
                auto* dst = reinterpret_cast<int32_t*>(ctx.frame->data[0]);
                for (size_t i = 0; i < framesToRead; ++i) {
                    const int32_t sL = quantizeFloat32ToInt24(readBuf[i * 2], useDither, prngState);
                    const int32_t sR = quantizeFloat32ToInt24(readBuf[i * 2 + 1], useDither, prngState);
                    dst[i * 2]     = packInt24Msb32(sL);
                    dst[i * 2 + 1] = packInt24Msb32(sR);
                }
                break;
            }
            case AV_SAMPLE_FMT_S32P: {
                auto* dstL = reinterpret_cast<int32_t*>(ctx.frame->data[0]);
                auto* dstR = reinterpret_cast<int32_t*>(ctx.frame->data[1]);
                for (size_t i = 0; i < framesToRead; ++i) {
                    const int32_t sL = quantizeFloat32ToInt24(readBuf[i * 2], useDither, prngState);
                    const int32_t sR = quantizeFloat32ToInt24(readBuf[i * 2 + 1], useDither, prngState);
                    dstL[i] = packInt24Msb32(sL);
                    dstR[i] = packInt24Msb32(sR);
                }
                break;
            }
            case AV_SAMPLE_FMT_FLTP: {
                auto* dstL = reinterpret_cast<float*>(ctx.frame->data[0]);
                auto* dstR = reinterpret_cast<float*>(ctx.frame->data[1]);
                for (size_t i = 0; i < framesToRead; ++i) {
                    dstL[i] = readBuf[i * 2];
                    dstR[i] = readBuf[i * 2 + 1];
                }
                break;
            }
            default:
                outError = QStringLiteral("Unsupported internal encoder sample format.");
                cleanupPartialOutput();
                return false;
        }

        ctx.frame->pts = nextPts;
        nextPts += static_cast<int64_t>(framesToRead);

        const int sendRet = avcodec_send_frame(ctx.codecCtx, ctx.frame);
        if (sendRet < 0) {
            outError = QStringLiteral("FFmpeg avcodec_send_frame failed: %1").arg(avErrToQString(sendRet));
            cleanupPartialOutput();
            return false;
        }

        if (!drainEncodedPackets(ctx.fmtCtx, ctx.codecCtx, stream, ctx.packet, outError)) {
            cleanupPartialOutput();
            return false;
        }

        framesRemaining -= framesToRead;
        framesConverted += framesToRead;
        if (onProgress && wavHdr.totalFrames > 0) {
            onProgress(static_cast<double>(framesConverted) / static_cast<double>(wavHdr.totalFrames));
        }
    }

    if (cancelFlag.load(std::memory_order_acquire)) {
        outError = QStringLiteral("Format conversion cancelled before encoder flush.");
        cleanupPartialOutput();
        return false;
    }

    // 3. Flush encoder and write container trailer
    const int flushRet = avcodec_send_frame(ctx.codecCtx, nullptr);
    if (flushRet < 0 && flushRet != AVERROR_EOF) {
        outError = QStringLiteral("FFmpeg encoder flush failed: %1").arg(avErrToQString(flushRet));
        cleanupPartialOutput();
        return false;
    }
    if (!drainEncodedPackets(ctx.fmtCtx, ctx.codecCtx, stream, ctx.packet, outError)) {
        cleanupPartialOutput();
        return false;
    }

    const int trailerRet = av_write_trailer(ctx.fmtCtx);
    if (trailerRet < 0) {
        outError = QStringLiteral("FFmpeg av_write_trailer failed: %1").arg(avErrToQString(trailerRet));
        cleanupPartialOutput();
        return false;
    }

    if (!(ctx.fmtCtx->oformat->flags & AVFMT_NOFILE)) {
        const int closeRet = avio_closep(&ctx.fmtCtx->pb);
        if (closeRet < 0) {
            outError = QStringLiteral("Failed to close encoded output file '%1': %2")
                           .arg(outputFilePath, avErrToQString(closeRet));
            QFile::remove(outputFilePath);
            return false;
        }
    }

    const QFileInfo outFi(outputFilePath);
    if (!outFi.exists() || outFi.size() <= 0) {
        outError = QStringLiteral("Encoded output file is missing or empty: %1").arg(outputFilePath);
        QFile::remove(outputFilePath);
        return false;
    }

    if (outStats) {
        outStats->sampleRate = wavHdr.sampleRate;
        outStats->channels = wavHdr.channels;
        outStats->framesConverted = framesConverted;
        outStats->encoderName = QString::fromLatin1(encoder->name);
        outStats->muxerName = QString::fromLatin1(spec.muxerName);
    }

    return true;
}

} // namespace desk32::engine::render

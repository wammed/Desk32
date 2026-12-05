#include "FFmpegAudioDecoder.hpp"
#include "core/log/ConsoleLogControl.hpp"
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstring>
#include <limits>
#include <mutex>
#include <sys/stat.h>

extern "C" {
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libswresample/swresample.h>
#include <libavutil/opt.h>
#include <libavutil/error.h>
#include <libavutil/channel_layout.h>
#include <libavutil/log.h>
}

namespace desk32::engine::decoder {

namespace {

struct FfmpegDiagCollectorState {
    std::string firstMessage;
    std::map<std::string, size_t> messageCounts;
    size_t totalCount = 0;
};

thread_local FfmpegDiagCollectorState* t_activeFfmpegCollector = nullptr;
std::mutex g_ffmpegDiagCallbackMutex;
FFmpegAudioDecoder::DiagnosticCallback g_ffmpegDiagCallback;

std::string trimFfmpegDiag(const char* raw) {
    if (!raw) return {};
    std::string s(raw);
    auto notSpace = [](unsigned char ch) { return !std::isspace(ch); };
    s.erase(s.begin(), std::find_if(s.begin(), s.end(), notSpace));
    s.erase(std::find_if(s.rbegin(), s.rend(), notSpace).base(), s.end());

    // Normalize volatile heap pointer addresses in FFmpeg prefixes:
    // "[flac @ 0x7f1234567890] msg" -> "[flac] msg"
    if (!s.empty() && s.front() == '[') {
        const size_t closeBracket = s.find(']');
        const size_t atPos = s.find(" @ 0x");
        if (closeBracket != std::string::npos && atPos != std::string::npos && atPos < closeBracket) {
            s.erase(atPos, closeBracket - atPos);
        }
    }
    return s;
}

void desk32AvLogCallback(void* avcl, int level, const char* fmt, va_list vl) {
    if (core::log::isDebugConsoleLogEnabled()) {
        av_log_default_callback(avcl, level, fmt, vl);
        return;
    }
    if (level > AV_LOG_WARNING) {
        return;
    }
    FfmpegDiagCollectorState* collector = t_activeFfmpegCollector;
    if (!collector) {
        return;
    }
    char buf[512]{};
    int printPrefix = 1;
    av_log_format_line2(avcl, level, fmt, vl, buf, sizeof(buf), &printPrefix);
    std::string text = trimFfmpegDiag(buf);
    if (text.empty()) {
        return;
    }
    if (collector->totalCount == 0) {
        collector->firstMessage = text;
    }
    if (collector->messageCounts.size() < 32 || collector->messageCounts.count(text) > 0) {
        ++collector->messageCounts[text];
    }
    ++collector->totalCount;
}

struct FfmpegDiagScope {
    FfmpegDiagCollectorState state;
    FfmpegDiagCollectorState* previous = nullptr;
    std::string& targetFirst;
    std::map<std::string, size_t>& targetCounts;
    size_t& targetTotal;

    FfmpegDiagScope(std::string& firstMsg,
                    std::map<std::string, size_t>& counts,
                    size_t& total)
        : previous(t_activeFfmpegCollector)
        , targetFirst(firstMsg)
        , targetCounts(counts)
        , targetTotal(total) {
        t_activeFfmpegCollector = &state;
    }

    ~FfmpegDiagScope() {
        t_activeFfmpegCollector = previous;
        if (state.totalCount > 0) {
            if (targetTotal == 0 && targetFirst.empty()) {
                targetFirst = state.firstMessage;
            }
            for (const auto& [msg, cnt] : state.messageCounts) {
                if (targetCounts.size() < 32 || targetCounts.count(msg) > 0) {
                    targetCounts[msg] += cnt;
                }
            }
            targetTotal += state.totalCount;
        }
    }

    FfmpegDiagScope(const FfmpegDiagScope&) = delete;
    FfmpegDiagScope& operator=(const FfmpegDiagScope&) = delete;
};

} // namespace

void FFmpegAudioDecoder::setDiagnosticCallback(DiagnosticCallback cb) {
    std::lock_guard<std::mutex> lock(g_ffmpegDiagCallbackMutex);
    g_ffmpegDiagCallback = std::move(cb);
}

void FFmpegAudioDecoder::ensureFfmpegLogControlInstalled() {
    static std::once_flag s_ffmpegLogOnce;
    std::call_once(s_ffmpegLogOnce, []() {
        if (!core::log::isDebugConsoleLogEnabled()) {
            av_log_set_level(AV_LOG_WARNING);
        }
        av_log_set_callback(&desk32AvLogCallback);
    });
}

FFmpegAudioDecoder::FFmpegAudioDecoder() = default;

FFmpegAudioDecoder::~FFmpegAudioDecoder()
{
    cleanup();
}

void FFmpegAudioDecoder::flushDiagnosticReport()
{
    if (m_diagReported || m_diagCollector.totalCount == 0) {
        return;
    }
    m_diagReported = true;

    DiagnosticCallback cbCopy;
    {
        std::lock_guard<std::mutex> lock(g_ffmpegDiagCallbackMutex);
        cbCopy = g_ffmpegDiagCallback;
    }
    if (!cbCopy) {
        return;
    }

    FfmpegDiagnosticReport report;
    report.filePath = m_filePath;
    report.representativeMessage = m_diagCollector.firstMessage;
    report.totalCount = m_diagCollector.totalCount;
    report.messageCounts = m_diagCollector.messageCounts;
    cbCopy(report);
}

void FFmpegAudioDecoder::cleanup()
{
    flushDiagnosticReport();

    if (m_swrCtx) {
        swr_free(&m_swrCtx);
        m_swrCtx = nullptr;
    }
    if (m_decodedFrame) {
        av_frame_free(&m_decodedFrame);
        m_decodedFrame = nullptr;
    }
    if (m_packet) {
        av_packet_free(&m_packet);
        m_packet = nullptr;
    }
    if (m_codecCtx) {
        avcodec_free_context(&m_codecCtx);
        m_codecCtx = nullptr;
    }
    if (m_formatCtx) {
        avformat_close_input(&m_formatCtx);
        m_formatCtx = nullptr;
    }

    m_fifoReadPos = 0;
    m_fifoWritePos = 0;
    m_audioStreamIndex = -1;
    m_currentFrame = 0;
    m_seekActualFrame = 0;
    m_seekTargetFrame = 0;
    m_seekDiscardRemaining = 0;
    m_seekPending = false;
    m_hasPendingFrame = false;
    m_decodedFrameOffset = 0;
    m_isOpen = false;
    m_hasDecodeError = false;
    m_diagCollector = ActiveDiagCollector{};
    m_diagReported = false;
}

void FFmpegAudioDecoder::close()
{
    cleanup();
}

bool FFmpegAudioDecoder::open(const std::string& filePath)
{
    ensureFfmpegLogControlInstalled();
    cleanup();
    m_filePath = filePath;
    m_lastError.clear();

    FfmpegDiagScope diagScope(
        m_diagCollector.firstMessage,
        m_diagCollector.messageCounts,
        m_diagCollector.totalCount);

    // 0. Reject symbolic links upfront (strip trailing slashes for POSIX lstat)
    {
        std::string probePath = filePath;
        while (probePath.size() > 1 && probePath.back() == '/') {
            probePath.pop_back();
        }
        struct stat st{};
        if (!probePath.empty() && ::lstat(probePath.c_str(), &st) == 0 && S_ISLNK(st.st_mode)) {
            m_lastError = "Symbolic links are rejected for track loading: " + filePath;
            return false;
        }
    }

    // 1. Open media file
    if (avformat_open_input(&m_formatCtx, filePath.c_str(), nullptr, nullptr) < 0) {
        m_lastError = "Failed to open input file with avformat_open_input: " + filePath;
        return false;
    }

    // 2. Retrieve stream information
    if (avformat_find_stream_info(m_formatCtx, nullptr) < 0) {
        m_lastError = "Failed to retrieve stream info with avformat_find_stream_info.";
        cleanup();
        return false;
    }

    // 3. Find primary audio stream while strictly skipping video/artwork streams (Section 2.5)
    for (unsigned int i = 0; i < m_formatCtx->nb_streams; ++i) {
        AVStream* st = m_formatCtx->streams[i];
        if (st->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) {
            // Strictly exclude attached picture / album cover streams
            if ((st->disposition & AV_DISPOSITION_ATTACHED_PIC) == 0) {
                m_audioStreamIndex = static_cast<int>(i);
                break;
            }
        }
    }

    if (m_audioStreamIndex < 0) {
        m_lastError = "No valid audio stream found in media file.";
        cleanup();
        return false;
    }

    AVStream* audioStream = m_formatCtx->streams[m_audioStreamIndex];

    // 3.5. Codec policy: reject AAC (licensing policy), WMA (licensing policy), and DSD/DST
    // regardless of container or file extension (including spoofed extensions and .m4a).
    // ALAC remains supported.
    const AVCodecID codecId = audioStream->codecpar->codec_id;
    switch (codecId) {
    case AV_CODEC_ID_AAC:
    case AV_CODEC_ID_AAC_LATM:
        m_lastError = "AAC audio codec is not supported due to licensing policy (AAC_UNSUPPORTED).";
        cleanup();
        return false;
    case AV_CODEC_ID_WMAV1:
    case AV_CODEC_ID_WMAV2:
    case AV_CODEC_ID_WMAPRO:
    case AV_CODEC_ID_WMAVOICE:
    case AV_CODEC_ID_WMALOSSLESS:
        m_lastError = "WMA audio codec is not supported due to licensing policy (WMA_UNSUPPORTED).";
        cleanup();
        return false;
    case AV_CODEC_ID_DSD_LSBF:
    case AV_CODEC_ID_DSD_MSBF:
    case AV_CODEC_ID_DSD_LSBF_PLANAR:
    case AV_CODEC_ID_DSD_MSBF_PLANAR:
    case AV_CODEC_ID_DST:
        m_lastError = "DSD audio codec is not supported (DSD_UNSUPPORTED).";
        cleanup();
        return false;
    default:
        break;
    }

    // 4. Find and initialize codec
    const AVCodec* codec = avcodec_find_decoder(codecId);
    if (!codec) {
        m_lastError = "No supported decoder codec found for audio stream.";
        cleanup();
        return false;
    }

    m_codecCtx = avcodec_alloc_context3(codec);
    if (!m_codecCtx) {
        m_lastError = "Failed to allocate AVCodecContext.";
        cleanup();
        return false;
    }

    if (avcodec_parameters_to_context(m_codecCtx, audioStream->codecpar) < 0) {
        m_lastError = "Failed to copy codec parameters to context.";
        cleanup();
        return false;
    }
    m_codecCtx->pkt_timebase = audioStream->time_base;

    if (avcodec_open2(m_codecCtx, codec, nullptr) < 0) {
        m_lastError = "Failed to open audio codec with avcodec_open2.";
        cleanup();
        return false;
    }

    // 4.5. AUD-10: Verify strictly stereo (2 channels).
    // Desk32 explicitly rejects mono (1ch), quad (4ch), 5.1ch, 7.1ch, and all other non-stereo media upfront.
    // Implicit downmixing/upmixing via SwrContext is strictly prohibited per Section 2.3 and AUD-10.
    const int channels = m_codecCtx->ch_layout.nb_channels;
    if (channels != 2) {
        m_lastError = "Non-stereo audio format rejected: source has " + std::to_string(channels) +
                      " channel(s). Desk32 strictly supports stereo 2-channel audio only (AUD-10).";
        cleanup();
        return false;
    }

    // 5. Initialize SwrContext to convert from source format to stereo planar double (AV_SAMPLE_FMT_DBLP)
    AVChannelLayout outLayout;
    av_channel_layout_default(&outLayout, 2);

    int swrRes = swr_alloc_set_opts2(
        &m_swrCtx,
        &outLayout,
        AV_SAMPLE_FMT_DBLP,
        m_codecCtx->sample_rate,
        &m_codecCtx->ch_layout,
        m_codecCtx->sample_fmt,
        m_codecCtx->sample_rate,
        0,
        nullptr
    );

    if (swrRes < 0 || !m_swrCtx || swr_init(m_swrCtx) < 0) {
        cleanup();
        return false;
    }

    // 6. Allocate reusable packet and frame
    m_decodedFrame = av_frame_alloc();
    m_packet = av_packet_alloc();
    if (!m_decodedFrame || !m_packet) {
        cleanup();
        return false;
    }

    // 7. Populate technical format info
    m_formatInfo.sampleRate = static_cast<double>(m_codecCtx->sample_rate);
    m_formatInfo.channels = static_cast<uint32_t>(m_codecCtx->ch_layout.nb_channels);
    m_formatInfo.bitDepth = static_cast<uint32_t>(av_get_bytes_per_sample(m_codecCtx->sample_fmt) * 8);
    m_formatInfo.codecName = codec->name ? codec->name : "Unknown";

    if (audioStream->duration > 0 && audioStream->time_base.den > 0) {
        m_formatInfo.durationSeconds = static_cast<double>(audioStream->duration) * av_q2d(audioStream->time_base);
        m_formatInfo.totalFrames = static_cast<int64_t>(m_formatInfo.durationSeconds * m_formatInfo.sampleRate);
    } else if (m_formatCtx->duration > 0) {
        m_formatInfo.durationSeconds = static_cast<double>(m_formatCtx->duration) / static_cast<double>(AV_TIME_BASE);
        m_formatInfo.totalFrames = static_cast<int64_t>(m_formatInfo.durationSeconds * m_formatInfo.sampleRate);
    }

    // 8. Extract tags (Artwork strictly excluded)
    extractMetadata();

    m_isOpen = true;
    return true;
}

void FFmpegAudioDecoder::extractMetadata()
{
    m_metadata = metadata::MetadataReader::parseTags(m_filePath);

    auto getTag = [this](const char* key) -> std::string {
        AVDictionaryEntry* entry = av_dict_get(m_formatCtx->metadata, key, nullptr, AV_DICT_MATCH_CASE);
        if (!entry) {
            entry = av_dict_get(m_formatCtx->metadata, key, nullptr, AV_DICT_IGNORE_SUFFIX);
        }
        return entry && entry->value ? std::string(entry->value) : std::string();
    };

    if (m_metadata.title.empty()) m_metadata.title = getTag("title");
    if (m_metadata.artist.empty()) m_metadata.artist = getTag("artist");
    if (m_metadata.album.empty()) m_metadata.album = getTag("album");
    if (m_metadata.albumArtist.empty()) {
        m_metadata.albumArtist = getTag("album_artist");
        if (m_metadata.albumArtist.empty()) {
            m_metadata.albumArtist = getTag("albumartist");
        }
    }
    if (m_metadata.genre.empty()) m_metadata.genre = getTag("genre");
    if (m_metadata.dateOrYear.empty()) {
        m_metadata.dateOrYear = getTag("date");
        if (m_metadata.dateOrYear.empty()) {
            m_metadata.dateOrYear = getTag("year");
        }
    }
    if (m_metadata.comment.empty()) m_metadata.comment = getTag("comment");
    if (m_metadata.composer.empty()) m_metadata.composer = getTag("composer");

    if (m_metadata.trackNumber <= 0) {
        std::string trackStr = getTag("track");
        if (!trackStr.empty()) {
            try {
                m_metadata.trackNumber = std::stoi(trackStr);
            } catch (...) {
                m_metadata.trackNumber = 0;
            }
        }
    }

    // Stream technical audio parameters from decoded FFmpeg stream
    m_metadata.sampleRate = m_formatInfo.sampleRate;
    m_metadata.channels = m_formatInfo.channels;
    m_metadata.bitDepth = m_formatInfo.bitDepth;
    m_metadata.durationSeconds = m_formatInfo.durationSeconds;
    m_metadata.totalFrames = static_cast<uint64_t>(std::max<int64_t>(0, m_formatInfo.totalFrames));
    m_metadata.codecName = m_formatInfo.codecName;
}

bool FFmpegAudioDecoder::decodeNextPacket()
{
    static constexpr size_t MAX_SWR_CHUNK_FRAMES = 8192;
    FfmpegDiagScope diagScope(
        m_diagCollector.firstMessage,
        m_diagCollector.messageCounts,
        m_diagCollector.totalCount);

    while (true) {
        // Compact FIFO if read pointer has advanced
        if (m_fifoReadPos > 0) {
            const size_t unread = (m_fifoWritePos > m_fifoReadPos) ? (m_fifoWritePos - m_fifoReadPos) : 0;
            if (unread > 0) {
                std::memmove(m_fifoL.data(), m_fifoL.data() + m_fifoReadPos, unread * sizeof(double));
                std::memmove(m_fifoR.data(), m_fifoR.data() + m_fifoReadPos, unread * sizeof(double));
            }
            m_fifoReadPos = 0;
            m_fifoWritePos = unread;
        }

        if (m_fifoWritePos >= FIFO_CAPACITY) {
            return true; // FIFO full; preserve any pending frame without pulling a new one
        }

        if (!m_hasPendingFrame) {
            int ret = avcodec_receive_frame(m_codecCtx, m_decodedFrame);
            if (ret == 0) {
                if (m_decodedFrame->nb_samples <= 0) {
                    av_frame_unref(m_decodedFrame);
                    continue;
                }

                int frameStartOffset = 0;

                if (m_seekPending) {
                    m_seekPending = false;
                    m_seekDiscardRemaining = 0;
                    if (m_decodedFrame->best_effort_timestamp != AV_NOPTS_VALUE &&
                        m_audioStreamIndex >= 0 && m_formatInfo.sampleRate > 0.0) {
                        AVStream* st = m_formatCtx->streams[m_audioStreamIndex];
                        const int64_t startTs = (st->start_time != AV_NOPTS_VALUE) ? st->start_time : 0;
                        const int64_t rawPts = m_decodedFrame->best_effort_timestamp;
                        int64_t relTs = rawPts;
                        if (startTs > 0) {
                            relTs = (rawPts < std::numeric_limits<int64_t>::min() + startTs)
                                ? std::numeric_limits<int64_t>::min()
                                : (rawPts - startTs);
                        } else if (startTs < 0) {
                            relTs = (rawPts > std::numeric_limits<int64_t>::max() + startTs)
                                ? std::numeric_limits<int64_t>::max()
                                : (rawPts - startTs);
                        }
                        const int64_t ptsFrame = av_rescale_q(
                            relTs,
                            st->time_base,
                            AVRational{1, static_cast<int>(m_formatInfo.sampleRate)}
                        );
                        const int64_t clampedPtsFrame = std::max<int64_t>(0, ptsFrame);
                        const int64_t maxDiscardFrames = static_cast<int64_t>(
                            std::llround(m_formatInfo.sampleRate * MAX_SEEK_DISCARD_SECONDS));

                        if (ptsFrame < m_seekTargetFrame &&
                            maxDiscardFrames > 0 &&
                            ptsFrame >= m_seekTargetFrame - maxDiscardFrames) {
                            m_seekDiscardRemaining = m_seekTargetFrame - ptsFrame;
                        } else {
                            // Landed at/past target or distance exceeds safety cap: adopt landing frame as-is
                            m_seekActualFrame = clampedPtsFrame;
                            m_currentFrame = clampedPtsFrame;
                        }
                    }
                }

                if (m_seekDiscardRemaining > 0) {
                    const int64_t nbSamples = static_cast<int64_t>(m_decodedFrame->nb_samples);
                    if (nbSamples <= m_seekDiscardRemaining) {
                        m_seekDiscardRemaining -= nbSamples;
                        if (m_seekDiscardRemaining == 0) {
                            m_seekActualFrame = m_seekTargetFrame;
                            m_currentFrame = m_seekTargetFrame;
                        }
                        av_frame_unref(m_decodedFrame);
                        continue;
                    }
                    frameStartOffset = static_cast<int>(m_seekDiscardRemaining);
                    m_seekDiscardRemaining = 0;
                    m_seekActualFrame = m_seekTargetFrame;
                    m_currentFrame = m_seekTargetFrame;
                }

                m_hasPendingFrame = true;
                m_decodedFrameOffset = frameStartOffset;
            } else if (ret == AVERROR_EOF) {
                if (m_seekDiscardRemaining > 0) {
                    const int64_t eofFrame = std::max<int64_t>(0, m_seekTargetFrame - m_seekDiscardRemaining);
                    m_seekActualFrame = eofFrame;
                    m_currentFrame = eofFrame;
                    m_seekDiscardRemaining = 0;
                } else if (m_seekPending && m_formatInfo.totalFrames > 0 &&
                           m_seekTargetFrame > m_formatInfo.totalFrames) {
                    m_seekActualFrame = m_formatInfo.totalFrames;
                    m_currentFrame = m_formatInfo.totalFrames;
                }
                m_seekPending = false;
                return false; // Normal end of stream
            } else if (ret == AVERROR(EAGAIN)) {
                // Need to feed more packets to decoder
                const auto tReadStart = std::chrono::steady_clock::now();
                int readRet = av_read_frame(m_formatCtx, m_packet);
                const auto tReadEnd = std::chrono::steady_clock::now();
                const uint64_t readNs = static_cast<uint64_t>(std::max<int64_t>(
                    0, std::chrono::duration_cast<std::chrono::nanoseconds>(tReadEnd - tReadStart).count()));
                m_lastReadPacketNs = readNs;
                if (readNs > m_maxReadPacketNs) {
                    m_maxReadPacketNs = readNs;
                }
                m_totalReadPacketNs += readNs;

                if (readRet == AVERROR_EOF) {
                    // Flush decoder on normal EOF
                    avcodec_send_packet(m_codecCtx, nullptr);
                    continue;
                }
                if (readRet < 0) {
                    char errBuf[AV_ERROR_MAX_STRING_SIZE]{};
                    av_strerror(readRet, errBuf, sizeof(errBuf));
                    m_seekPending = false;
                    m_seekDiscardRemaining = 0;
                    m_hasDecodeError = true;
                    m_lastError = std::string("Unrecoverable mid-stream read error: ") + errBuf;
                    return false;
                }

                if (m_packet->stream_index == m_audioStreamIndex) {
                    int sendRet = avcodec_send_packet(m_codecCtx, m_packet);
                    if (sendRet < 0 && sendRet != AVERROR(EAGAIN) && sendRet != AVERROR_EOF) {
                        char errBuf[AV_ERROR_MAX_STRING_SIZE]{};
                        av_strerror(sendRet, errBuf, sizeof(errBuf));
                        av_packet_unref(m_packet);
                        m_seekPending = false;
                        m_seekDiscardRemaining = 0;
                        m_hasDecodeError = true;
                        m_lastError = std::string("Unrecoverable mid-stream packet decode error: ") + errBuf;
                        return false;
                    }
                }
                av_packet_unref(m_packet);
                continue;
            } else {
                // Unrecoverable decode error
                char errBuf[AV_ERROR_MAX_STRING_SIZE]{};
                av_strerror(ret, errBuf, sizeof(errBuf));
                m_seekPending = false;
                m_seekDiscardRemaining = 0;
                m_hasDecodeError = true;
                m_lastError = std::string("Unrecoverable mid-stream decode error: ") + errBuf;
                return false;
            }
        }

        // Convert pending decoded frame to planar double without heap allocation.
        const AVSampleFormat frameFmt = (m_decodedFrame->format != AV_SAMPLE_FMT_NONE)
            ? static_cast<AVSampleFormat>(m_decodedFrame->format)
            : m_codecCtx->sample_fmt;
        const int bytesPerSample = av_get_bytes_per_sample(frameFmt);
        const int channels = (m_decodedFrame->ch_layout.nb_channels > 0)
            ? m_decodedFrame->ch_layout.nb_channels
            : m_codecCtx->ch_layout.nb_channels;
        const bool isPlanar = (av_sample_fmt_is_planar(frameFmt) != 0);

        if (bytesPerSample <= 0 || channels != 2 || !m_decodedFrame->data[0] ||
            (isPlanar && !m_decodedFrame->data[1])) {
            av_frame_unref(m_decodedFrame);
            m_hasPendingFrame = false;
            m_decodedFrameOffset = 0;
            m_hasDecodeError = true;
            m_lastError = "Invalid decoded audio frame format or channel layout";
            return false;
        }

        size_t totalConverted = 0;
        const int totalFrameSamples = m_decodedFrame->nb_samples;

        while (m_decodedFrameOffset < totalFrameSamples) {
            const size_t availableCapacity = (FIFO_CAPACITY > m_fifoWritePos)
                ? (FIFO_CAPACITY - m_fifoWritePos)
                : 0;
            if (availableCapacity == 0) {
                break; // FIFO full; resume remaining samples on next decodeNextPacket() call
            }

            const size_t remainingSamples = static_cast<size_t>(totalFrameSamples - m_decodedFrameOffset);
            const int chunkSamples = static_cast<int>(std::min(
                remainingSamples,
                std::min(availableCapacity, MAX_SWR_CHUNK_FRAMES)
            ));

            const uint8_t* inData[2] = {nullptr, nullptr};
            if (isPlanar) {
                const size_t planeByteOffset =
                    static_cast<size_t>(m_decodedFrameOffset) * static_cast<size_t>(bytesPerSample);
                inData[0] = m_decodedFrame->data[0] + planeByteOffset;
                inData[1] = m_decodedFrame->data[1] + planeByteOffset;
            } else {
                const size_t packedByteOffset =
                    static_cast<size_t>(m_decodedFrameOffset) *
                    static_cast<size_t>(channels) *
                    static_cast<size_t>(bytesPerSample);
                inData[0] = m_decodedFrame->data[0] + packedByteOffset;
            }

            uint8_t* outData[2] = {
                reinterpret_cast<uint8_t*>(m_fifoL.data() + m_fifoWritePos),
                reinterpret_cast<uint8_t*>(m_fifoR.data() + m_fifoWritePos)
            };

            const int convertedFrames = swr_convert(
                m_swrCtx,
                outData,
                chunkSamples,
                inData,
                chunkSamples
            );

            if (convertedFrames < 0) {
                av_frame_unref(m_decodedFrame);
                m_hasPendingFrame = false;
                m_decodedFrameOffset = 0;
                m_hasDecodeError = true;
                m_lastError = "Sample conversion error during mid-stream decode";
                return false;
            }

            m_decodedFrameOffset += chunkSamples;
            if (convertedFrames > 0) {
                m_fifoWritePos += static_cast<size_t>(convertedFrames);
                totalConverted += static_cast<size_t>(convertedFrames);
            }
        }

        if (m_decodedFrameOffset >= totalFrameSamples) {
            av_frame_unref(m_decodedFrame);
            m_hasPendingFrame = false;
            m_decodedFrameOffset = 0;
        }

        if (totalConverted > 0 || m_hasPendingFrame) {
            return true;
        }
    }
}

size_t FFmpegAudioDecoder::readFrames(double* left, double* right, size_t maxFrames)
{
    if (!m_isOpen || maxFrames == 0) return 0;

    size_t framesRead = 0;

    while (framesRead < maxFrames) {
        size_t availableInFifo = (m_fifoWritePos > m_fifoReadPos) ? (m_fifoWritePos - m_fifoReadPos) : 0;

        if (availableInFifo > 0) {
            size_t toCopy = std::min(availableInFifo, maxFrames - framesRead);
            std::copy_n(m_fifoL.data() + m_fifoReadPos, toCopy, left + framesRead);
            std::copy_n(m_fifoR.data() + m_fifoReadPos, toCopy, right + framesRead);
            m_fifoReadPos += toCopy;
            framesRead += toCopy;
            m_currentFrame += static_cast<int64_t>(toCopy);
        } else {
            // Feed more frames
            if (!decodeNextPacket()) {
                break; // End of file
            }
        }
    }

    return framesRead;
}

bool FFmpegAudioDecoder::seek(int64_t targetFrame)
{
    if (!m_isOpen || m_audioStreamIndex < 0) return false;

    FfmpegDiagScope diagScope(
        m_diagCollector.firstMessage,
        m_diagCollector.messageCounts,
        m_diagCollector.totalCount);

    AVStream* st = m_formatCtx->streams[m_audioStreamIndex];
    if (st->time_base.den <= 0 || m_formatInfo.sampleRate <= 0.0) return false;

    const int64_t clampedTarget = std::max<int64_t>(0, targetFrame);

    // Convert target frame to stream time_base units (offset by stream start_time so frame 0 aligns with sequential decode start)
    const int64_t startTs = (st->start_time != AV_NOPTS_VALUE) ? st->start_time : 0;
    const int64_t relTs = av_rescale_q(
        clampedTarget,
        AVRational{1, static_cast<int>(m_formatInfo.sampleRate)},
        st->time_base
    );
    int64_t ts = relTs;
    if (startTs > 0) {
        ts = (relTs > std::numeric_limits<int64_t>::max() - startTs)
            ? std::numeric_limits<int64_t>::max()
            : (startTs + relTs);
    } else if (startTs < 0) {
        ts = (relTs < std::numeric_limits<int64_t>::min() - startTs)
            ? std::numeric_limits<int64_t>::min()
            : (startTs + relTs);
    }

    if (av_seek_frame(m_formatCtx, m_audioStreamIndex, ts, AVSEEK_FLAG_BACKWARD) < 0) {
        return false;
    }

    avcodec_flush_buffers(m_codecCtx);
    if (m_hasPendingFrame && m_decodedFrame) {
        av_frame_unref(m_decodedFrame);
    }
    m_hasPendingFrame = false;
    m_decodedFrameOffset = 0;
    m_hasDecodeError = false;
    m_fifoReadPos = 0;
    m_fifoWritePos = 0;
    m_seekTargetFrame = clampedTarget;
    m_seekDiscardRemaining = 0;
    m_currentFrame = clampedTarget;
    m_seekActualFrame = clampedTarget;
    m_seekPending = true;

    return true;
}

} // namespace desk32::engine::decoder


#pragma once

#include <QString>
#include <QFile>
#include <cstdint>
#include <vector>
#include <algorithm>
#include <cmath>
#include <cstring>
#include "engine/format/FormatConverter.hpp"
#include "engine/render/RenderFormatConverter.hpp"

namespace desk32::engine::render {

enum class WavBitDepth {
    Int16,
    Int24,
    Float32
};

/// High-fidelity RIFF/WAV and RF64 (EBU Tech 3306) audio file writer.
/// Supports 16-bit PCM (TPDF dither), 24-bit packed PCM (TPDF dither), and 32-bit IEEE float.
/// Files up to kMaxClassicWavBytes are written as bit-identical classic 44-byte RIFF/WAV;
/// files exceeding kMaxClassicWavBytes automatically switch to 80-byte RF64 with ds64 chunk.
class WavFileWriter {
public:
    static constexpr qint64 kMaxClassicWavBytes = 4294967200LL;
    static constexpr qint64 kClassicHeaderBytes = 44;
    static constexpr qint64 kRf64HeaderBytes = 80;

    WavFileWriter() = default;
    ~WavFileWriter() {
        close();
    }

    WavFileWriter(const WavFileWriter&) = delete;
    WavFileWriter& operator=(const WavFileWriter&) = delete;

    [[nodiscard]] bool isOpen() const noexcept {
        return m_file.isOpen();
    }

    [[nodiscard]] bool isRf64() const noexcept {
        return m_isRf64;
    }

    [[nodiscard]] qint64 classicWavLimitBytes() const noexcept {
        return m_classicWavLimitBytes;
    }

    void setClassicWavLimitBytesForTest(qint64 limitBytes) noexcept {
        m_classicWavLimitBytes = (limitBytes >= kClassicHeaderBytes) ? limitBytes : kMaxClassicWavBytes;
    }

    [[nodiscard]] uint64_t totalFramesWritten() const noexcept {
        return m_totalFramesWritten;
    }

    [[nodiscard]] const QString& filePath() const noexcept {
        return m_filePath;
    }

    /// Open and initialize WAV file with classic RIFF header (or RF64 header if useRf64 is true)
    bool open(const QString& filePath, double sampleRate, WavBitDepth bitDepth,
              bool clampFloat32 = true, bool useRf64 = false) {
        close();
        m_filePath = filePath;
        m_lastError.clear();
        m_sampleRate = static_cast<uint32_t>(std::round(sampleRate));
        m_bitDepth = bitDepth;
        m_clampFloat32 = clampFloat32;
        m_isRf64 = useRf64;
        m_ditherPrngState = RenderFormatConverter::kDefaultDitherSeed;
        m_totalFramesWritten = 0;

        m_file.setFileName(m_filePath);
        if (!m_file.open(QIODevice::ReadWrite | QIODevice::Truncate)) {
            m_lastError = "Failed to open WAV file for writing: " + m_file.errorString().toStdString();
            return false;
        }

        switch (m_bitDepth) {
            case WavBitDepth::Int16:
                m_bytesPerSample = 2;
                m_bitsPerSample = 16;
                m_formatTag = 1; // WAVE_FORMAT_PCM
                break;
            case WavBitDepth::Int24:
                m_bytesPerSample = 3;
                m_bitsPerSample = 24;
                m_formatTag = 1; // WAVE_FORMAT_PCM
                break;
            case WavBitDepth::Float32:
                m_bytesPerSample = 4;
                m_bitsPerSample = 32;
                m_formatTag = 3; // WAVE_FORMAT_IEEE_FLOAT
                break;
        }

        m_channels = 2;
        m_blockAlign = static_cast<uint16_t>(m_channels * m_bytesPerSample);
        m_byteRate = m_sampleRate * m_blockAlign;

        if (m_isRf64) {
            char header[kRf64HeaderBytes];
            fillRf64Header(header, 0, 0, 0);
            const qint64 written = m_file.write(header, kRf64HeaderBytes);
            return written == kRf64HeaderBytes;
        }

        // Write preliminary 44-byte classic WAV header (sizes updated on finalize)
        char header[kClassicHeaderBytes];
        fillClassicHeader(header, 0, 0);
        const qint64 written = m_file.write(header, kClassicHeaderBytes);
        return written == kClassicHeaderBytes;
    }

    /// Write audio block from planar float64 buffers
    bool writeBlock(const double* left, const double* right, size_t frames, bool applyDither = true) {
        if (!isOpen() || !left || !right || frames == 0) return false;

        if (!m_isRf64) {
            const uint64_t projectedDataBytes =
                (m_totalFramesWritten + static_cast<uint64_t>(frames)) * static_cast<uint64_t>(m_blockAlign);
            if (static_cast<uint64_t>(kClassicHeaderBytes) + projectedDataBytes >
                static_cast<uint64_t>(m_classicWavLimitBytes)) {
                if (!promoteToRf64()) {
                    return false;
                }
            }
        }

        switch (m_bitDepth) {
            case WavBitDepth::Int16: {
                m_scratchInt16.resize(frames * 2);
                for (size_t i = 0; i < frames; ++i) {
                    m_scratchInt16[i * 2] = RenderFormatConverter::quantizeFloat32ToInt16(
                        static_cast<float>(left[i]), applyDither, m_ditherPrngState);
                    m_scratchInt16[i * 2 + 1] = RenderFormatConverter::quantizeFloat32ToInt16(
                        static_cast<float>(right[i]), applyDither, m_ditherPrngState);
                }
                qint64 bytesToWrite = static_cast<qint64>(frames * 2 * sizeof(int16_t));
                qint64 written = m_file.write(reinterpret_cast<const char*>(m_scratchInt16.data()), bytesToWrite);
                if (written != bytesToWrite) return false;
                break;
            }
            case WavBitDepth::Int24: {
                m_scratchInt32.resize(frames * 2);
                for (size_t i = 0; i < frames; ++i) {
                    m_scratchInt32[i * 2] = RenderFormatConverter::quantizeFloat32ToInt24(
                        static_cast<float>(left[i]), applyDither, m_ditherPrngState);
                    m_scratchInt32[i * 2 + 1] = RenderFormatConverter::quantizeFloat32ToInt24(
                        static_cast<float>(right[i]), applyDither, m_ditherPrngState);
                }
                // Pack into 3 bytes per sample (little-endian)
                m_scratchPacked24.resize(frames * 2 * 3);
                for (size_t i = 0; i < frames * 2; ++i) {
                    int32_t val = m_scratchInt32[i];
                    m_scratchPacked24[i * 3 + 0] = static_cast<uint8_t>(val & 0xFF);
                    m_scratchPacked24[i * 3 + 1] = static_cast<uint8_t>((val >> 8) & 0xFF);
                    m_scratchPacked24[i * 3 + 2] = static_cast<uint8_t>((val >> 16) & 0xFF);
                }
                qint64 bytesToWrite = static_cast<qint64>(m_scratchPacked24.size());
                qint64 written = m_file.write(reinterpret_cast<const char*>(m_scratchPacked24.data()), bytesToWrite);
                if (written != bytesToWrite) return false;
                break;
            }
            case WavBitDepth::Float32: {
                m_scratchFloat32.resize(frames * 2);
                if (m_clampFloat32) {
                    format::FormatConverter::convertPlanarFloat64ToPcm(
                        left, right, frames, m_scratchFloat32.data(), format::SampleFormat::Float32, false
                    );
                } else {
                    for (size_t i = 0; i < frames; ++i) {
                        m_scratchFloat32[i * 2]     = static_cast<float>(left[i]);
                        m_scratchFloat32[i * 2 + 1] = static_cast<float>(right[i]);
                    }
                }
                qint64 bytesToWrite = static_cast<qint64>(frames * 2 * sizeof(float));
                qint64 written = m_file.write(reinterpret_cast<const char*>(m_scratchFloat32.data()), bytesToWrite);
                if (written != bytesToWrite) return false;
                break;
            }
        }

        m_totalFramesWritten += frames;
        return true;
    }

    [[nodiscard]] const std::string& lastError() const noexcept { return m_lastError; }
    void setForceCloseErrorForTest(bool force) noexcept { m_forceCloseErrorForTest = force; }

    /// Finalize WAV header sizes and close file
    bool close() {
        if (!m_file.isOpen()) return true;

        bool ok = true;
        if (m_forceCloseErrorForTest || m_file.error() != QFileDevice::NoError) {
            ok = false;
            m_lastError = m_forceCloseErrorForTest
                              ? "Injected WAV close I/O error"
                              : m_file.errorString().toStdString();
        }

        const uint64_t totalDataBytes = m_totalFramesWritten * static_cast<uint64_t>(m_blockAlign);

        // Update sizes in header and check seek/write/flush status
        if (ok) {
            if (m_isRf64) {
                // RF64 (EBU Tech 3306): 80-byte header -> riffSize64 = (80 - 8) + totalDataBytes = 72 + totalDataBytes
                const uint64_t riffSize64 = static_cast<uint64_t>(kRf64HeaderBytes - 8) + totalDataBytes;
                char rf64Header[kRf64HeaderBytes];
                fillRf64Header(rf64Header, riffSize64, totalDataBytes, m_totalFramesWritten);
                if (!m_file.seek(0) || m_file.write(rf64Header, kRf64HeaderBytes) != kRf64HeaderBytes) {
                    ok = false;
                    m_lastError = "Failed to seek or write RF64 header sizes: " +
                                  m_file.errorString().toStdString();
                }
            } else {
                const uint32_t rSize = static_cast<uint32_t>(36ULL + totalDataBytes);
                if (!m_file.seek(4) || m_file.write(reinterpret_cast<const char*>(&rSize), 4) != 4) {
                    ok = false;
                    m_lastError = "Failed to seek or write WAV RIFF header size: " +
                                  m_file.errorString().toStdString();
                }

                if (ok) {
                    const uint32_t dSize = static_cast<uint32_t>(totalDataBytes);
                    if (!m_file.seek(40) || m_file.write(reinterpret_cast<const char*>(&dSize), 4) != 4) {
                        ok = false;
                        m_lastError = "Failed to seek or write WAV data chunk size: " +
                                      m_file.errorString().toStdString();
                    }
                }
            }
        }

        if (ok && (!m_file.flush() || m_file.error() != QFileDevice::NoError)) {
            ok = false;
            m_lastError = "Failed to flush finalized WAV output: " +
                          m_file.errorString().toStdString();
        }

        m_file.close();
        if (ok && m_file.error() != QFileDevice::NoError) {
            ok = false;
            m_lastError = "WAV file error on close: " + m_file.errorString().toStdString();
        }
        return ok;
    }

private:
    void fillClassicHeader(char (&header)[kClassicHeaderBytes], uint32_t riffSize, uint32_t dataSize) const {
        std::memset(header, 0, sizeof(header));
        // RIFF chunk descriptor
        header[0] = 'R'; header[1] = 'I'; header[2] = 'F'; header[3] = 'F';
        std::memcpy(&header[4], &riffSize, 4);
        header[8] = 'W'; header[9] = 'A'; header[10] = 'V'; header[11] = 'E';

        // "fmt " sub-chunk
        header[12] = 'f'; header[13] = 'm'; header[14] = 't'; header[15] = ' ';
        const uint32_t subchunk1Size = 16;
        std::memcpy(&header[16], &subchunk1Size, 4);
        std::memcpy(&header[20], &m_formatTag, 2);
        std::memcpy(&header[22], &m_channels, 2);
        std::memcpy(&header[24], &m_sampleRate, 4);
        std::memcpy(&header[28], &m_byteRate, 4);
        std::memcpy(&header[32], &m_blockAlign, 2);
        std::memcpy(&header[34], &m_bitsPerSample, 2);

        // "data" sub-chunk
        header[36] = 'd'; header[37] = 'a'; header[38] = 't'; header[39] = 'a';
        std::memcpy(&header[40], &dataSize, 4);
    }

    void fillRf64Header(char (&header)[kRf64HeaderBytes],
                        uint64_t riffSize64,
                        uint64_t dataSize64,
                        uint64_t sampleCount64) const {
        std::memset(header, 0, sizeof(header));
        const uint32_t sentinel32 = 0xFFFFFFFFu;

        // RF64 chunk descriptor
        header[0] = 'R'; header[1] = 'F'; header[2] = '6'; header[3] = '4';
        std::memcpy(&header[4], &sentinel32, 4);
        header[8] = 'W'; header[9] = 'A'; header[10] = 'V'; header[11] = 'E';

        // "ds64" sub-chunk (EBU Tech 3306)
        header[12] = 'd'; header[13] = 's'; header[14] = '6'; header[15] = '4';
        const uint32_t ds64Size = 28;
        const uint32_t tableLength = 0;
        std::memcpy(&header[16], &ds64Size, 4);
        std::memcpy(&header[20], &riffSize64, 8);
        std::memcpy(&header[28], &dataSize64, 8);
        std::memcpy(&header[36], &sampleCount64, 8);
        std::memcpy(&header[44], &tableLength, 4);

        // "fmt " sub-chunk
        header[48] = 'f'; header[49] = 'm'; header[50] = 't'; header[51] = ' ';
        const uint32_t subchunk1Size = 16;
        std::memcpy(&header[52], &subchunk1Size, 4);
        std::memcpy(&header[56], &m_formatTag, 2);
        std::memcpy(&header[58], &m_channels, 2);
        std::memcpy(&header[60], &m_sampleRate, 4);
        std::memcpy(&header[64], &m_byteRate, 4);
        std::memcpy(&header[68], &m_blockAlign, 2);
        std::memcpy(&header[70], &m_bitsPerSample, 2);

        // "data" sub-chunk (0xFFFFFFFF indicates real 64-bit length is in ds64.dataSize)
        header[72] = 'd'; header[73] = 'a'; header[74] = 't'; header[75] = 'a';
        std::memcpy(&header[76], &sentinel32, 4);
    }

    /// In-place upgrade from 44-byte classic RIFF/WAV to 80-byte RF64 when written size
    /// unexpectedly crosses m_classicWavLimitBytes (e.g., unknown-length or VBR input).
    bool promoteToRf64() {
        if (m_isRf64) return true;
        if (!m_file.flush()) {
            m_lastError = "Failed to flush WAV before RF64 promotion: " + m_file.errorString().toStdString();
            return false;
        }

        const qint64 existingDataBytes = static_cast<qint64>(m_totalFramesWritten) * m_blockAlign;
        constexpr qint64 kShiftDelta = kRf64HeaderBytes - kClassicHeaderBytes; // 36 bytes
        if (existingDataBytes > 0) {
            constexpr qint64 kChunkBytes = 4 * 1024 * 1024;
            std::vector<char> moveBuf(static_cast<size_t>(std::min(existingDataBytes, kChunkBytes)));
            qint64 remaining = existingDataBytes;
            while (remaining > 0) {
                const qint64 chunk = std::min<qint64>(remaining, static_cast<qint64>(moveBuf.size()));
                const qint64 srcOffset = kClassicHeaderBytes + (remaining - chunk);
                const qint64 dstOffset = srcOffset + kShiftDelta;
                if (!m_file.seek(srcOffset) || m_file.read(moveBuf.data(), chunk) != chunk) {
                    m_lastError = "Failed to read WAV data during RF64 promotion: " +
                                  m_file.errorString().toStdString();
                    return false;
                }
                if (!m_file.seek(dstOffset) || m_file.write(moveBuf.data(), chunk) != chunk) {
                    m_lastError = "Failed to write shifted WAV data during RF64 promotion: " +
                                  m_file.errorString().toStdString();
                    return false;
                }
                remaining -= chunk;
            }
        }

        char rf64Header[kRf64HeaderBytes];
        fillRf64Header(rf64Header, 0, 0, 0);
        if (!m_file.seek(0) || m_file.write(rf64Header, kRf64HeaderBytes) != kRf64HeaderBytes) {
            m_lastError = "Failed to write RF64 header during promotion: " + m_file.errorString().toStdString();
            return false;
        }
        if (!m_file.seek(kRf64HeaderBytes + existingDataBytes)) {
            m_lastError = "Failed to seek to end of data after RF64 promotion: " + m_file.errorString().toStdString();
            return false;
        }

        m_isRf64 = true;
        return true;
    }

    QFile m_file;
    QString m_filePath;
    std::string m_lastError;
    bool m_forceCloseErrorForTest = false;
    bool m_clampFloat32 = true;
    bool m_isRf64 = false;
    qint64 m_classicWavLimitBytes = kMaxClassicWavBytes;
    uint32_t m_ditherPrngState = RenderFormatConverter::kDefaultDitherSeed;
    uint32_t m_sampleRate = 48000;
    WavBitDepth m_bitDepth = WavBitDepth::Int24;
    uint16_t m_formatTag = 1;
    uint16_t m_channels = 2;
    uint16_t m_bitsPerSample = 24;
    uint16_t m_bytesPerSample = 3;
    uint16_t m_blockAlign = 6;
    uint32_t m_byteRate = 48000 * 6;
    uint64_t m_totalFramesWritten = 0;

    std::vector<int16_t> m_scratchInt16;
    std::vector<int32_t> m_scratchInt32;
    std::vector<uint8_t> m_scratchPacked24;
    std::vector<float> m_scratchFloat32;
};

} // namespace desk32::engine::render


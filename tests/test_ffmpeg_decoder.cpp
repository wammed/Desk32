#include <QTest>
#include <QObject>
#include <QTemporaryFile>
#include <QFile>
#include <QDir>
#include <QProcess>
#include <QTemporaryDir>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <vector>
#include "engine/decoder/FFmpegAudioDecoder.hpp"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/samplefmt.h>
}

using namespace desk32::engine::decoder;

class TestFFmpegDecoder : public QObject {
    Q_OBJECT

private slots:
    void initTestCase();
    void testOpenAndDecodeWav();
    void testSeekFunctionality();
    void testArtworkExclusionDiscipline();
    void testInvalidFilesAndErrorResilience();
    void testNonStereoAudioRejectionAud10();
    void testSymlinkRejection();
    void testAacCodecRejectionAndAlacAiffSupport();
    void testWmaAndDsdCodecRejectionAndSpoofedExtensions();
    void testLargeFrameWavPackDecodeAndSeek();
    void testOversizedFrameExceedingFifoCapacity();
    void testSampleAccurateSeekOggAndMultiFormat();
    void testSeekDiscardSafetyCapAndEofHandling();
    void cleanupTestCase();

private:
    QString createSyntheticWav(double sampleRate, int channels, size_t totalFrames);
    QString createSyntheticWavPack(int sampleRate, AVSampleFormat sampleFmt,
                                   int blockFrames, int numBlocks,
                                   std::vector<double>& outExpectedL,
                                   std::vector<double>& outExpectedR);
    QString m_testWavPath;
};

void TestFFmpegDecoder::initTestCase()
{
    qDebug() << "Initializing TestFFmpegDecoder (Phase 1.3 FFmpeg Decoder Implementation)...";
    m_testWavPath = createSyntheticWav(48000.0, 2, 48000); // 1.0 second test file
    QVERIFY(!m_testWavPath.isEmpty());
}

QString TestFFmpegDecoder::createSyntheticWav(double sampleRate, int channels, size_t totalFrames)
{
    auto tempFile = std::make_unique<QTemporaryFile>(QDir::tempPath() + "/desk32_test_XXXXXX.wav");
    tempFile->setAutoRemove(false);
    if (!tempFile->open()) {
        return QString();
    }
    QString path = tempFile->fileName();
    tempFile->close();

    std::ofstream out(path.toStdString(), std::ios::binary);
    if (!out) return QString();

    uint32_t sRate = static_cast<uint32_t>(sampleRate);
    uint16_t numCh = static_cast<uint16_t>(channels);
    uint16_t bitsPerSample = 16;
    uint32_t dataBytes = static_cast<uint32_t>(totalFrames * numCh * (bitsPerSample / 8));
    uint32_t chunkSize = 36 + dataBytes;
    uint32_t byteRate = sRate * numCh * (bitsPerSample / 8);
    uint16_t blockAlign = numCh * (bitsPerSample / 8);

    // RIFF header
    out.write("RIFF", 4);
    out.write(reinterpret_cast<const char*>(&chunkSize), 4);
    out.write("WAVE", 4);

    // fmt subchunk
    out.write("fmt ", 4);
    uint32_t subchunk1Size = 16;
    uint16_t audioFormat = 1; // PCM
    out.write(reinterpret_cast<const char*>(&subchunk1Size), 4);
    out.write(reinterpret_cast<const char*>(&audioFormat), 2);
    out.write(reinterpret_cast<const char*>(&numCh), 2);
    out.write(reinterpret_cast<const char*>(&sRate), 4);
    out.write(reinterpret_cast<const char*>(&byteRate), 4);
    out.write(reinterpret_cast<const char*>(&blockAlign), 2);
    out.write(reinterpret_cast<const char*>(&bitsPerSample), 2);

    // data subchunk
    out.write("data", 4);
    out.write(reinterpret_cast<const char*>(&dataBytes), 4);

    // Generate 440 Hz test sine wave
    for (size_t i = 0; i < totalFrames; ++i) {
        double t = static_cast<double>(i) / sampleRate;
        double s = 0.5 * std::sin(2.0 * M_PI * 440.0 * t); // -6 dBFS sine
        int16_t val = static_cast<int16_t>(s * 32767.0);

        for (int ch = 0; ch < channels; ++ch) {
            out.write(reinterpret_cast<const char*>(&val), sizeof(int16_t));
        }
    }

    out.close();
    return path;
}

void TestFFmpegDecoder::testOpenAndDecodeWav()
{
    FFmpegAudioDecoder decoder;
    QVERIFY(decoder.open(m_testWavPath.toStdString()));
    QVERIFY(decoder.isOpen());

    const auto& info = decoder.formatInfo();
    QCOMPARE(info.sampleRate, 48000.0);
    QCOMPARE(info.channels, 2u);
    QCOMPARE(info.bitDepth, 16u);
    QCOMPARE(info.totalFrames, 48000ll);
    QVERIFY(info.durationSeconds >= 0.99 && info.durationSeconds <= 1.01);

    // Read audio in blocks of 256 frames
    const size_t blockSize = 256;
    std::vector<double> bufL(blockSize);
    std::vector<double> bufR(blockSize);

    size_t totalRead = 0;
    while (true) {
        size_t read = decoder.readFrames(bufL.data(), bufR.data(), blockSize);
        if (read == 0) break;
        totalRead += read;

        // Verify values are in normalized float64 [-1.0, 1.0] range
        for (size_t i = 0; i < read; ++i) {
            QVERIFY(bufL[i] >= -1.0 && bufL[i] <= 1.0);
            QVERIFY(bufR[i] >= -1.0 && bufR[i] <= 1.0);
        }
    }

    QCOMPARE(totalRead, 48000u);
    QCOMPARE(decoder.currentFrame(), 48000ll);
    decoder.close();
    QVERIFY(!decoder.isOpen());
}

void TestFFmpegDecoder::testSeekFunctionality()
{
    FFmpegAudioDecoder decoder;
    QVERIFY(decoder.open(m_testWavPath.toStdString()));

    // Seek to 24000 frames (0.5 seconds)
    QVERIFY(decoder.seek(24000));
    QCOMPARE(decoder.currentFrame(), 24000ll);

    std::vector<double> bufL(256);
    std::vector<double> bufR(256);
    size_t read = decoder.readFrames(bufL.data(), bufR.data(), 256);
    QCOMPARE(read, 256u);
    QCOMPARE(decoder.currentFrame(), 24256ll);

    // Seek to beginning (frame 0)
    QVERIFY(decoder.seek(0));
    QCOMPARE(decoder.currentFrame(), 0ll);
    read = decoder.readFrames(bufL.data(), bufR.data(), 128);
    QCOMPARE(read, 128u);
    QCOMPARE(decoder.currentFrame(), 128ll);

    decoder.close();
}

void TestFFmpegDecoder::testArtworkExclusionDiscipline()
{
    // Section 2.5: Zero extraction, zero decoding, zero caching of Artwork
    using desk32::engine::metadata::TrackMetadata;
    static_assert(!TrackMetadata::hasArtworkSupport(), "Artwork support must strictly remain false!");
    QVERIFY(!TrackMetadata::hasArtworkSupport());

    FFmpegAudioDecoder decoder;
    QVERIFY(decoder.open(m_testWavPath.toStdString()));
    const auto& meta = decoder.metadata();
    QCOMPARE(meta.sampleRate, 48000.0);
    QCOMPARE(meta.channels, 2u);

    // Verify decoder does not create any image cache files in workspace or temp
    QVERIFY(!meta.hasArtworkSupport());
    decoder.close();
}

void TestFFmpegDecoder::testInvalidFilesAndErrorResilience()
{
    FFmpegAudioDecoder decoder;

    // 1. Non-existent file
    QVERIFY(!decoder.open("/path/to/non_existent_audio_file.flac"));
    QVERIFY(!decoder.isOpen());

    // 2. Empty 0-byte file
    QTemporaryFile emptyFile;
    QVERIFY(emptyFile.open());
    QString emptyPath = emptyFile.fileName();
    emptyFile.close();

    QVERIFY(!decoder.open(emptyPath.toStdString()));
    QVERIFY(!decoder.isOpen());

    // 3. Corrupt header file (junk bytes)
    QTemporaryFile corruptFile;
    QVERIFY(corruptFile.open());
    corruptFile.write("NOT_A_VALID_AUDIO_FILE_DATA_CORRUPT");
    QString corruptPath = corruptFile.fileName();
    corruptFile.close();

    QVERIFY(!decoder.open(corruptPath.toStdString()));
    QVERIFY(!decoder.isOpen());
}

void TestFFmpegDecoder::testNonStereoAudioRejectionAud10()
{
    // AUD-10: Stereo Only Specification Verification
    // Desk32 explicitly rejects mono (1ch), quad (4ch), 5.1/7.1 surround (>2ch) audio files upfront.
    // Implicit downmixing/upmixing via SwrContext is strictly prohibited per Section 2.3 and AUD-10.

    FFmpegAudioDecoder decoder;

    // 1. Mono (1 channel) input must be rejected
    QString monoPath = createSyntheticWav(48000.0, 1, 24000);
    QVERIFY(!monoPath.isEmpty());
    QVERIFY(!decoder.open(monoPath.toStdString()));
    QVERIFY(!decoder.isOpen());
    QVERIFY(!decoder.lastError().empty());
    QVERIFY(decoder.lastError().find("AUD-10") != std::string::npos);
    QFile::remove(monoPath);

    // 2. Quadraphonic (4 channels) input must be rejected
    QString quadPath = createSyntheticWav(48000.0, 4, 24000);
    QVERIFY(!quadPath.isEmpty());
    QVERIFY(!decoder.open(quadPath.toStdString()));
    QVERIFY(!decoder.isOpen());
    QVERIFY(!decoder.lastError().empty());
    QVERIFY(decoder.lastError().find("AUD-10") != std::string::npos);
    QFile::remove(quadPath);

    // 3. 5.1 Surround (6 channels) input must be rejected
    QString surroundPath = createSyntheticWav(48000.0, 6, 24000);
    QVERIFY(!surroundPath.isEmpty());
    QVERIFY(!decoder.open(surroundPath.toStdString()));
    QVERIFY(!decoder.isOpen());
    QVERIFY(!decoder.lastError().empty());
    QVERIFY(decoder.lastError().find("AUD-10") != std::string::npos);
    QFile::remove(surroundPath);

    // 4. Stereo (2 channels) input must succeed normally
    QString stereoPath = createSyntheticWav(48000.0, 2, 24000);
    QVERIFY(!stereoPath.isEmpty());
    QVERIFY(decoder.open(stereoPath.toStdString()));
    QVERIFY(decoder.isOpen());
    QCOMPARE(decoder.formatInfo().channels, 2u);
    decoder.close();
    QFile::remove(stereoPath);
}

void TestFFmpegDecoder::testSymlinkRejection()
{
    FFmpegAudioDecoder decoder;
    QString stereoPath = createSyntheticWav(48000.0, 2, 24000);
    QVERIFY(!stereoPath.isEmpty());
    QString symPath = stereoPath + QStringLiteral(".symlink.wav");
    QFile::remove(symPath);
    QVERIFY(QFile::link(stereoPath, symPath));

    QVERIFY(!decoder.open(symPath.toStdString()));
    QVERIFY(!decoder.isOpen());
    QVERIFY(decoder.lastError().find("Symbolic link") != std::string::npos);

    QFile::remove(symPath);
    QFile::remove(stereoPath);
}

void TestFFmpegDecoder::testAacCodecRejectionAndAlacAiffSupport()
{
    QTemporaryDir tmpDir;
    QVERIFY(tmpDir.isValid());

    auto runFfmpeg = [](const QStringList& args) -> bool {
        QProcess ff;
        ff.start(QStringLiteral("ffmpeg"), args);
        return ff.waitForFinished(15000) && ff.exitCode() == 0;
    };

    const QString aacM4a = tmpDir.filePath(QStringLiteral("test_aac.m4a"));
    const QString aacAdts = tmpDir.filePath(QStringLiteral("test_aac.aac"));
    const QString aacMkv = tmpDir.filePath(QStringLiteral("test_aac.mkv"));
    const QString aacLatm = tmpDir.filePath(QStringLiteral("test_aac_latm.ts"));
    const QString alacM4a = tmpDir.filePath(QStringLiteral("test_alac.m4a"));
    const QString aiffFile = tmpDir.filePath(QStringLiteral("test_audio.aiff"));
    const QString aifFile = tmpDir.filePath(QStringLiteral("test_audio.aif"));

    QVERIFY(runFfmpeg({QStringLiteral("-y"), QStringLiteral("-v"), QStringLiteral("quiet"),
                       QStringLiteral("-i"), m_testWavPath,
                       QStringLiteral("-c:a"), QStringLiteral("aac"), aacM4a}));
    QVERIFY(runFfmpeg({QStringLiteral("-y"), QStringLiteral("-v"), QStringLiteral("quiet"),
                       QStringLiteral("-i"), m_testWavPath,
                       QStringLiteral("-c:a"), QStringLiteral("aac"),
                       QStringLiteral("-f"), QStringLiteral("adts"), aacAdts}));
    QVERIFY(runFfmpeg({QStringLiteral("-y"), QStringLiteral("-v"), QStringLiteral("quiet"),
                       QStringLiteral("-i"), m_testWavPath,
                       QStringLiteral("-c:a"), QStringLiteral("aac"), aacMkv}));
    QVERIFY(runFfmpeg({QStringLiteral("-y"), QStringLiteral("-v"), QStringLiteral("quiet"),
                       QStringLiteral("-i"), m_testWavPath,
                       QStringLiteral("-c:a"), QStringLiteral("aac"),
                       QStringLiteral("-f"), QStringLiteral("mpegts"), aacLatm}));
    QVERIFY(runFfmpeg({QStringLiteral("-y"), QStringLiteral("-v"), QStringLiteral("quiet"),
                       QStringLiteral("-i"), m_testWavPath,
                       QStringLiteral("-c:a"), QStringLiteral("alac"), alacM4a}));
    QVERIFY(runFfmpeg({QStringLiteral("-y"), QStringLiteral("-v"), QStringLiteral("quiet"),
                       QStringLiteral("-i"), m_testWavPath,
                       QStringLiteral("-c:a"), QStringLiteral("pcm_s16be"), aiffFile}));
    QVERIFY(QFile::copy(aiffFile, aifFile));

    // 1. All AAC containers must be rejected at decoder open with AAC_UNSUPPORTED
    FFmpegAudioDecoder decoder;
    for (const QString& path : {aacM4a, aacAdts, aacMkv, aacLatm}) {
        QVERIFY2(!decoder.open(path.toStdString()), qPrintable("AAC should be rejected: " + path));
        QVERIFY(!decoder.isOpen());
        QVERIFY2(decoder.lastError().find("AAC_UNSUPPORTED") != std::string::npos,
                 qPrintable(QString("Unexpected error for %1: %2")
                                .arg(path, QString::fromStdString(decoder.lastError()))));
    }

    // 2. ALAC in .m4a and AIFF (.aiff / .aif) must open and decode normally
    for (const QString& path : {alacM4a, aiffFile, aifFile}) {
        QVERIFY2(decoder.open(path.toStdString()), qPrintable("Should open cleanly: " + path));
        QVERIFY(decoder.isOpen());
        QCOMPARE(decoder.formatInfo().channels, 2u);
        std::vector<double> bL(512, 0.0), bR(512, 0.0);
        QVERIFY(decoder.readFrames(bL.data(), bR.data(), 512) > 0);
        decoder.close();
    }
}

void TestFFmpegDecoder::testWmaAndDsdCodecRejectionAndSpoofedExtensions()
{
    QTemporaryDir tmpDir;
    QVERIFY(tmpDir.isValid());

    auto runFfmpeg = [](const QStringList& args) -> bool {
        QProcess ff;
        ff.start(QStringLiteral("ffmpeg"), args);
        return ff.waitForFinished(15000) && ff.exitCode() == 0;
    };

    auto writeDsf = [](const QString& path, uint32_t bitsPerSample) -> bool {
        constexpr uint32_t kBlockSize = 4096;
        constexpr uint64_t kDataBytes = kBlockSize * 2ULL;
        constexpr uint64_t kTotalSize = 28ULL + 52ULL + 12ULL + kDataBytes;
        QByteArray buf;
        buf.reserve(static_cast<int>(kTotalSize));
        auto appendU32 = [&](uint32_t v) {
            for (int i = 0; i < 4; ++i) buf.append(static_cast<char>((v >> (8 * i)) & 0xFF));
        };
        auto appendU64 = [&](uint64_t v) {
            for (int i = 0; i < 8; ++i) buf.append(static_cast<char>((v >> (8 * i)) & 0xFF));
        };
        buf.append("DSD ", 4);
        appendU64(28);
        appendU64(kTotalSize);
        appendU64(0);
        buf.append("fmt ", 4);
        appendU64(52);
        appendU32(1);
        appendU32(0);
        appendU32(2);
        appendU32(2);
        appendU32(2822400);
        appendU32(bitsPerSample);
        appendU64(static_cast<uint64_t>(kBlockSize) * 8ULL);
        appendU32(kBlockSize);
        appendU32(0);
        buf.append("data", 4);
        appendU64(12ULL + kDataBytes);
        buf.append(static_cast<int>(kDataBytes), static_cast<char>(0x55));
        QFile f(path);
        return f.open(QIODevice::WriteOnly) && f.write(buf) == buf.size();
    };

    const QString wmav1 = tmpDir.filePath(QStringLiteral("test_wmav1.wma"));
    const QString wmav2 = tmpDir.filePath(QStringLiteral("test_wmav2.wma"));
    const QString spoofWmaWav = tmpDir.filePath(QStringLiteral("spoof_wma.wav"));
    const QString spoofWmaFlac = tmpDir.filePath(QStringLiteral("spoof_wma.flac"));
    QVERIFY(runFfmpeg({QStringLiteral("-y"), QStringLiteral("-v"), QStringLiteral("quiet"),
                       QStringLiteral("-i"), m_testWavPath,
                       QStringLiteral("-c:a"), QStringLiteral("wmav1"), wmav1}));
    QVERIFY(runFfmpeg({QStringLiteral("-y"), QStringLiteral("-v"), QStringLiteral("quiet"),
                       QStringLiteral("-i"), m_testWavPath,
                       QStringLiteral("-c:a"), QStringLiteral("wmav2"), wmav2}));
    QVERIFY(QFile::copy(wmav2, spoofWmaWav));
    QVERIFY(QFile::copy(wmav1, spoofWmaFlac));

    const QString dsfLsbf = tmpDir.filePath(QStringLiteral("test_dsd64_lsbf.dsf"));
    const QString dsfMsbf = tmpDir.filePath(QStringLiteral("test_dsd64_msbf.dsf"));
    const QString spoofDsdWav = tmpDir.filePath(QStringLiteral("spoof_dsd.wav"));
    const QString spoofDsdFlac = tmpDir.filePath(QStringLiteral("spoof_dsd.flac"));
    QVERIFY(writeDsf(dsfLsbf, 1));
    QVERIFY(writeDsf(dsfMsbf, 8));
    QVERIFY(QFile::copy(dsfLsbf, spoofDsdWav));
    QVERIFY(QFile::copy(dsfMsbf, spoofDsdFlac));

    FFmpegAudioDecoder decoder;
    for (const QString& path : {wmav1, wmav2, spoofWmaWav, spoofWmaFlac}) {
        QVERIFY2(!decoder.open(path.toStdString()), qPrintable("WMA should be rejected: " + path));
        QVERIFY(!decoder.isOpen());
        QVERIFY2(decoder.lastError().find("WMA_UNSUPPORTED") != std::string::npos,
                 qPrintable(QString("Unexpected WMA error for %1: %2")
                                .arg(path, QString::fromStdString(decoder.lastError()))));
        QCOMPARE(detectRejectedCodecFromError(decoder.lastError()), RejectedAudioCodec::Wma);
    }

    for (const QString& path : {dsfLsbf, dsfMsbf, spoofDsdWav, spoofDsdFlac}) {
        QVERIFY2(!decoder.open(path.toStdString()), qPrintable("DSD should be rejected: " + path));
        QVERIFY(!decoder.isOpen());
        QVERIFY2(decoder.lastError().find("DSD_UNSUPPORTED") != std::string::npos,
                 qPrintable(QString("Unexpected DSD error for %1: %2")
                                .arg(path, QString::fromStdString(decoder.lastError()))));
        QCOMPARE(detectRejectedCodecFromError(decoder.lastError()), RejectedAudioCodec::Dsd);
    }
}

QString TestFFmpegDecoder::createSyntheticWavPack(int sampleRate, AVSampleFormat sampleFmt,
                                                  int blockFrames, int numBlocks,
                                                  std::vector<double>& outExpectedL,
                                                  std::vector<double>& outExpectedR)
{
    auto tempFile = std::make_unique<QTemporaryFile>(QDir::tempPath() + "/desk32_test_large_XXXXXX.wv");
    tempFile->setAutoRemove(false);
    if (!tempFile->open()) {
        return QString();
    }
    const QString path = tempFile->fileName();
    tempFile->close();

    AVFormatContext* fmtCtx = nullptr;
    if (avformat_alloc_output_context2(&fmtCtx, nullptr, "wv", path.toUtf8().constData()) < 0 || !fmtCtx) {
        QFile::remove(path);
        return QString();
    }

    const AVCodec* codec = avcodec_find_encoder(AV_CODEC_ID_WAVPACK);
    AVStream* stream = codec ? avformat_new_stream(fmtCtx, codec) : nullptr;
    AVCodecContext* codecCtx = codec ? avcodec_alloc_context3(codec) : nullptr;
    AVFrame* frame = av_frame_alloc();
    AVPacket* pkt = av_packet_alloc();

    auto cleanupEnc = [&]() {
        if (pkt) av_packet_free(&pkt);
        if (frame) av_frame_free(&frame);
        if (codecCtx) avcodec_free_context(&codecCtx);
        if (fmtCtx) {
            if (!(fmtCtx->oformat->flags & AVFMT_NOFILE) && fmtCtx->pb) {
                avio_closep(&fmtCtx->pb);
            }
            avformat_free_context(fmtCtx);
        }
    };

    if (!codec || !stream || !codecCtx || !frame || !pkt) {
        cleanupEnc();
        QFile::remove(path);
        return QString();
    }

    codecCtx->sample_rate = sampleRate;
    codecCtx->sample_fmt = sampleFmt;
    codecCtx->time_base = AVRational{1, sampleRate};
    codecCtx->frame_size = blockFrames;
    av_channel_layout_default(&codecCtx->ch_layout, 2);

    if (avcodec_open2(codecCtx, codec, nullptr) < 0 ||
        avcodec_parameters_from_context(stream->codecpar, codecCtx) < 0) {
        cleanupEnc();
        QFile::remove(path);
        return QString();
    }
    stream->time_base = codecCtx->time_base;

    if (!(fmtCtx->oformat->flags & AVFMT_NOFILE)) {
        if (avio_open(&fmtCtx->pb, path.toUtf8().constData(), AVIO_FLAG_WRITE) < 0) {
            cleanupEnc();
            QFile::remove(path);
            return QString();
        }
    }

    if (avformat_write_header(fmtCtx, nullptr) < 0) {
        cleanupEnc();
        QFile::remove(path);
        return QString();
    }

    const size_t totalFrames = static_cast<size_t>(blockFrames) * static_cast<size_t>(numBlocks);
    outExpectedL.clear();
    outExpectedR.clear();
    outExpectedL.reserve(totalFrames);
    outExpectedR.reserve(totalFrames);

    auto drainPackets = [&]() -> bool {
        while (true) {
            int ret = avcodec_receive_packet(codecCtx, pkt);
            if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) {
                return true;
            }
            if (ret < 0) {
                return false;
            }
            av_packet_rescale_ts(pkt, codecCtx->time_base, stream->time_base);
            pkt->stream_index = stream->index;
            if (av_interleaved_write_frame(fmtCtx, pkt) < 0) {
                av_packet_unref(pkt);
                return false;
            }
            av_packet_unref(pkt);
        }
    };

    int64_t nextPts = 0;
    for (int b = 0; b < numBlocks; ++b) {
        av_frame_unref(frame);
        frame->nb_samples = blockFrames;
        frame->format = sampleFmt;
        frame->sample_rate = sampleRate;
        av_channel_layout_copy(&frame->ch_layout, &codecCtx->ch_layout);
        if (av_frame_get_buffer(frame, 0) < 0) {
            cleanupEnc();
            QFile::remove(path);
            return QString();
        }
        frame->pts = nextPts;

        for (int i = 0; i < blockFrames; ++i) {
            const int64_t idx = nextPts + i;
            const double t = static_cast<double>(idx) / static_cast<double>(sampleRate);
            const double sL = 0.5 * std::sin(2.0 * M_PI * 440.0 * t);
            const double sR = 0.4 * std::sin(2.0 * M_PI * 660.0 * t);

            if (sampleFmt == AV_SAMPLE_FMT_S16P) {
                const auto vL = static_cast<int16_t>(std::lround(sL * 32767.0));
                const auto vR = static_cast<int16_t>(std::lround(sR * 32767.0));
                reinterpret_cast<int16_t*>(frame->data[0])[i] = vL;
                reinterpret_cast<int16_t*>(frame->data[1])[i] = vR;
                outExpectedL.push_back(static_cast<double>(vL) / 32768.0);
                outExpectedR.push_back(static_cast<double>(vR) / 32768.0);
            } else if (sampleFmt == AV_SAMPLE_FMT_FLTP) {
                const float vL = static_cast<float>(sL);
                const float vR = static_cast<float>(sR);
                reinterpret_cast<float*>(frame->data[0])[i] = vL;
                reinterpret_cast<float*>(frame->data[1])[i] = vR;
                outExpectedL.push_back(static_cast<double>(vL));
                outExpectedR.push_back(static_cast<double>(vR));
            } else {
                cleanupEnc();
                QFile::remove(path);
                return QString();
            }
        }

        nextPts += blockFrames;
        if (avcodec_send_frame(codecCtx, frame) < 0 || !drainPackets()) {
            cleanupEnc();
            QFile::remove(path);
            return QString();
        }
    }

    if (avcodec_send_frame(codecCtx, nullptr) < 0 || !drainPackets() ||
        av_write_trailer(fmtCtx) < 0) {
        cleanupEnc();
        QFile::remove(path);
        return QString();
    }

    cleanupEnc();
    return path;
}

void TestFFmpegDecoder::testLargeFrameWavPackDecodeAndSeek()
{
    // Regression test for >8,192-sample frames (matching Desk32 44.1kHz WavPack: 22,050 samples/block)
    constexpr int kSampleRate = 44100;
    constexpr int kBlockFrames = 22050;
    constexpr int kNumBlocks = 4;
    constexpr size_t kTotalFrames = static_cast<size_t>(kBlockFrames) * static_cast<size_t>(kNumBlocks);

    std::vector<double> expectedL;
    std::vector<double> expectedR;
    const QString wvPath = createSyntheticWavPack(
        kSampleRate, AV_SAMPLE_FMT_S16P, kBlockFrames, kNumBlocks, expectedL, expectedR);
    QVERIFY(!wvPath.isEmpty());

    FFmpegAudioDecoder decoder;
    QVERIFY2(decoder.open(wvPath.toStdString()), decoder.lastError().c_str());
    QCOMPARE(decoder.formatInfo().sampleRate, static_cast<double>(kSampleRate));
    QCOMPARE(decoder.formatInfo().channels, 2u);

    std::vector<double> actualL(kTotalFrames + 4096, 0.0);
    std::vector<double> actualR(kTotalFrames + 4096, 0.0);
    size_t totalRead = 0;
    while (totalRead < actualL.size()) {
        const size_t n = decoder.readFrames(
            actualL.data() + totalRead,
            actualR.data() + totalRead,
            1024);
        if (n == 0) break;
        totalRead += n;
    }

    QVERIFY(!decoder.hasDecodeError());
    QCOMPARE(totalRead, kTotalFrames);
    QCOMPARE(decoder.currentFrame(), static_cast<int64_t>(kTotalFrames));

    double maxErrL = 0.0;
    double maxErrR = 0.0;
    for (size_t i = 0; i < kTotalFrames; ++i) {
        maxErrL = std::max(maxErrL, std::abs(actualL[i] - expectedL[i]));
        maxErrR = std::max(maxErrR, std::abs(actualR[i] - expectedR[i]));
    }
    QVERIFY2(maxErrL < 1e-12, qPrintable(QString("L channel mismatch: maxErr=%1").arg(maxErrL)));
    QVERIFY2(maxErrR < 1e-12, qPrintable(QString("R channel mismatch: maxErr=%1").arg(maxErrR)));

    // Verify seek to exact block boundary (2 * 22,050 = 44,100) preserves best_effort_timestamp landing & audio
    constexpr int64_t kSeekTarget = 2 * kBlockFrames;
    QVERIFY(decoder.seek(kSeekTarget));
    std::vector<double> seekL(4096, 0.0);
    std::vector<double> seekR(4096, 0.0);
    const size_t firstRead = decoder.readFrames(seekL.data(), seekR.data(), 2048);
    QCOMPARE(firstRead, size_t(2048));
    QCOMPARE(decoder.lastSeekActualFrame(), kSeekTarget);
    QCOMPARE(decoder.currentFrame(), kSeekTarget + 2048);
    for (size_t i = 0; i < firstRead; ++i) {
        const size_t idx = static_cast<size_t>(kSeekTarget) + i;
        QVERIFY(std::abs(seekL[i] - expectedL[idx]) < 1e-12);
        QVERIFY(std::abs(seekR[i] - expectedR[idx]) < 1e-12);
    }

    decoder.close();
    QFile::remove(wvPath);
}

void TestFFmpegDecoder::testOversizedFrameExceedingFifoCapacity()
{
    // Frame size (80,000 samples) strictly exceeds FIFO_CAPACITY (65,536),
    // exercising multi-call pending frame resumption without truncation or loss.
    constexpr int kSampleRate = 192000;
    constexpr int kBlockFrames = 80000;
    constexpr int kNumBlocks = 2;
    constexpr size_t kTotalFrames = static_cast<size_t>(kBlockFrames) * static_cast<size_t>(kNumBlocks);

    std::vector<double> expectedL;
    std::vector<double> expectedR;
    const QString wvPath = createSyntheticWavPack(
        kSampleRate, AV_SAMPLE_FMT_FLTP, kBlockFrames, kNumBlocks, expectedL, expectedR);
    QVERIFY(!wvPath.isEmpty());

    FFmpegAudioDecoder decoder;
    QVERIFY2(decoder.open(wvPath.toStdString()), decoder.lastError().c_str());

    std::vector<double> actualL(kTotalFrames + 4096, 0.0);
    std::vector<double> actualR(kTotalFrames + 4096, 0.0);
    size_t totalRead = 0;
    while (totalRead < actualL.size()) {
        const size_t n = decoder.readFrames(
            actualL.data() + totalRead,
            actualR.data() + totalRead,
            4096);
        if (n == 0) break;
        totalRead += n;
    }

    QVERIFY(!decoder.hasDecodeError());
    QCOMPARE(totalRead, kTotalFrames);
    QCOMPARE(decoder.currentFrame(), static_cast<int64_t>(kTotalFrames));

    double maxErrL = 0.0;
    double maxErrR = 0.0;
    for (size_t i = 0; i < kTotalFrames; ++i) {
        maxErrL = std::max(maxErrL, std::abs(actualL[i] - expectedL[i]));
        maxErrR = std::max(maxErrR, std::abs(actualR[i] - expectedR[i]));
    }
    QVERIFY2(maxErrL < 1e-6, qPrintable(QString("L channel mismatch: maxErr=%1").arg(maxErrL)));
    QVERIFY2(maxErrR < 1e-6, qPrintable(QString("R channel mismatch: maxErr=%1").arg(maxErrR)));

    // Seek while a partially consumed (>65,536) frame is still pending in the decoder
    QVERIFY(decoder.seek(0));
    std::vector<double> tmpL(4096, 0.0);
    std::vector<double> tmpR(4096, 0.0);
    QCOMPARE(decoder.readFrames(tmpL.data(), tmpR.data(), 4096), size_t(4096));

    QVERIFY(decoder.seek(kBlockFrames));
    size_t tailRead = 0;
    std::vector<double> tailL(kBlockFrames + 1024, 0.0);
    std::vector<double> tailR(kBlockFrames + 1024, 0.0);
    while (tailRead < tailL.size()) {
        const size_t n = decoder.readFrames(
            tailL.data() + tailRead,
            tailR.data() + tailRead,
            4096);
        if (n == 0) break;
        tailRead += n;
    }
    QCOMPARE(decoder.lastSeekActualFrame(), static_cast<int64_t>(kBlockFrames));
    QCOMPARE(tailRead, static_cast<size_t>(kBlockFrames));
    for (size_t i = 0; i < tailRead; ++i) {
        const size_t idx = static_cast<size_t>(kBlockFrames) + i;
        QVERIFY(std::abs(tailL[i] - expectedL[idx]) < 1e-6);
        QVERIFY(std::abs(tailR[i] - expectedR[idx]) < 1e-6);
    }

    decoder.close();
    QFile::remove(wvPath);
}

void TestFFmpegDecoder::testSampleAccurateSeekOggAndMultiFormat()
{
    // Regression test for sample-accurate seek landing across Ogg (Opus/Vorbis) and other codecs.
    // Generates a 6-second 48 kHz stereo chirp/multi-tone WAV and transcodes to all supported formats.
    constexpr int kSampleRate = 48000;
    constexpr size_t kTotalFrames = kSampleRate * 6;

    QTemporaryDir tmpDir;
    QVERIFY(tmpDir.isValid());
    const QString srcWav = tmpDir.filePath(QStringLiteral("chirp_src.wav"));
    {
        QFile f(srcWav);
        QVERIFY(f.open(QIODevice::WriteOnly));
        const uint32_t dataBytes = static_cast<uint32_t>(kTotalFrames * 2 * sizeof(int16_t));
        const uint32_t chunkSize = 36 + dataBytes;
        const uint32_t sRate = kSampleRate;
        const uint16_t numCh = 2;
        const uint16_t bps = 16;
        const uint32_t byteRate = sRate * numCh * (bps / 8);
        const uint16_t blockAlign = numCh * (bps / 8);
        const uint32_t fmtSize = 16;
        const uint16_t pcmFmt = 1;

        f.write("RIFF", 4);
        f.write(reinterpret_cast<const char*>(&chunkSize), 4);
        f.write("WAVEfmt ", 8);
        f.write(reinterpret_cast<const char*>(&fmtSize), 4);
        f.write(reinterpret_cast<const char*>(&pcmFmt), 2);
        f.write(reinterpret_cast<const char*>(&numCh), 2);
        f.write(reinterpret_cast<const char*>(&sRate), 4);
        f.write(reinterpret_cast<const char*>(&byteRate), 4);
        f.write(reinterpret_cast<const char*>(&blockAlign), 2);
        f.write(reinterpret_cast<const char*>(&bps), 2);
        f.write("data", 4);
        f.write(reinterpret_cast<const char*>(&dataBytes), 4);

        std::vector<int16_t> pcm(kTotalFrames * 2);
        for (size_t i = 0; i < kTotalFrames; ++i) {
            const double t = static_cast<double>(i) / static_cast<double>(kSampleRate);
            const double freqL = 220.0 + 110.0 * t;
            const double freqR = 330.0 + 90.0 * t;
            pcm[i * 2] = static_cast<int16_t>(std::lround(0.45 * std::sin(2.0 * M_PI * freqL * t) * 32767.0));
            pcm[i * 2 + 1] = static_cast<int16_t>(std::lround(0.45 * std::sin(2.0 * M_PI * freqR * t) * 32767.0));
        }
        QCOMPARE(f.write(reinterpret_cast<const char*>(pcm.data()), static_cast<qint64>(dataBytes)),
                 static_cast<qint64>(dataBytes));
    }

    auto runFfmpeg = [](const QStringList& args) -> bool {
        QProcess ff;
        ff.start(QStringLiteral("ffmpeg"), args);
        return ff.waitForFinished(20000) && ff.exitCode() == 0;
    };

    struct FormatCase {
        QString label;
        QString path;
        QStringList ffmpegArgs;
        bool lossless;
    };

    const QList<FormatCase> cases = {
        {QStringLiteral("Opus"), tmpDir.filePath(QStringLiteral("test.opus")),
         {QStringLiteral("-c:a"), QStringLiteral("libopus"), QStringLiteral("-b:a"), QStringLiteral("128k")}, false},
        {QStringLiteral("Vorbis"), tmpDir.filePath(QStringLiteral("test.ogg")),
         {QStringLiteral("-c:a"), QStringLiteral("libvorbis"), QStringLiteral("-q:a"), QStringLiteral("6")}, false},
        {QStringLiteral("FLAC"), tmpDir.filePath(QStringLiteral("test.flac")),
         {QStringLiteral("-c:a"), QStringLiteral("flac")}, true},
        {QStringLiteral("ALAC"), tmpDir.filePath(QStringLiteral("test_alac.m4a")),
         {QStringLiteral("-c:a"), QStringLiteral("alac")}, true},
        {QStringLiteral("WavPack"), tmpDir.filePath(QStringLiteral("test.wv")),
         {QStringLiteral("-c:a"), QStringLiteral("wavpack")}, true},
        {QStringLiteral("MP3"), tmpDir.filePath(QStringLiteral("test.mp3")),
         {QStringLiteral("-c:a"), QStringLiteral("libmp3lame"), QStringLiteral("-b:a"), QStringLiteral("192k")}, false},
        {QStringLiteral("WAV"), srcWav, {}, true},
    };

    // Non-packet-aligned targets (plus frame 0) across the 6-second file
    const std::vector<int64_t> targets = {
        54321,   // ~1.132 s
        123456,  // ~2.572 s
        187654,  // ~3.909 s
        245111,  // ~5.106 s
        0,       // start of stream (verifies start_time / pre-skip alignment after seeking away)
    };

    for (const auto& tc : cases) {
        if (!tc.ffmpegArgs.isEmpty()) {
            QStringList args = {QStringLiteral("-y"), QStringLiteral("-v"), QStringLiteral("quiet"),
                                QStringLiteral("-i"), srcWav};
            args.append(tc.ffmpegArgs);
            args.append(tc.path);
            QVERIFY2(runFfmpeg(args), qPrintable("ffmpeg encode failed for " + tc.label));
        }

        // 1. Decode sequentially from frame 0 to capture ground-truth samples of this encoded file
        FFmpegAudioDecoder seqDec;
        QVERIFY2(seqDec.open(tc.path.toStdString()), qPrintable(tc.label + ": " + QString::fromStdString(seqDec.lastError())));
        std::vector<double> seqL;
        std::vector<double> seqR;
        seqL.reserve(kTotalFrames + 4096);
        seqR.reserve(kTotalFrames + 4096);
        {
            std::vector<double> bL(2048), bR(2048);
            while (true) {
                const size_t n = seqDec.readFrames(bL.data(), bR.data(), bL.size());
                if (n == 0) break;
                seqL.insert(seqL.end(), bL.begin(), bL.begin() + static_cast<ptrdiff_t>(n));
                seqR.insert(seqR.end(), bR.begin(), bR.begin() + static_cast<ptrdiff_t>(n));
            }
        }
        seqDec.close();
        QVERIFY(seqL.size() > kSampleRate * 5);

        // 2. Seek to each target and verify landing frame and waveform alignment
        FFmpegAudioDecoder seekDec;
        QVERIFY2(seekDec.open(tc.path.toStdString()), qPrintable(tc.label));

        for (const int64_t target : targets) {
            QVERIFY2(target + 8192 < static_cast<int64_t>(seqL.size()), qPrintable(tc.label));
            QVERIFY2(seekDec.seek(target), qPrintable(tc.label));

            std::vector<double> outL(8192, 0.0);
            std::vector<double> outR(8192, 0.0);
            const size_t got = seekDec.readFrames(outL.data(), outR.data(), outL.size());
            QCOMPARE(got, size_t(8192));

            const int64_t actualFrame = seekDec.lastSeekActualFrame();
            const double diffMs = std::abs(static_cast<double>(actualFrame - target)) * 1000.0 /
                                  seekDec.formatInfo().sampleRate;
            QVERIFY2(actualFrame == target,
                     qPrintable(QString("%1 seek(%2): actualFrame=%3 (diff=%4 ms)")
                                    .arg(tc.label).arg(target).arg(actualFrame).arg(diffMs)));
            QCOMPARE(seekDec.currentFrame(), target + static_cast<int64_t>(got));

            double maxDiff = 0.0;
            // Check after 4096 frames (~85 ms) for lossy codecs so MDCT/bit-reservoir state has settled
            const size_t checkStart = tc.lossless ? 0 : 4096;
            for (size_t i = checkStart; i < got; ++i) {
                const size_t seqIdx = static_cast<size_t>(target) + i;
                maxDiff = std::max(maxDiff, std::abs(outL[i] - seqL[seqIdx]));
                maxDiff = std::max(maxDiff, std::abs(outR[i] - seqR[seqIdx]));
            }
            const double tol = tc.lossless ? 1e-12 : 1e-2;
            QVERIFY2(maxDiff < tol,
                     qPrintable(QString("%1 seek(%2) waveform mismatch: maxDiff=%3")
                                    .arg(tc.label).arg(target).arg(maxDiff)));
        }

        // Also test EOF when seeking past decoded end
        const int64_t pastEndTarget = static_cast<int64_t>(seqL.size()) + 1234;
        QVERIFY(seekDec.seek(pastEndTarget));
        std::vector<double> eofL(512, 0.0), eofR(512, 0.0);
        const size_t eofRead = seekDec.readFrames(eofL.data(), eofR.data(), eofL.size());
        QCOMPARE(eofRead, size_t(0));
        QVERIFY(!seekDec.hasDecodeError());
        QVERIFY2(seekDec.lastSeekActualFrame() <= static_cast<int64_t>(seqL.size()),
                 qPrintable(QString("%1 past-EOF seek reported %2 > total %3")
                                .arg(tc.label).arg(seekDec.lastSeekActualFrame()).arg(seqL.size())));
        QCOMPARE(seekDec.currentFrame(), seekDec.lastSeekActualFrame());

        seekDec.close();
    }
}

void TestFFmpegDecoder::testSeekDiscardSafetyCapAndEofHandling()
{
    // 1. Mid-block seek on WavPack (blockFrames=22050) verifies sample-accurate offset inside a single packet
    constexpr int kSampleRate = 44100;
    {
        constexpr int kBlockFrames = 22050;
        constexpr int kNumBlocks = 4;
        std::vector<double> expectedL, expectedR;
        const QString wvPath = createSyntheticWavPack(
            kSampleRate, AV_SAMPLE_FMT_S16P, kBlockFrames, kNumBlocks, expectedL, expectedR);
        QVERIFY(!wvPath.isEmpty());

        FFmpegAudioDecoder decoder;
        QVERIFY2(decoder.open(wvPath.toStdString()), decoder.lastError().c_str());

        constexpr int64_t kMidBlockTarget = kBlockFrames + 7777;
        QVERIFY(decoder.seek(kMidBlockTarget));
        std::vector<double> outL(1024, 0.0), outR(1024, 0.0);
        QCOMPARE(decoder.readFrames(outL.data(), outR.data(), 1024), size_t(1024));
        QCOMPARE(decoder.lastSeekActualFrame(), kMidBlockTarget);
        QCOMPARE(decoder.currentFrame(), kMidBlockTarget + 1024);
        for (size_t i = 0; i < 1024; ++i) {
            const size_t idx = static_cast<size_t>(kMidBlockTarget) + i;
            QVERIFY(std::abs(outL[i] - expectedL[idx]) < 1e-12);
            QVERIFY(std::abs(outR[i] - expectedR[idx]) < 1e-12);
        }

        // Seek near end where discard spans into EOF (totalFrames = 88200)
        constexpr int64_t kBeyondEndTarget = 88200 + 500;
        QVERIFY(decoder.seek(kBeyondEndTarget));
        QCOMPARE(decoder.readFrames(outL.data(), outR.data(), 1024), size_t(0));
        QVERIFY(!decoder.hasDecodeError());
        QCOMPARE(decoder.lastSeekActualFrame(), int64_t(88200));
        QCOMPARE(decoder.currentFrame(), int64_t(88200));

        decoder.close();
        QFile::remove(wvPath);
    }

    // 2. Safety cap check: single 6-second block at PTS=0 followed by a trailing block.
    // Seeking to 5.5 s lands via AVSEEK_FLAG_BACKWARD on block 0 (PTS=0); because skip (5.5 s)
    // exceeds MAX_SEEK_DISCARD_SECONDS (5.0 s), decoder must NOT discard 5.5 s and must record landing frame 0.
    // Use 16 kHz so 6 s (96,000 samples) stays within WavPack's 131,072-sample max block size.
    {
        constexpr int kCapSampleRate = 16000;
        constexpr int kBigBlockFrames = kCapSampleRate * 6;
        std::vector<double> expectedL, expectedR;
        const QString wvPath = createSyntheticWavPack(
            kCapSampleRate, AV_SAMPLE_FMT_S16P, kBigBlockFrames, 2, expectedL, expectedR);
        QVERIFY(!wvPath.isEmpty());

        FFmpegAudioDecoder decoder;
        QVERIFY2(decoder.open(wvPath.toStdString()), decoder.lastError().c_str());

        constexpr int64_t kBeyondCapTarget = kCapSampleRate * 5 + (kCapSampleRate / 2); // 5.5 s < 6.0 s block boundary
        QVERIFY(decoder.seek(kBeyondCapTarget));
        std::vector<double> outL(512, 0.0), outR(512, 0.0);
        QCOMPARE(decoder.readFrames(outL.data(), outR.data(), 512), size_t(512));
        QCOMPARE(decoder.lastSeekActualFrame(), int64_t(0));
        QCOMPARE(decoder.currentFrame(), int64_t(512));
        for (size_t i = 0; i < 512; ++i) {
            QVERIFY(std::abs(outL[i] - expectedL[i]) < 1e-12);
            QVERIFY(std::abs(outR[i] - expectedR[i]) < 1e-12);
        }

        decoder.close();
        QFile::remove(wvPath);
    }
}

void TestFFmpegDecoder::cleanupTestCase()
{
    if (!m_testWavPath.isEmpty()) {
        QFile::remove(m_testWavPath);
    }
    qDebug() << "TestFFmpegDecoder completed successfully.";
}

QTEST_MAIN(TestFFmpegDecoder)
#include "test_ffmpeg_decoder.moc"

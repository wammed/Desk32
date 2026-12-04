#include <QTest>
#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QQmlApplicationEngine>
#include <QQmlComponent>
#include <QQuickItem>
#include <QQuickItemGrabResult>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QUrl>
#include <QCryptographicHash>
#include <atomic>
#include <cmath>
#include <cstring>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/frame.h>
#include <libavutil/samplefmt.h>
}

#include "core/EngineController.hpp"
#include "core/LanguageManager.hpp"
#include "core/SettingsManager.hpp"
#include "core/ShutdownController.hpp"
#include "core/log/LogService.hpp"
#include "engine/metadata/TrackMetadata.hpp"
#include "engine/render/RenderEngine.hpp"
#include "engine/render/RenderFormatConverter.hpp"
#include "engine/render/WavFileWriter.hpp"
#include "engine/workspace/WorkspaceManager.hpp"

using namespace desk32::engine::render;
using namespace desk32::engine::metadata;
using namespace desk32::engine::workspace;
using namespace desk32::core;

namespace {

bool waitForRenderIdle(RenderEngine& engine, int timeoutMs = 30000) {
    QElapsedTimer timer;
    timer.start();
    while (!engine.isIdle()) {
        if (timer.elapsed() > timeoutMs) {
            engine.cancelAllRenders();
            return false;
        }
        QTest::qWait(10);
    }
    QCoreApplication::processEvents();
    return true;
}

QByteArray fileSha256(const QString& path) {
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) return {};
    QCryptographicHash h(QCryptographicHash::Sha256);
    h.addData(&f);
    return h.result();
}

/// Generate deterministic stereo float32 test master covering full dynamic range,
/// low-level dither region, and non-power-of-two length (tests final partial encoder frame).
void generateTestStereoFloat32(size_t frames, double sampleRate,
                               std::vector<float>& outInterleaved) {
    outInterleaved.resize(frames * 2);
    for (size_t i = 0; i < frames; ++i) {
        const double t = static_cast<double>(i) / sampleRate;
        double l = 0.55 * std::sin(2.0 * M_PI * 440.0 * t)
                 + 0.20 * std::sin(2.0 * M_PI * 1318.5 * t)
                 + 0.00015 * std::sin(2.0 * M_PI * 97.0 * t);
        double r = 0.48 * std::cos(2.0 * M_PI * 554.37 * t)
                 + 0.25 * std::sin(2.0 * M_PI * 2093.0 * t)
                 - 0.00012 * std::cos(2.0 * M_PI * 63.0 * t);
        if (i == 17) { l = 0.99999; r = -0.99999; }
        if (i == 503) { l = 0.0; r = -0.00003; }
        outInterleaved[i * 2] = static_cast<float>(std::clamp(l, -1.0, 1.0));
        outInterleaved[i * 2 + 1] = static_cast<float>(std::clamp(r, -1.0, 1.0));
    }
}

bool writeFloat32Wav(const QString& path, uint32_t sampleRate,
                     const std::vector<float>& interleaved) {
    const size_t frames = interleaved.size() / 2;
    std::vector<double> l(frames), r(frames);
    for (size_t i = 0; i < frames; ++i) {
        l[i] = static_cast<double>(interleaved[i * 2]);
        r[i] = static_cast<double>(interleaved[i * 2 + 1]);
    }
    WavFileWriter w;
    if (!w.open(path, static_cast<double>(sampleRate), WavBitDepth::Float32)) return false;
    if (!w.writeBlock(l.data(), r.data(), frames, false)) return false;
    return w.close();
}

bool readFloat32WavSamples(const QString& path, uint16_t& outFormatTag,
                           uint16_t& outBitsPerSample, uint16_t& outChannels,
                           uint32_t& outSampleRate, std::vector<float>& outInterleaved) {
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) return false;
    QByteArray data = f.readAll();
    if (data.size() < 44) return false;
    if (std::memcmp(data.constData(), "RIFF", 4) != 0 ||
        std::memcmp(data.constData() + 8, "WAVE", 4) != 0) {
        return false;
    }
    std::memcpy(&outFormatTag, data.constData() + 20, 2);
    std::memcpy(&outChannels, data.constData() + 22, 2);
    std::memcpy(&outSampleRate, data.constData() + 24, 4);
    std::memcpy(&outBitsPerSample, data.constData() + 34, 2);
    uint32_t dataSize = 0;
    std::memcpy(&dataSize, data.constData() + 40, 4);
    if (44 + static_cast<qsizetype>(dataSize) > data.size()) return false;
    const size_t count = dataSize / sizeof(float);
    outInterleaved.resize(count);
    std::memcpy(outInterleaved.data(), data.constData() + 44, count * sizeof(float));
    return true;
}

struct DecodedRawAudio {
    int sampleRate = 0;
    int channels = 0;
    int bitsPerRawSample = 0;
    AVSampleFormat sampleFmt = AV_SAMPLE_FMT_NONE;
    std::vector<int16_t> s16Interleaved;
    std::vector<int32_t> s24Interleaved; // signed 24-bit values in [-8388608, 8388607]
    std::vector<float> fltInterleaved;
};

/// Decode an encoded audio file with FFmpeg WITHOUT SwrContext to inspect raw lossless samples.
bool decodeRawWithFFmpeg(const QString& path, DecodedRawAudio& out, QString& outErr) {
    AVFormatContext* fmtCtx = nullptr;
    const QByteArray p = QFile::encodeName(path);
    if (avformat_open_input(&fmtCtx, p.constData(), nullptr, nullptr) < 0) {
        outErr = "avformat_open_input failed";
        return false;
    }
    auto closeFmt = [&]() { avformat_close_input(&fmtCtx); };
    if (avformat_find_stream_info(fmtCtx, nullptr) < 0) {
        closeFmt();
        outErr = "avformat_find_stream_info failed";
        return false;
    }
    int streamIdx = -1;
    for (unsigned int i = 0; i < fmtCtx->nb_streams; ++i) {
        if (fmtCtx->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) {
            streamIdx = static_cast<int>(i);
            break;
        }
    }
    if (streamIdx < 0) {
        closeFmt();
        outErr = "no audio stream";
        return false;
    }
    AVStream* st = fmtCtx->streams[streamIdx];
    const AVCodec* dec = avcodec_find_decoder(st->codecpar->codec_id);
    if (!dec) {
        closeFmt();
        outErr = "decoder not found";
        return false;
    }
    AVCodecContext* codecCtx = avcodec_alloc_context3(dec);
    avcodec_parameters_to_context(codecCtx, st->codecpar);
    if (avcodec_open2(codecCtx, dec, nullptr) < 0) {
        avcodec_free_context(&codecCtx);
        closeFmt();
        outErr = "avcodec_open2 failed";
        return false;
    }

    out.sampleRate = codecCtx->sample_rate;
    out.channels = codecCtx->ch_layout.nb_channels;
    out.bitsPerRawSample = codecCtx->bits_per_raw_sample;
    out.sampleFmt = codecCtx->sample_fmt;

    AVPacket* pkt = av_packet_alloc();
    AVFrame* frm = av_frame_alloc();

    auto consumeFrame = [&]() {
        const int n = frm->nb_samples;
        if (frm->format == AV_SAMPLE_FMT_S16) {
            const auto* src = reinterpret_cast<const int16_t*>(frm->data[0]);
            out.s16Interleaved.insert(out.s16Interleaved.end(), src, src + n * 2);
        } else if (frm->format == AV_SAMPLE_FMT_S16P) {
            const auto* l = reinterpret_cast<const int16_t*>(frm->data[0]);
            const auto* r = reinterpret_cast<const int16_t*>(frm->data[1]);
            for (int i = 0; i < n; ++i) {
                out.s16Interleaved.push_back(l[i]);
                out.s16Interleaved.push_back(r[i]);
            }
        } else if (frm->format == AV_SAMPLE_FMT_S32) {
            const auto* src = reinterpret_cast<const int32_t*>(frm->data[0]);
            for (int i = 0; i < n * 2; ++i) {
                // Arithmetic right shift by 8 recovers exact signed 24-bit sample
                out.s24Interleaved.push_back(src[i] >> 8);
            }
        } else if (frm->format == AV_SAMPLE_FMT_S32P) {
            const auto* l = reinterpret_cast<const int32_t*>(frm->data[0]);
            const auto* r = reinterpret_cast<const int32_t*>(frm->data[1]);
            for (int i = 0; i < n; ++i) {
                out.s24Interleaved.push_back(l[i] >> 8);
                out.s24Interleaved.push_back(r[i] >> 8);
            }
        } else if (frm->format == AV_SAMPLE_FMT_FLT) {
            const auto* src = reinterpret_cast<const float*>(frm->data[0]);
            out.fltInterleaved.insert(out.fltInterleaved.end(), src, src + n * 2);
        } else if (frm->format == AV_SAMPLE_FMT_FLTP) {
            const auto* l = reinterpret_cast<const float*>(frm->data[0]);
            const auto* r = reinterpret_cast<const float*>(frm->data[1]);
            for (int i = 0; i < n; ++i) {
                out.fltInterleaved.push_back(l[i]);
                out.fltInterleaved.push_back(r[i]);
            }
        }
    };

    while (av_read_frame(fmtCtx, pkt) >= 0) {
        if (pkt->stream_index == streamIdx) {
            if (avcodec_send_packet(codecCtx, pkt) >= 0) {
                while (avcodec_receive_frame(codecCtx, frm) == 0) {
                    consumeFrame();
                    av_frame_unref(frm);
                }
            }
        }
        av_packet_unref(pkt);
    }
    avcodec_send_packet(codecCtx, nullptr);
    while (avcodec_receive_frame(codecCtx, frm) == 0) {
        consumeFrame();
        av_frame_unref(frm);
    }

    av_frame_free(&frm);
    av_packet_free(&pkt);
    avcodec_free_context(&codecCtx);
    closeFmt();
    return true;
}

/// Create a tiny silent FLAC file representing a long duration (e.g. 50 minutes at 48 kHz)
/// so preflight 4 GiB intermediate float32 WAV limit can be tested instantaneously.
bool createLongSilentFlac(const QString& path, int sampleRate, int durationSeconds) {
    AVFormatContext* fmtCtx = nullptr;
    const QByteArray p = QFile::encodeName(path);
    if (avformat_alloc_output_context2(&fmtCtx, nullptr, "flac", p.constData()) < 0 || !fmtCtx) {
        return false;
    }
    const AVCodec* enc = avcodec_find_encoder(AV_CODEC_ID_FLAC);
    if (!enc) { avformat_free_context(fmtCtx); return false; }
    AVStream* st = avformat_new_stream(fmtCtx, nullptr);
    AVCodecContext* ctx = avcodec_alloc_context3(enc);
    av_channel_layout_default(&ctx->ch_layout, 2);
    ctx->sample_rate = sampleRate;
    ctx->sample_fmt = AV_SAMPLE_FMT_S16;
    ctx->bits_per_raw_sample = 16;
    ctx->time_base = AVRational{1, sampleRate};
    ctx->compression_level = 0;
    if (avcodec_open2(ctx, enc, nullptr) < 0) {
        avcodec_free_context(&ctx);
        avformat_free_context(fmtCtx);
        return false;
    }
    avcodec_parameters_from_context(st->codecpar, ctx);
    st->time_base = ctx->time_base;
    if (avio_open(&fmtCtx->pb, p.constData(), AVIO_FLAG_WRITE) < 0) {
        avcodec_free_context(&ctx);
        avformat_free_context(fmtCtx);
        return false;
    }
    if (avformat_write_header(fmtCtx, nullptr) < 0) {
        avio_closep(&fmtCtx->pb);
        avcodec_free_context(&ctx);
        avformat_free_context(fmtCtx);
        return false;
    }

    AVFrame* frm = av_frame_alloc();
    AVPacket* pkt = av_packet_alloc();
    const int frameSize = ctx->frame_size > 0 ? ctx->frame_size : 4096;
    const int64_t totalSamples = static_cast<int64_t>(sampleRate) * durationSeconds;
    int64_t written = 0;
    while (written < totalSamples) {
        const int n = static_cast<int>(std::min<int64_t>(frameSize, totalSamples - written));
        av_frame_unref(frm);
        frm->nb_samples = n;
        frm->format = ctx->sample_fmt;
        frm->sample_rate = ctx->sample_rate;
        av_channel_layout_copy(&frm->ch_layout, &ctx->ch_layout);
        av_frame_get_buffer(frm, 0);
        std::memset(frm->data[0], 0, static_cast<size_t>(n) * 2 * sizeof(int16_t));
        frm->pts = written;
        written += n;
        avcodec_send_frame(ctx, frm);
        while (avcodec_receive_packet(ctx, pkt) == 0) {
            av_packet_rescale_ts(pkt, ctx->time_base, st->time_base);
            pkt->stream_index = st->index;
            av_interleaved_write_frame(fmtCtx, pkt);
            av_packet_unref(pkt);
        }
    }
    avcodec_send_frame(ctx, nullptr);
    while (avcodec_receive_packet(ctx, pkt) == 0) {
        av_packet_rescale_ts(pkt, ctx->time_base, st->time_base);
        pkt->stream_index = st->index;
        av_interleaved_write_frame(fmtCtx, pkt);
        av_packet_unref(pkt);
    }
    av_write_trailer(fmtCtx);
    avio_closep(&fmtCtx->pb);
    av_frame_free(&frm);
    av_packet_free(&pkt);
    avcodec_free_context(&ctx);
    avformat_free_context(fmtCtx);
    return QFileInfo::exists(path);
}

} // namespace

class TestRenderFormatConversion : public QObject {
    Q_OBJECT

private slots:
    void initTestCase();
    void cleanupTestCase();
    void cleanup();

    void testFormatConverterLosslessBitExactInt16AndInt24();
    void testFormatConverterWavPackFloat32BitExactAndConstraints();
    void testNoDoubleQuantizationAndIntermediateFloat32();
    void testWavRegressionBitIdentical();
    void testConversionFailureAndCancelRollback();
    void testAlbumSequentialCleanupAndMidTrackFailureRollback();
    void testRf64AutoSwitchDirectAndIntermediateConversionAndRollback();
    void testAuditionAllRenderedFormats();
    void testQmlStartupLogoAndRenderPanelInterlock();
    void testControllerPresetApplyAllFormatsBitIdentical();
    void testControllerGlobalPresetAndSessionRestoreAllFormats();
    void testSyncOffSemanticsAndSetterTemplateSync();
    void testQmlRenderPanelEndToEndAllFormatsWithPeq();
    void testSection3ExactReproAndDitherAndDigestLogs();
    void testDspDiffStatsMatchWrittenAudioAcrossClampedOutputs();

private:
    std::unique_ptr<QTemporaryDir> m_tempDir;
    std::unique_ptr<QQmlEngine> m_qmlEngine;
};

void TestRenderFormatConversion::initTestCase() {
    m_tempDir = std::make_unique<QTemporaryDir>();
    QVERIFY(m_tempDir->isValid());
    desk32::core::log::LogService::instance().start(m_tempDir->filePath("test_log.sqlite"));
    WorkspaceManager::instance().setConfigFilePathForTesting(m_tempDir->filePath("test_workspaces.json"));
    WorkspaceManager::instance().resetForTesting();
    EngineController::instance().presetManager().setCustomRootPath(m_tempDir->filePath("test_presets"));
    QQuickStyle::setStyle(QStringLiteral("Basic"));
    qmlRegisterSingletonInstance("Desk32.Core", 1, 0, "SettingsManager", &SettingsManager::instance());
    qmlRegisterSingletonInstance("Desk32.Core", 1, 0, "LanguageManager", &LanguageManager::instance());
    qmlRegisterSingletonInstance("Desk32.Core", 1, 0, "EngineController", &EngineController::instance());
    qmlRegisterSingletonInstance("Desk32.Core", 1, 0, "LogService", &desk32::core::log::LogService::instance());
    qmlRegisterSingletonInstance("Desk32.Core", 1, 0, "WorkspaceManager", &WorkspaceManager::instance());
    qmlRegisterSingletonInstance("Desk32.Core", 1, 0, "ShutdownController", &ShutdownController::instance());
    // Share a single QQmlEngine across test slots (mirrors main.cpp & test_output_device_ui.cpp
    // and avoids repeated QQmlThread/QQuickWindow creation under TSan).
    m_qmlEngine = std::make_unique<QQmlEngine>();
}

void TestRenderFormatConversion::cleanupTestCase() {
    m_qmlEngine.reset();
    if (auto* out = EngineController::instance().audioOutput()) {
        out->shutdown();
    }
    EngineController::instance().presetManager().setCustomRootPath(QString());
    RenderEngine::instance().clearTestConvertHook();
    RenderEngine::instance().clearTestTaskHook();
    WorkspaceManager::instance().closeWorkspaceForShutdown();
    desk32::core::log::LogService::instance().stop();
}

void TestRenderFormatConversion::cleanup() {
    RenderEngine::instance().clearTestConvertHook();
    RenderEngine::instance().clearTestTaskHook();
    waitForRenderIdle(RenderEngine::instance(), 10000);
    RenderEngine::instance().resetTaskInfo();
}

void TestRenderFormatConversion::testFormatConverterLosslessBitExactInt16AndInt24() {
    constexpr uint32_t kRate = 48000;
    constexpr size_t kFrames = 10007; // intentionally non-multiple of 4096/4608
    std::vector<float> masterFloat;
    generateTestStereoFloat32(kFrames, kRate, masterFloat);

    const QString masterWav = m_tempDir->filePath("master_float32.wav");
    QVERIFY(writeFloat32Wav(masterWav, kRate, masterFloat));

    struct Case {
        RenderOutputFormat fmt;
        RenderBitDepth depth;
        bool dither;
        const char* ext;
        const char* expectedEncoder;
    };
    const std::vector<Case> cases = {
        {RenderOutputFormat::Flac,    RenderBitDepth::Int16, false, "flac", "flac"},
        {RenderOutputFormat::Flac,    RenderBitDepth::Int16, true,  "flac", "flac"},
        {RenderOutputFormat::Flac,    RenderBitDepth::Int24, false, "flac", "flac"},
        {RenderOutputFormat::Flac,    RenderBitDepth::Int24, true,  "flac", "flac"},
        {RenderOutputFormat::Alac,    RenderBitDepth::Int16, false, "m4a",  "alac"},
        {RenderOutputFormat::Alac,    RenderBitDepth::Int16, true,  "m4a",  "alac"},
        {RenderOutputFormat::Alac,    RenderBitDepth::Int24, false, "m4a",  "alac"},
        {RenderOutputFormat::Alac,    RenderBitDepth::Int24, true,  "m4a",  "alac"},
        {RenderOutputFormat::WavPack, RenderBitDepth::Int16, false, "wv",   "wavpack"},
        {RenderOutputFormat::WavPack, RenderBitDepth::Int16, true,  "wv",   "wavpack"},
        {RenderOutputFormat::WavPack, RenderBitDepth::Int24, false, "wv",   "wavpack"},
        {RenderOutputFormat::WavPack, RenderBitDepth::Int24, true,  "wv",   "wavpack"},
    };

    for (size_t idx = 0; idx < cases.size(); ++idx) {
        const auto& c = cases[idx];
        const QString outPath = m_tempDir->filePath(
            QStringLiteral("conv_case_%1.%2").arg(idx).arg(QString::fromLatin1(c.ext)));

        RenderFormatConverter::Options opts;
        opts.outputFormat = c.fmt;
        opts.bitDepth = c.depth;
        opts.applyDither = c.dither;
        opts.ditherSeed = 0x12345678u;

        std::atomic<bool> cancel{false};
        QString err;
        double lastProg = 0.0;
        RenderFormatConverter::ConversionStats stats;
        const bool ok = RenderFormatConverter::convert(
            masterWav, outPath, opts, cancel, err,
            [&](double p) { lastProg = p; }, &stats);
        QVERIFY2(ok, qPrintable(QString("Case %1 failed: %2").arg(idx).arg(err)));
        QCOMPARE(stats.sampleRate, kRate);
        QCOMPARE(stats.channels, static_cast<uint16_t>(2));
        QCOMPARE(stats.framesConverted, static_cast<uint64_t>(kFrames));
        QCOMPARE(stats.encoderName, QString::fromLatin1(c.expectedEncoder));
        QVERIFY(lastProg >= 0.99);

        // Decode raw samples via FFmpeg (no swresample) and verify exact bit-identity
        DecodedRawAudio decoded;
        QString decErr;
        QVERIFY2(decodeRawWithFFmpeg(outPath, decoded, decErr), qPrintable(decErr));
        QCOMPARE(decoded.sampleRate, static_cast<int>(kRate));
        QCOMPARE(decoded.channels, 2);

        uint32_t refSeed = opts.ditherSeed;
        if (c.depth == RenderBitDepth::Int16) {
            QCOMPARE(decoded.s16Interleaved.size(), kFrames * 2);
            for (size_t s = 0; s < kFrames * 2; ++s) {
                const int16_t expected = RenderFormatConverter::quantizeFloat32ToInt16(
                    masterFloat[s], c.dither, refSeed);
                QCOMPARE(decoded.s16Interleaved[s], expected);
            }
        } else {
            QCOMPARE(decoded.s24Interleaved.size(), kFrames * 2);
            for (size_t s = 0; s < kFrames * 2; ++s) {
                const int32_t expected = RenderFormatConverter::quantizeFloat32ToInt24(
                    masterFloat[s], c.dither, refSeed);
                QCOMPARE(decoded.s24Interleaved[s], expected);
            }
        }

        // Confirm audio-only output: no Desk32 provenance metadata embedded
        const TrackMetadata meta = MetadataReader::parseTags(outPath.toStdString());
        QVERIFY(!meta.hasProvenance);
        QVERIFY(meta.provenanceMarker.empty());
    }
}

void TestRenderFormatConversion::testFormatConverterWavPackFloat32BitExactAndConstraints() {
    constexpr uint32_t kRate = 96000;
    constexpr size_t kFrames = 12345;
    std::vector<float> masterFloat;
    generateTestStereoFloat32(kFrames, kRate, masterFloat);

    const QString masterWav = m_tempDir->filePath("master_96k_float32.wav");
    QVERIFY(writeFloat32Wav(masterWav, kRate, masterFloat));

    // WavPack Float32: exact bit-for-bit match with intermediate float32 WAV
    {
        const QString outWv = m_tempDir->filePath("out_float32.wv");
        RenderFormatConverter::Options opts;
        opts.outputFormat = RenderOutputFormat::WavPack;
        opts.bitDepth = RenderBitDepth::Float32;
        opts.applyDither = true; // must be ignored for float32

        std::atomic<bool> cancel{false};
        QString err;
        QVERIFY2(RenderFormatConverter::convert(masterWav, outWv, opts, cancel, err), qPrintable(err));

        DecodedRawAudio decoded;
        QString decErr;
        QVERIFY2(decodeRawWithFFmpeg(outWv, decoded, decErr), qPrintable(decErr));
        QCOMPARE(decoded.sampleRate, static_cast<int>(kRate));
        QCOMPARE(decoded.channels, 2);
        QCOMPARE(decoded.fltInterleaved.size(), masterFloat.size());
        QCOMPARE(std::memcmp(decoded.fltInterleaved.data(),
                             masterFloat.data(),
                             masterFloat.size() * sizeof(float)),
                 0);
    }

    // FLAC and ALAC must reject Float32
    QVERIFY(!RenderFormatConverter::isBitDepthSupported(RenderOutputFormat::Flac, RenderBitDepth::Float32));
    QVERIFY(!RenderFormatConverter::isBitDepthSupported(RenderOutputFormat::Alac, RenderBitDepth::Float32));
    QVERIFY(RenderFormatConverter::isBitDepthSupported(RenderOutputFormat::WavPack, RenderBitDepth::Float32));
    QVERIFY(RenderFormatConverter::isBitDepthSupported(RenderOutputFormat::Wav, RenderBitDepth::Float32));

    {
        std::atomic<bool> cancel{false};
        QString err;
        RenderFormatConverter::Options flacF32{RenderOutputFormat::Flac, RenderBitDepth::Float32, false};
        QVERIFY(!RenderFormatConverter::convert(masterWav, m_tempDir->filePath("bad.flac"), flacF32, cancel, err));
        QVERIFY(!QFileInfo::exists(m_tempDir->filePath("bad.flac")));

        RenderFormatConverter::Options alacF32{RenderOutputFormat::Alac, RenderBitDepth::Float32, false};
        QVERIFY(!RenderFormatConverter::convert(masterWav, m_tempDir->filePath("bad.m4a"), alacF32, cancel, err));
        QVERIFY(!QFileInfo::exists(m_tempDir->filePath("bad.m4a")));
    }
}

void TestRenderFormatConversion::testNoDoubleQuantizationAndIntermediateFloat32() {
    const QString srcDir = m_tempDir->filePath("src_nodbl");
    QVERIFY(QDir().mkpath(srcDir));
    const QString srcTrack = srcDir + "/01_Master.wav";
    std::vector<float> masterFloat;
    generateTestStereoFloat32(8192, 48000, masterFloat);
    QVERIFY(writeFloat32Wav(srcTrack, 48000, masterFloat));

    RenderEngine engine;
    engine.setDatabasePath(m_tempDir->filePath("nodbl_seq.sqlite"));
    engine.setWorkspacePath(QString()); // render in source folder

    struct Target {
        RenderOutputFormat fmt;
        RenderBitDepth depth;
        QString expectedExt;
    };
    const std::vector<Target> targets = {
        {RenderOutputFormat::Flac,    RenderBitDepth::Int16,   "flac"},
        {RenderOutputFormat::Alac,    RenderBitDepth::Int24,   "m4a"},
        {RenderOutputFormat::WavPack, RenderBitDepth::Int24,   "wv"},
        {RenderOutputFormat::WavPack, RenderBitDepth::Float32, "wv"},
    };

    for (const auto& t : targets) {
        std::vector<float> capturedIntermediate;
        uint16_t interFmtTag = 0;
        uint16_t interBits = 0;
        uint16_t interCh = 0;
        uint32_t interRate = 0;
        bool hookCalled = false;

        engine.setTestConvertHook([&](int /*trackIdx*/, const QString& interPath,
                                      const QString& /*finalPath*/, std::atomic<bool>& /*cancel*/,
                                      QString& /*err*/) -> bool {
            hookCalled = true;
            return readFloat32WavSamples(interPath, interFmtTag, interBits, interCh, interRate,
                                         capturedIntermediate);
        });

        RenderSettings s;
        s.outputFormat = t.fmt;
        s.bitDepth = t.depth;
        s.rateMode = RenderSampleRateMode::Original;
        s.applyDither = false; // deterministic exact check against direct quantization
        s.enableMasterDsp = false;

        const QString taskId = engine.enqueueTrackRender(srcTrack, s);
        QVERIFY(!taskId.isEmpty());
        QVERIFY(waitForRenderIdle(engine));
        engine.clearTestConvertHook();

        const RenderTaskInfo info = engine.currentTaskInfo();
        QCOMPARE(info.status, RenderStatus::Completed);
        QVERIFY(hookCalled);

        // 1. Intermediate WAV MUST have been 32-bit IEEE Float (formatTag=3, bits=32)
        QCOMPARE(interFmtTag, static_cast<uint16_t>(3));
        QCOMPARE(interBits, static_cast<uint16_t>(32));
        QCOMPARE(interCh, static_cast<uint16_t>(2));
        QCOMPARE(interRate, static_cast<uint32_t>(48000));
        QCOMPARE(capturedIntermediate.size(), masterFloat.size());

        // 2. Final output filename has target extension and NO intermediate WAV remains
        QCOMPARE(info.renderedFiles.size(), 1);
        const QString finalFile = info.renderedFiles.first();
        QCOMPARE(QFileInfo(finalFile).suffix(), t.expectedExt);
        QVERIFY(QFileInfo::exists(finalFile));
        const QStringList entries = QDir(info.finalOutputDir).entryList(QDir::Files | QDir::Hidden | QDir::NoDotAndDotDot);
        QCOMPARE(entries.size(), 1);
        QCOMPARE(entries.first(), QStringLiteral("01_Master.") + t.expectedExt);

        // 3. Decoded final PCM matches single-pass direct quantization from float32 master (NO double quantization)
        DecodedRawAudio dec;
        QString decErr;
        QVERIFY2(decodeRawWithFFmpeg(finalFile, dec, decErr), qPrintable(decErr));
        uint32_t dummySeed = 1;
        if (t.depth == RenderBitDepth::Int16) {
            QCOMPARE(dec.s16Interleaved.size(), capturedIntermediate.size());
            for (size_t i = 0; i < capturedIntermediate.size(); ++i) {
                QCOMPARE(dec.s16Interleaved[i],
                         RenderFormatConverter::quantizeFloat32ToInt16(capturedIntermediate[i], false, dummySeed));
            }
        } else if (t.depth == RenderBitDepth::Int24) {
            QCOMPARE(dec.s24Interleaved.size(), capturedIntermediate.size());
            for (size_t i = 0; i < capturedIntermediate.size(); ++i) {
                QCOMPARE(dec.s24Interleaved[i],
                         RenderFormatConverter::quantizeFloat32ToInt24(capturedIntermediate[i], false, dummySeed));
            }
        } else {
            QCOMPARE(dec.fltInterleaved.size(), capturedIntermediate.size());
            QCOMPARE(std::memcmp(dec.fltInterleaved.data(),
                                 capturedIntermediate.data(),
                                 capturedIntermediate.size() * sizeof(float)),
                     0);
        }
    }
    engine.stop();
}

void TestRenderFormatConversion::testWavRegressionBitIdentical() {
    const QString srcDir = m_tempDir->filePath("src_wav_reg");
    QVERIFY(QDir().mkpath(srcDir));
    const QString srcTrack = srcDir + "/reg_track.wav";
    std::vector<float> masterFloat;
    generateTestStereoFloat32(4096, 48000, masterFloat);
    QVERIFY(writeFloat32Wav(srcTrack, 48000, masterFloat));

    // Write direct reference 24-bit WAV via WavFileWriter (identical to legacy path)
    const QString refWav = m_tempDir->filePath("ref_24bit.wav");
    {
        std::vector<double> l(4096), r(4096);
        for (size_t i = 0; i < 4096; ++i) {
            l[i] = static_cast<double>(masterFloat[i * 2]);
            r[i] = static_cast<double>(masterFloat[i * 2 + 1]);
        }
        WavFileWriter w;
        QVERIFY(w.open(refWav, 48000.0, WavBitDepth::Int24));
        QVERIFY(w.writeBlock(l.data(), r.data(), 4096, false));
        QVERIFY(w.close());
    }

    RenderEngine engine;
    engine.setDatabasePath(m_tempDir->filePath("wav_reg.sqlite"));

    RenderSettings s;
    s.outputFormat = RenderOutputFormat::Wav;
    s.bitDepth = RenderBitDepth::Int24;
    s.applyDither = false;
    s.enableMasterDsp = false;

    QVERIFY(!engine.enqueueTrackRender(srcTrack, s).isEmpty());
    QVERIFY(waitForRenderIdle(engine));

    const RenderTaskInfo info = engine.currentTaskInfo();
    QCOMPARE(info.status, RenderStatus::Completed);
    QCOMPARE(info.renderedFiles.size(), 1);
    QCOMPARE(fileSha256(info.renderedFiles.first()), fileSha256(refWav));
    engine.stop();
}

void TestRenderFormatConversion::testConversionFailureAndCancelRollback() {
    const QString srcDir = m_tempDir->filePath("src_rollback");
    QVERIFY(QDir().mkpath(srcDir));
    const QString srcTrack = srcDir + "/track_rb.wav";
    const QString siblingFile = srcDir + "/keep_untouched.txt";
    std::vector<float> masterFloat;
    generateTestStereoFloat32(4096, 48000, masterFloat);
    QVERIFY(writeFloat32Wav(srcTrack, 48000, masterFloat));
    {
        QFile sf(siblingFile);
        QVERIFY(sf.open(QIODevice::WriteOnly));
        sf.write("precious-user-data");
    }
    const QByteArray srcHashBefore = fileSha256(srcTrack);
    const QByteArray siblingHashBefore = fileSha256(siblingFile);

    RenderEngine engine;
    engine.setDatabasePath(m_tempDir->filePath("rb_seq.sqlite"));

    // 1. Forced conversion failure -> full rollback
    engine.setTestConvertHook([](int, const QString&, const QString&,
                                 std::atomic<bool>&, QString& outErr) -> bool {
        outErr = QStringLiteral("Injected encoder failure");
        return false;
    });
    RenderSettings s;
    s.outputFormat = RenderOutputFormat::Flac;
    s.bitDepth = RenderBitDepth::Int24;
    s.enableMasterDsp = false;

    QVERIFY(!engine.enqueueTrackRender(srcTrack, s).isEmpty());
    QVERIFY(waitForRenderIdle(engine));
    engine.clearTestConvertHook();

    RenderTaskInfo failInfo = engine.currentTaskInfo();
    QCOMPARE(failInfo.status, RenderStatus::Failed);
    QVERIFY(failInfo.rollbackPerformed);
    QVERIFY(failInfo.rollbackSucceeded);
    QVERIFY(!QFileInfo::exists(failInfo.stagingDir));
    QVERIFY(!QFileInfo::exists(failInfo.finalOutputDir));
    QVERIFY(failInfo.renderedFiles.isEmpty());
    QCOMPARE(fileSha256(srcTrack), srcHashBefore);
    QCOMPARE(fileSha256(siblingFile), siblingHashBefore);

    // 2. Cancellation triggered during conversion -> full rollback
    engine.setTestConvertHook([](int, const QString&, const QString&,
                                 std::atomic<bool>& cancelFlag, QString&) -> bool {
        cancelFlag.store(true, std::memory_order_release);
        return true; // converter checks cancelFlag immediately and aborts
    });
    s.outputFormat = RenderOutputFormat::Alac;
    QVERIFY(!engine.enqueueTrackRender(srcTrack, s).isEmpty());
    QVERIFY(waitForRenderIdle(engine));
    engine.clearTestConvertHook();

    RenderTaskInfo cancelInfo = engine.currentTaskInfo();
    QCOMPARE(cancelInfo.status, RenderStatus::Cancelled);
    QVERIFY(cancelInfo.rollbackPerformed);
    QVERIFY(cancelInfo.rollbackSucceeded);
    QVERIFY(!QFileInfo::exists(cancelInfo.stagingDir));
    QVERIFY(!QFileInfo::exists(cancelInfo.finalOutputDir));
    QVERIFY(cancelInfo.renderedFiles.isEmpty());
    QCOMPARE(fileSha256(srcTrack), srcHashBefore);
    QCOMPARE(fileSha256(siblingFile), siblingHashBefore);

    engine.stop();
}

void TestRenderFormatConversion::testAlbumSequentialCleanupAndMidTrackFailureRollback() {
    const QString albumDir = m_tempDir->filePath("album_conv");
    QVERIFY(QDir().mkpath(albumDir));
    std::vector<float> masterFloat;
    generateTestStereoFloat32(4096, 48000, masterFloat);
    for (int i = 1; i <= 3; ++i) {
        QVERIFY(writeFloat32Wav(albumDir + QStringLiteral("/0%1_Track.wav").arg(i), 48000, masterFloat));
    }

    RenderEngine engine;
    engine.setDatabasePath(m_tempDir->filePath("album_seq.sqlite"));

    // 1. Successful 3-track album render: verify intermediate WAV never accumulates
    QStringList observedIntermediates;
    int maxSimultaneousIntermediates = 0;
    engine.setTestConvertHook([&](int /*idx*/, const QString& interPath, const QString&,
                                  std::atomic<bool>&, QString&) -> bool {
        observedIntermediates.append(QFileInfo(interPath).fileName());
        const QDir stDir(QFileInfo(interPath).absolutePath());
        const QStringList interFiles = stDir.entryList(
            {QStringLiteral(".desk32_intermediate_*.wav")}, QDir::Files | QDir::Hidden);
        maxSimultaneousIntermediates = std::max(maxSimultaneousIntermediates, static_cast<int>(interFiles.size()));
        return true;
    });

    RenderSettings s;
    s.outputFormat = RenderOutputFormat::Flac;
    s.bitDepth = RenderBitDepth::Int24;
    s.enableMasterDsp = false;

    QVERIFY(!engine.enqueueAlbumRender(albumDir, s).isEmpty());
    QVERIFY(waitForRenderIdle(engine));
    engine.clearTestConvertHook();

    RenderTaskInfo okInfo = engine.currentTaskInfo();
    QCOMPARE(okInfo.status, RenderStatus::Completed);
    QCOMPARE(observedIntermediates.size(), 3);
    QCOMPARE(maxSimultaneousIntermediates, 1); // previous intermediate deleted before next track!
    QCOMPARE(okInfo.renderedFiles.size(), 3);
    const QStringList finalEntries = QDir(okInfo.finalOutputDir).entryList(
        QDir::Files | QDir::Hidden | QDir::NoDotAndDotDot, QDir::Name);
    QCOMPARE(finalEntries, QStringList({"01_Track.flac", "02_Track.flac", "03_Track.flac"}));

    // 2. Mid-track (track 2) conversion failure -> entire album Failed & rolled back
    engine.setTestConvertHook([](int trackIdx, const QString&, const QString&,
                                 std::atomic<bool>&, QString& outErr) -> bool {
        if (trackIdx == 1) {
            outErr = QStringLiteral("Simulated track 2 encode failure");
            return false;
        }
        return true;
    });
    s.outputFormat = RenderOutputFormat::WavPack;
    QVERIFY(!engine.enqueueAlbumRender(albumDir, s).isEmpty());
    QVERIFY(waitForRenderIdle(engine));
    engine.clearTestConvertHook();

    RenderTaskInfo failInfo = engine.currentTaskInfo();
    QCOMPARE(failInfo.status, RenderStatus::Failed);
    QVERIFY(failInfo.rollbackPerformed);
    QVERIFY(failInfo.rollbackSucceeded);
    QVERIFY(!QFileInfo::exists(failInfo.stagingDir));
    QVERIFY(!QFileInfo::exists(failInfo.finalOutputDir));
    QVERIFY(failInfo.renderedFiles.isEmpty());

    engine.stop();
}

void TestRenderFormatConversion::testRf64AutoSwitchDirectAndIntermediateConversionAndRollback() {
    using desk32::core::log::LogService;

    // 1. WavFileWriter: classic below/at limit, RF64 above limit (both preselected and dynamic promotion)
    {
        constexpr double kRate = 48000.0;
        constexpr size_t kFrames = 4096;
        std::vector<double> L(kFrames), R(kFrames);
        for (size_t i = 0; i < kFrames; ++i) {
            L[i] = 0.65 * std::sin(2.0 * M_PI * 440.0 * static_cast<double>(i) / kRate);
            R[i] = -0.55 * std::cos(2.0 * M_PI * 880.0 * static_cast<double>(i) / kRate);
        }

        const qint64 exactBytes = WavFileWriter::kClassicHeaderBytes + static_cast<qint64>(kFrames) * 8LL;

        // 1a. At exact limit -> Classic 44-byte RIFF/WAV
        const QString classicPath = m_tempDir->filePath("rf64_exact_classic.wav");
        {
            WavFileWriter w;
            w.setClassicWavLimitBytesForTest(exactBytes);
            QVERIFY(w.open(classicPath, kRate, WavBitDepth::Float32, true, false));
            QVERIFY(w.writeBlock(L.data(), R.data(), kFrames, false));
            QVERIFY(w.close());
            QVERIFY(!w.isRf64());
        }
        {
            QFile f(classicPath);
            QCOMPARE(f.size(), exactBytes);
            QVERIFY(f.open(QIODevice::ReadOnly));
            const QByteArray hdr = f.read(44);
            QCOMPARE(hdr.mid(0, 4), QByteArray("RIFF"));
            QCOMPARE(hdr.mid(8, 4), QByteArray("WAVE"));
            QCOMPARE(hdr.mid(12, 4), QByteArray("fmt "));
            QCOMPARE(hdr.mid(36, 4), QByteArray("data"));
        }

        // 1b. Dynamic promotion (open as classic, cross threshold during writeBlock) -> RF64 80-byte header
        const QString promotedPath = m_tempDir->filePath("rf64_promoted.wav");
        {
            WavFileWriter w;
            w.setClassicWavLimitBytesForTest(exactBytes - 8); // 1 frame below total
            QVERIFY(w.open(promotedPath, kRate, WavBitDepth::Float32, true, false));
            QVERIFY(!w.isRf64());
            QVERIFY(w.writeBlock(L.data(), R.data(), kFrames / 2, false));
            QVERIFY(!w.isRf64());
            QVERIFY(w.writeBlock(L.data() + kFrames / 2, R.data() + kFrames / 2, kFrames - kFrames / 2, false));
            QVERIFY(w.isRf64());
            QVERIFY(w.close());
            QVERIFY(w.isRf64());
        }

        // 1c. Preselected RF64 -> bit-identical to dynamically promoted RF64
        const QString preselectedPath = m_tempDir->filePath("rf64_preselected.wav");
        {
            WavFileWriter w;
            QVERIFY(w.open(preselectedPath, kRate, WavBitDepth::Float32, true, true));
            QVERIFY(w.isRf64());
            QVERIFY(w.writeBlock(L.data(), R.data(), kFrames, false));
            QVERIFY(w.close());
            QVERIFY(w.isRf64());
        }

        QFile fProm(promotedPath);
        QFile fPre(preselectedPath);
        QCOMPARE(fProm.size(), WavFileWriter::kRf64HeaderBytes + static_cast<qint64>(kFrames) * 8LL);
        QCOMPARE(fPre.size(), fProm.size());
        QVERIFY(fProm.open(QIODevice::ReadOnly));
        QVERIFY(fPre.open(QIODevice::ReadOnly));
        const QByteArray promBytes = fProm.readAll();
        const QByteArray preBytes = fPre.readAll();
        QCOMPARE(promBytes, preBytes);

        // Verify RF64 binary header structure (EBU Tech 3306)
        QVERIFY(promBytes.size() >= WavFileWriter::kRf64HeaderBytes);
        const char* promPtr = promBytes.constData();
        QCOMPARE(promBytes.mid(0, 4), QByteArray("RF64"));
        uint32_t riffSentinel = 0;
        std::memcpy(&riffSentinel, promPtr + 4, 4);
        QCOMPARE(riffSentinel, 0xFFFFFFFFu);
        QCOMPARE(promBytes.mid(8, 4), QByteArray("WAVE"));
        QCOMPARE(promBytes.mid(12, 4), QByteArray("ds64"));
        uint32_t ds64Size = 0;
        uint64_t riffSize64 = 0, dataSize64 = 0, sampleCount64 = 0;
        uint32_t tableLen = 99;
        std::memcpy(&ds64Size, promPtr + 16, 4);
        std::memcpy(&riffSize64, promPtr + 20, 8);
        std::memcpy(&dataSize64, promPtr + 28, 8);
        std::memcpy(&sampleCount64, promPtr + 36, 8);
        std::memcpy(&tableLen, promPtr + 44, 4);
        QCOMPARE(ds64Size, 28u);
        QCOMPARE(dataSize64, static_cast<uint64_t>(kFrames) * 8ULL);
        QCOMPARE(riffSize64, 72ULL + dataSize64);
        QCOMPARE(sampleCount64, static_cast<uint64_t>(kFrames));
        QCOMPARE(tableLen, 0u);
        QCOMPARE(promBytes.mid(48, 4), QByteArray("fmt "));
        QCOMPARE(promBytes.mid(72, 4), QByteArray("data"));
        uint32_t dataSentinel = 0;
        std::memcpy(&dataSentinel, promPtr + 76, 4);
        QCOMPARE(dataSentinel, 0xFFFFFFFFu);

        // Verify PCM decoded via FFmpegAudioDecoder matches classic WAV bit-for-bit
        std::vector<double> classicL, classicR, rf64L, rf64R;
        auto decodeAll = [](const QString& path, std::vector<double>& outL, std::vector<double>& outR) -> bool {
            desk32::engine::decoder::FFmpegAudioDecoder dec;
            if (!dec.open(path.toStdString())) return false;
            std::vector<double> bL(4096), bR(4096);
            while (true) {
                const size_t n = dec.readFrames(bL.data(), bR.data(), 4096);
                if (n == 0) break;
                outL.insert(outL.end(), bL.begin(), bL.begin() + static_cast<ptrdiff_t>(n));
                outR.insert(outR.end(), bR.begin(), bR.begin() + static_cast<ptrdiff_t>(n));
            }
            dec.close();
            return true;
        };
        QVERIFY(decodeAll(classicPath, classicL, classicR));
        QVERIFY(decodeAll(promotedPath, rf64L, rf64R));
        QCOMPARE(rf64L.size(), kFrames);
        QCOMPARE(rf64L, classicL);
        QCOMPARE(rf64R, classicR);
    }

    // 2. RenderEngine preflight (P0-12): > 4 GiB intermediate/direct WAV is NOT rejected upfront
    {
        const QString longDir = m_tempDir->filePath("long_rf64_preflight");
        QVERIFY(QDir().mkpath(longDir));
        const QString longFlac = longDir + "/long_50min.flac";
        QVERIFY(createLongSilentFlac(longFlac, 48000, 50 * 60));

        RenderEngine engine;
        engine.setDatabasePath(m_tempDir->filePath("long_rf64_preflight.sqlite"));

        std::atomic<bool> enteredRendering{false};
        engine.setTestTaskHook([&](const QString&, RenderWorkerState state, const std::atomic<bool>&) {
            if (state == RenderWorkerState::Rendering) {
                enteredRendering.store(true, std::memory_order_release);
                engine.cancelCurrentRender();
            }
        });

        RenderSettings s;
        s.outputFormat = RenderOutputFormat::Flac;
        s.bitDepth = RenderBitDepth::Int16;
        s.rateMode = RenderSampleRateMode::Custom;
        s.targetSampleRate = 192000.0;
        s.enableMasterDsp = false;

        QVERIFY(!engine.enqueueTrackRender(longFlac, s).isEmpty());
        QVERIFY(waitForRenderIdle(engine));

        const RenderTaskInfo info = engine.currentTaskInfo();
        QVERIFY2(enteredRendering.load(std::memory_order_acquire),
                 qPrintable("Preflight unexpectedly rejected >4 GiB RF64 track: " + info.errorMessage));
        QCOMPARE(info.status, RenderStatus::Cancelled);
        QVERIFY(info.rollbackPerformed);
        QVERIFY(info.rollbackSucceeded);
        QVERIFY(!QFileInfo::exists(info.stagingDir));
        QVERIFY(!QFileInfo::exists(info.finalOutputDir));
        engine.clearTestTaskHook();
        engine.stop();
    }

    // 3. Full RenderEngine B3 pipeline: direct RF64 WAV, RF64 intermediate -> FLAC/ALAC/WavPack,
    //    Reference Deck load, Log verification, and RF64 conversion failure rollback
    {
        const QString srcDir = m_tempDir->filePath("rf64_pipeline_src");
        QVERIFY(QDir().mkpath(srcDir));
        const QString srcPath = srcDir + "/rf64_source.wav";
        std::vector<float> masterFloat;
        generateTestStereoFloat32(16384, 48000, masterFloat); // 16384 * 8 = 131072 bytes float32
        QVERIFY(writeFloat32Wav(srcPath, 48000, masterFloat));

        RenderEngine engine;
        engine.setDatabasePath(m_tempDir->filePath("rf64_pipeline.sqlite"));
        // Force RF64 threshold to 64 KiB so both direct 24-bit WAV (98 KiB) and float32 intermediate (131 KiB) use RF64
        engine.setClassicWavLimitBytesForTest(64 * 1024);

        // 3a. Direct WAV -> RF64 + Reference Deck load + Log check
        QString directRf64Wav;
        {
            RenderSettings s;
            s.outputFormat = RenderOutputFormat::Wav;
            s.bitDepth = RenderBitDepth::Int24;
            s.applyDither = false;
            s.enableMasterDsp = false;
            QVERIFY(!engine.enqueueTrackRender(srcPath, s).isEmpty());
            QVERIFY(waitForRenderIdle(engine));
            const RenderTaskInfo info = engine.currentTaskInfo();
            QCOMPARE(info.status, RenderStatus::Completed);
            QCOMPARE(info.renderedFiles.size(), 1);
            directRf64Wav = info.renderedFiles.first();

            QFile f(directRf64Wav);
            QVERIFY(f.open(QIODevice::ReadOnly));
            QCOMPARE(f.read(4), QByteArray("RF64"));
            f.close();

            // Verify Reference Deck can load and play back the RF64 WAV
            EngineController ctrl;
            QVERIFY(ctrl.initialize(/*offlineMode=*/true));
            QVERIFY2(ctrl.loadTrack("A", directRf64Wav), "Reference Deck failed to load RF64 WAV");
            ctrl.play("A");
            double peak = 0.0;
            std::vector<float> block(1024 * 2, 0.0f);
            for (int iter = 0; iter < 40 && peak < 0.01; ++iter) {
                QTest::qWait(15);
                ctrl.renderOfflineBlock(block.data(), 1024);
                for (float v : block) {
                    peak = std::max(peak, static_cast<double>(std::abs(v)));
                }
            }
            ctrl.stop("A");
            QVERIFY2(peak > 0.05, qPrintable(QString("No audible signal decoded from RF64 WAV (peak=%1)").arg(peak)));
        }

        // Verify RF64 direct output was logged
        {
            LogService::instance().flush();
            desk32::core::log::LogFilter filter;
            filter.category = "Render";
            filter.limit = 200;
            const auto logs = LogService::instance().queryLogs(filter);
            bool foundRf64Log = false;
            for (const auto& ev : logs) {
                if (ev.operation == "Rf64Output" &&
                    (ev.target == directRf64Wav.toStdString() ||
                     ev.message.find(directRf64Wav.toStdString()) != std::string::npos)) {
                    foundRf64Log = true;
                    break;
                }
            }
            QVERIFY2(foundRf64Log, "Expected Rf64Output log entry for direct RF64 WAV");
        }

        // Decode direct RF64 WAV reference PCM
        DecodedRawAudio refDec;
        QString decErr;
        QVERIFY2(decodeRawWithFFmpeg(directRf64Wav, refDec, decErr), qPrintable(decErr));
        QCOMPARE(refDec.sampleRate, 48000);
        QCOMPARE(refDec.s24Interleaved.size(), static_cast<size_t>(16384 * 2));

        // 3b. RF64 intermediate WAV -> FLAC, ALAC, WavPack (all PCM bit-identical to direct RF64 WAV)
        for (RenderOutputFormat fmt : {RenderOutputFormat::Flac, RenderOutputFormat::Alac, RenderOutputFormat::WavPack}) {
            RenderSettings s;
            s.outputFormat = fmt;
            s.bitDepth = RenderBitDepth::Int24;
            s.applyDither = false;
            s.enableMasterDsp = false;
            QVERIFY(!engine.enqueueTrackRender(srcPath, s).isEmpty());
            QVERIFY(waitForRenderIdle(engine));
            const RenderTaskInfo info = engine.currentTaskInfo();
            QCOMPARE(info.status, RenderStatus::Completed);
            QCOMPARE(info.renderedFiles.size(), 1);

            DecodedRawAudio convDec;
            QVERIFY2(decodeRawWithFFmpeg(info.renderedFiles.first(), convDec, decErr), qPrintable(decErr));
            QCOMPARE(convDec.sampleRate, 48000);
            QCOMPARE(convDec.s24Interleaved, refDec.s24Interleaved);
        }

        // Verify RF64 intermediate logs exist
        {
            LogService::instance().flush();
            desk32::core::log::LogFilter filter;
            filter.category = "Render";
            filter.limit = 200;
            const auto logs = LogService::instance().queryLogs(filter);
            int rf64InterCount = 0;
            for (const auto& ev : logs) {
                if (ev.operation == "Rf64Intermediate") {
                    ++rf64InterCount;
                }
            }
            QVERIFY2(rf64InterCount >= 3, "Expected Rf64Intermediate log entries for FLAC/ALAC/WavPack conversions");
        }

        // 3c. RF64 intermediate conversion failure -> full rollback (staging + intermediate removed)
        {
            engine.setTestConvertHook([](int, const QString& interPath, const QString&, std::atomic<bool>&, QString& err) {
                QFile f(interPath);
                if (!f.open(QIODevice::ReadOnly) || f.read(4) != QByteArray("RF64")) {
                    err = QStringLiteral("Expected RF64 intermediate WAV in hook");
                    return false;
                }
                err = QStringLiteral("Simulated RF64 conversion failure");
                return false;
            });
            RenderSettings s;
            s.outputFormat = RenderOutputFormat::Flac;
            s.bitDepth = RenderBitDepth::Int24;
            s.enableMasterDsp = false;
            QVERIFY(!engine.enqueueTrackRender(srcPath, s).isEmpty());
            QVERIFY(waitForRenderIdle(engine));
            const RenderTaskInfo info = engine.currentTaskInfo();
            QCOMPARE(info.status, RenderStatus::Failed);
            QVERIFY(info.errorMessage.contains(QStringLiteral("Simulated RF64 conversion failure")));
            QVERIFY(info.rollbackPerformed);
            QVERIFY(info.rollbackSucceeded);
            QVERIFY(!QFileInfo::exists(info.stagingDir));
            QVERIFY(!QFileInfo::exists(info.finalOutputDir));
            engine.clearTestConvertHook();
        }

        engine.stop();
    }
}

void TestRenderFormatConversion::testAuditionAllRenderedFormats() {
    const QString wsDir = m_tempDir->filePath("audition_ws");
    const QString srcDir = m_tempDir->filePath("audition_src");
    QVERIFY(QDir().mkpath(wsDir));
    QVERIFY(QDir().mkpath(srcDir));

    const QString srcTrack = srcDir + "/audition_master.wav";
    std::vector<float> masterFloat;
    generateTestStereoFloat32(24000, 48000, masterFloat);
    QVERIFY(writeFloat32Wav(srcTrack, 48000, masterFloat));

    auto& wsMgr = WorkspaceManager::instance();
    wsMgr.simulateAppRestartForTesting();
    QString wsErr;
    QVERIFY2(wsMgr.registerAndOpenWorkspace(wsDir, wsErr), qPrintable(wsErr));

    EngineController ctrl;
    QVERIFY(ctrl.initialize(/*offlineMode=*/true));
    QVERIFY(ctrl.loadTrack("A", srcTrack));

    struct AuditionCase {
        int formatIdx;
        int bitDepthIdx;
        QString ext;
    };
    const std::vector<AuditionCase> cases = {
        {1, 1, "flac"}, // FLAC 24-bit
        {2, 1, "m4a"},  // ALAC 24-bit
        {3, 1, "wv"},   // WavPack 24-bit
        {3, 2, "wv"},   // WavPack 32-bit float
    };

    for (const auto& c : cases) {
        const QString taskId = ctrl.startTrackRender(
            "A", c.bitDepthIdx, 0, 48000.0, c.bitDepthIdx != 2, false, c.formatIdx);
        QVERIFY(!taskId.isEmpty());
        QVERIFY(waitForRenderIdle(ctrl.renderEngine()));

        QCOMPARE(ctrl.renderStatus(), static_cast<int>(RenderStatus::Completed));
        const QStringList files = ctrl.renderOutputFiles();
        QCOMPARE(files.size(), 1);
        const QString renderedFile = files.first();
        QCOMPARE(QFileInfo(renderedFile).suffix(), c.ext);
        QVERIFY(QFileInfo::exists(renderedFile));

        // Load into Reference Deck B via auditionRenderedFile and verify playback decodes audio
        QVERIFY2(ctrl.auditionRenderedFile("B", renderedFile, true),
                 qPrintable(QString("Failed to audition %1").arg(renderedFile)));
        ctrl.play("B");

        // Wait briefly for DecoderWorker to fill ring buffer, then pull offline audio blocks
        double peak = 0.0;
        std::vector<float> block(1024 * 2, 0.0f);
        for (int iter = 0; iter < 40 && peak < 0.01; ++iter) {
            QTest::qWait(15);
            ctrl.renderOfflineBlock(block.data(), 1024);
            for (float v : block) {
                peak = std::max(peak, static_cast<double>(std::abs(v)));
            }
        }
        ctrl.stop("B");
        QVERIFY2(peak > 0.05, qPrintable(QString("No audible signal decoded during audition of %1 (peak=%2)")
                                             .arg(renderedFile).arg(peak)));
    }

    wsMgr.closeWorkspaceForShutdown();
}

void TestRenderFormatConversion::testQmlStartupLogoAndRenderPanelInterlock() {
    QVERIFY(m_qmlEngine != nullptr);

    // Keep workspace closed (startup read-only fail-closed state)
    WorkspaceManager::instance().simulateAppRestartForTesting();
    WorkspaceManager::instance().enterReadOnlyMode();
    EngineController::instance().initialize(/*offlineMode=*/true);

    const QString captureDir = qEnvironmentVariable("DESK32_CAPTURE_DIR");

    // Compile Main.qml cleanly via shared QQmlEngine
    {
        QQmlComponent mainComp(m_qmlEngine.get(),
                               QUrl::fromLocalFile(QStringLiteral(DESK32_SOURCE_DIR "/qml/Main.qml")));
        if (mainComp.isError()) qWarning() << mainComp.errors();
        QVERIFY2(mainComp.status() == QQmlComponent::Ready, qPrintable(mainComp.errorString()));
    }

    std::unique_ptr<QQmlApplicationEngine> captureEngine;
    std::unique_ptr<QObject> consoleObj;
    std::unique_ptr<QObject> renderPanelObj;
    QObject* logoRoot = nullptr;
    QObject* panelRoot = nullptr;
    QQuickWindow* win = nullptr;

    if (!captureDir.isEmpty()) {
        captureEngine = std::make_unique<QQmlApplicationEngine>();
        captureEngine->load(QUrl::fromLocalFile(QStringLiteral(DESK32_SOURCE_DIR "/qml/Main.qml")));
        QVERIFY(!captureEngine->rootObjects().isEmpty());
        logoRoot = captureEngine->rootObjects().first();
        panelRoot = logoRoot;
        win = qobject_cast<QQuickWindow*>(logoRoot);
    } else {
        // Headless CI path: instantiate ConsoleView & RenderPanel via QQmlComponent on the shared
        // QQmlEngine without showing a visible QQuickWindow (avoids Qt6 QThreadPool offscreen
        // rasterizer threads inside uninstrumented libQt6Gui under TSan).
        QQmlComponent consoleComp(m_qmlEngine.get(),
                                  QUrl::fromLocalFile(QStringLiteral(DESK32_SOURCE_DIR "/qml/views/ConsoleView.qml")));
        if (consoleComp.isError()) qWarning() << consoleComp.errors();
        QVERIFY2(consoleComp.status() == QQmlComponent::Ready, qPrintable(consoleComp.errorString()));
        consoleObj.reset(consoleComp.create());
        QVERIFY2(consoleObj != nullptr, qPrintable(consoleComp.errorString()));
        logoRoot = consoleObj.get();

        QQmlComponent panelComp(m_qmlEngine.get(),
                                QUrl::fromLocalFile(QStringLiteral(DESK32_SOURCE_DIR "/qml/RenderPanel.qml")));
        if (panelComp.isError()) qWarning() << panelComp.errors();
        QVERIFY2(panelComp.status() == QQmlComponent::Ready, qPrintable(panelComp.errorString()));
        renderPanelObj.reset(panelComp.create());
        QVERIFY2(renderPanelObj != nullptr, qPrintable(panelComp.errorString()));
        panelRoot = renderPanelObj.get();
    }

    auto grabShot = [&](const QString& fileName) {
        if (captureDir.isEmpty() || !win || !win->contentItem()) return;
        win->setVisibility(QWindow::Windowed);
        win->resize(2560, 1440);
        win->show();
        QCoreApplication::processEvents();
        auto res = win->contentItem()->grabToImage(QSize(2560, 1440));
        if (!res) return;
        QEventLoop loop;
        QObject::connect(res.data(), &QQuickItemGrabResult::ready, &loop, &QEventLoop::quit);
        QTimer::singleShot(3000, &loop, &QEventLoop::quit);
        loop.exec();
        res->image().save(captureDir + "/" + fileName);
    };

    // 1. 件1 Startup Logo checks: active on startup, input-transparent, image loaded, startup states intact
    QVERIFY(WorkspaceManager::instance().isReadOnlyMode());

    auto* logoLoader = logoRoot->findChild<QObject*>(QStringLiteral("startupLogoLoader"));
    QVERIFY(logoLoader != nullptr);
    QCOMPARE(logoLoader->property("active").toBool(), true);
    QCOMPARE(logoLoader->property("enabled").toBool(), false);

    auto* logoOverlay = logoRoot->findChild<QQuickItem*>(QStringLiteral("startupLogoOverlay"));
    QVERIFY(logoOverlay != nullptr);
    QCOMPARE(logoOverlay->isEnabled(), false);
    QVERIFY(logoOverlay->opacity() > 0.95);

    auto* logoImage = logoRoot->findChild<QQuickItem*>(QStringLiteral("startupLogoImage"));
    QVERIFY(logoImage != nullptr);
    QCOMPARE(logoImage->property("status").toInt(), 1); // Image.Ready == 1

    if (!captureDir.isEmpty()) {
        QTest::qWait(250);
        grabShot(QStringLiteral("logo_01_visible.png"));
        // Capture mid-fade (~2.15s total elapsed, opacity ~0.5)
        QTRY_VERIFY_WITH_TIMEOUT(logoOverlay->opacity() < 0.75, 3000);
        grabShot(QStringLiteral("logo_02_fading.png"));
        // Wait for complete unload after 3.0s and capture normal monitor
        QTRY_VERIFY_WITH_TIMEOUT(logoLoader->property("active").toBool() == false, 3000);
        QTest::qWait(100);
        grabShot(QStringLiteral("logo_03_after.png"));
    }

    // 2. 件2 RenderPanel UI format <-> bit depth <-> dither interlock
    auto* formatCombo = panelRoot->findChild<QObject*>(QStringLiteral("renderFormatCombo"));
    auto* bitDepthCombo = panelRoot->findChild<QObject*>(QStringLiteral("renderBitDepthCombo"));
    auto* ditherCheck = panelRoot->findChild<QObject*>(QStringLiteral("renderDitherCheck"));
    QVERIFY(formatCombo != nullptr);
    QVERIFY(bitDepthCombo != nullptr);
    QVERIFY(ditherCheck != nullptr);

    if (!captureDir.isEmpty()) {
        // Open Render modal popup to capture interactive format & bit-depth interlock
        for (QObject* child : logoRoot->findChildren<QObject*>()) {
            if (child->property("titleText").toString().contains(QStringLiteral("RENDER"))) {
                QMetaObject::invokeMethod(child, "open");
                break;
            }
        }
        QTest::qWait(150);
    }

    // Default: WAV (0), 24-bit PCM (1), 3 bit-depth entries, dither enabled
    QCOMPARE(formatCombo->property("currentIndex").toInt(), 0);
    QCOMPARE(bitDepthCombo->property("count").toInt(), 3);
    QCOMPARE(bitDepthCombo->property("currentIndex").toInt(), 1);
    QCOMPARE(ditherCheck->property("enabled").toBool(), true);

    // Select 32-bit IEEE Float on WAV -> dither disabled
    QMetaObject::invokeMethod(bitDepthCombo, "activated", Q_ARG(int, 2));
    QCoreApplication::processEvents();
    QCOMPARE(bitDepthCombo->property("currentIndex").toInt(), 2);
    QCOMPARE(ditherCheck->property("enabled").toBool(), false);
    if (!captureDir.isEmpty()) {
        QTest::qWait(80);
        grabShot(QStringLiteral("render_01_wav_float32.png"));
    }

    // Switch Format to FLAC (1) -> 32-bit Float removed (count==2), auto-switched to 24-bit (1), dither enabled
    formatCombo->setProperty("currentIndex", 1);
    QCoreApplication::processEvents();
    QCOMPARE(bitDepthCombo->property("count").toInt(), 2);
    QCOMPARE(bitDepthCombo->property("currentIndex").toInt(), 1);
    QCOMPARE(ditherCheck->property("enabled").toBool(), true);
    if (!captureDir.isEmpty()) {
        QObject* bdPopup = bitDepthCombo->property("popup").value<QObject*>();
        if (bdPopup) QMetaObject::invokeMethod(bdPopup, "open");
        QTest::qWait(120);
        grabShot(QStringLiteral("render_02_flac_interlock.png"));
        if (bdPopup) QMetaObject::invokeMethod(bdPopup, "close");
        QTest::qWait(50);
    }

    // Switch Format to ALAC (2) -> still 2 integer depths, 24-bit, dither enabled
    formatCombo->setProperty("currentIndex", 2);
    QCoreApplication::processEvents();
    QCOMPARE(bitDepthCombo->property("count").toInt(), 2);
    QCOMPARE(bitDepthCombo->property("currentIndex").toInt(), 1);
    QCOMPARE(ditherCheck->property("enabled").toBool(), true);

    // Switch Format to WavPack (3) -> 32-bit Float available again (count==3), stays on 24-bit
    formatCombo->setProperty("currentIndex", 3);
    QCoreApplication::processEvents();
    QCOMPARE(bitDepthCombo->property("count").toInt(), 3);
    QCOMPARE(bitDepthCombo->property("currentIndex").toInt(), 1);

    // Select 32-bit Float on WavPack -> dither disabled
    QMetaObject::invokeMethod(bitDepthCombo, "activated", Q_ARG(int, 2));
    QCoreApplication::processEvents();
    QCOMPARE(bitDepthCombo->property("currentIndex").toInt(), 2);
    QCOMPARE(ditherCheck->property("enabled").toBool(), false);
    if (!captureDir.isEmpty()) {
        QObject* bdPopup = bitDepthCombo->property("popup").value<QObject*>();
        if (bdPopup) QMetaObject::invokeMethod(bdPopup, "open");
        QTest::qWait(120);
        grabShot(QStringLiteral("render_03_wavpack_float32.png"));
        if (bdPopup) QMetaObject::invokeMethod(bdPopup, "close");
        QTest::qWait(50);
    }

    // Switch from WavPack (32-bit Float) -> ALAC (2) -> auto-switched back to 24-bit
    formatCombo->setProperty("currentIndex", 2);
    QCoreApplication::processEvents();
    QCOMPARE(bitDepthCombo->property("count").toInt(), 2);
    QCOMPARE(bitDepthCombo->property("currentIndex").toInt(), 1);
    QCOMPARE(ditherCheck->property("enabled").toBool(), true);

    // 3. Verify startup logo fades out and completely unloads by ~3.5s
    QTRY_VERIFY_WITH_TIMEOUT(logoLoader->property("active").toBool() == false, 5000);
    QVERIFY(logoLoader->property("item").value<QObject*>() == nullptr);
}

namespace {

QString writeBassCutTrebleBoostPresetJson(const QString& filePath) {
    const char* kPresetJson = R"({
        "format": "desk32-dsp-preset",
        "version": 2,
        "kind": "per-dsp",
        "scope": "mastering-chain",
        "target": "peq",
        "id": "bass-cut-treble-boost-repro",
        "name": "BASS CUT + TREBLE BOOST",
        "dsp": {
            "preamp_db": 0.0,
            "left_bands": [
                {"freq_hz": 20.0, "gain_db": -18.0, "q": 0.707, "type": "peak", "enabled": true},
                {"freq_hz": 44.0, "gain_db": -13.0, "q": 0.707, "type": "peak", "enabled": true},
                {"freq_hz": 4600.0, "gain_db": 18.0, "q": 0.707, "type": "peak", "enabled": true},
                {"freq_hz": 12600.0, "gain_db": 18.0, "q": 0.707, "type": "peak", "enabled": true},
                {"freq_hz": 20000.0, "gain_db": 18.0, "q": 0.707, "type": "peak", "enabled": true}
            ],
            "right_bands": [
                {"freq_hz": 20.0, "gain_db": -18.0, "q": 0.707, "type": "peak", "enabled": true},
                {"freq_hz": 44.0, "gain_db": -13.0, "q": 0.707, "type": "peak", "enabled": true},
                {"freq_hz": 4600.0, "gain_db": 18.0, "q": 0.707, "type": "peak", "enabled": true},
                {"freq_hz": 12600.0, "gain_db": 18.0, "q": 0.707, "type": "peak", "enabled": true},
                {"freq_hz": 20000.0, "gain_db": 18.0, "q": 0.707, "type": "peak", "enabled": true}
            ]
        }
    })";
    QFile pf(filePath);
    if (!pf.open(QIODevice::WriteOnly)) {
        return QString();
    }
    pf.write(kPresetJson);
    return filePath;
}

bool writePinkNoise96k24BitWav(const QString& path, size_t frames = 96000) {
    constexpr uint32_t kRate = 96000;
    std::vector<double> pinkL(frames), pinkR(frames);
    uint32_t rng = 0x13579BDFu;
    auto nextWhite = [&]() -> double {
        rng ^= rng << 13;
        rng ^= rng >> 17;
        rng ^= rng << 5;
        return (static_cast<double>(rng) / 2147483648.0) - 1.0;
    };
    double b0L = 0, b1L = 0, b2L = 0, b0R = 0, b1R = 0, b2R = 0;
    for (size_t i = 0; i < frames; ++i) {
        const double wL = nextWhite() * 0.25;
        const double wR = nextWhite() * 0.25;
        b0L = 0.99765 * b0L + wL * 0.0990460;
        b1L = 0.96300 * b1L + wL * 0.2965164;
        b2L = 0.57000 * b2L + wL * 1.0526913;
        // Keep dry peak within [-0.45, 0.45] so 24-bit decode/re-encode dry pass is bit-exact
        pinkL[i] = std::clamp((b0L + b1L + b2L + wL * 0.1848) * 0.20, -0.45, 0.45);
        b0R = 0.99765 * b0R + wR * 0.0990460;
        b1R = 0.96300 * b1R + wR * 0.2965164;
        b2R = 0.57000 * b2R + wR * 1.0526913;
        pinkR[i] = std::clamp((b0R + b1R + b2R + wR * 0.1848) * 0.20, -0.45, 0.45);
    }
    WavFileWriter w;
    if (!w.open(path, static_cast<double>(kRate), WavBitDepth::Int24)) return false;
    if (!w.writeBlock(pinkL.data(), pinkR.data(), frames, false)) return false;
    return w.close();
}

} // namespace

void TestRenderFormatConversion::testControllerPresetApplyAllFormatsBitIdentical() {
    const QString wsDir = m_tempDir->filePath("ctrl_peq_ws");
    const QString srcDir = m_tempDir->filePath("ctrl_peq_src");
    QVERIFY(QDir().mkpath(wsDir));
    QVERIFY(QDir().mkpath(srcDir));

    const QString srcTrack = srcDir + "/pink_96k_24bit.wav";
    QVERIFY(writePinkNoise96k24BitWav(srcTrack, 48000));
    const QString presetPath = writeBassCutTrebleBoostPresetJson(m_tempDir->filePath("BASS_CUT___TREBLE_BOOST.json"));
    QVERIFY(!presetPath.isEmpty());

    DecodedRawAudio origDec;
    QString decErr;
    QVERIFY2(decodeRawWithFFmpeg(srcTrack, origDec, decErr), qPrintable(decErr));
    QCOMPARE(origDec.sampleRate, 96000u);
    QCOMPARE(origDec.s24Interleaved.size(), static_cast<size_t>(48000 * 2));

    auto& wsMgr = WorkspaceManager::instance();
    wsMgr.simulateAppRestartForTesting();
    QString wsErr;
    QVERIFY2(wsMgr.registerAndOpenWorkspace(wsDir, wsErr), qPrintable(wsErr));

    EngineController ctrl;
    QVERIFY(ctrl.initialize(/*offlineMode=*/true));
    QVERIFY(ctrl.loadTrack("A", srcTrack));

    // 1. Dry baseline (PEQ OFF): WAV / FLAC / ALAC / WavPack must ALL be bit-identical to original 24-bit source
    for (int fmt = 0; fmt <= 3; ++fmt) {
        const QString tid = ctrl.startTrackRender(QStringLiteral("A"), 1 /*Int24*/, 0 /*Original*/,
                                                  48000.0, false /*dither*/, true /*enableDsp*/, fmt);
        QVERIFY(!tid.isEmpty());
        QVERIFY(waitForRenderIdle(ctrl.renderEngine()));
        QCOMPARE(ctrl.renderStatus(), static_cast<int>(RenderStatus::Completed));
        DecodedRawAudio dec;
        QVERIFY2(decodeRawWithFFmpeg(ctrl.renderOutputFiles().first(), dec, decErr), qPrintable(decErr));
        QCOMPARE(dec.s24Interleaved, origDec.s24Interleaved);
    }

    // 2. Apply Per-DSP PEQ preset FIRST, then turn PEQ ON (no intervening parameter edits)
    QVERIFY(ctrl.applyDspPresetFromFile(presetPath));
    ctrl.setDspNodeBypass(QStringLiteral("PEQ"), false);

    // Template snapshot MUST immediately reflect PEQ enabled + all 5 preset bands BEFORE startTrackRender
    {
        const RenderDspSnapshot snap = ctrl.renderEngine().captureTemplateSnapshot();
        QCOMPARE(snap.enabled, true);
        QCOMPARE(snap.peqEnabled, true);
        QCOMPARE(snap.peqLeftBands[0].gainDb, -18.0);
        QCOMPARE(snap.peqLeftBands[1].gainDb, -13.0);
        QCOMPARE(snap.peqLeftBands[2].gainDb, 18.0);
        QCOMPARE(snap.peqLeftBands[3].gainDb, 18.0);
        QCOMPARE(snap.peqLeftBands[4].gainDb, 18.0);
        QCOMPARE(snap.peqRightBands[2].gainDb, 18.0);
        QCOMPARE(snap.peqLeftBands[5].enabled, false);
    }

    // 2a. 24-bit, dither OFF: WAV -> FLAC -> ALAC -> WavPack -> WAV must ALL apply PEQ and match bit-for-bit
    std::vector<std::vector<int32_t>> wet24NoDither;
    for (int fmt : {0, 1, 2, 3, 0}) {
        const QString tid = ctrl.startTrackRender(QStringLiteral("A"), 1 /*Int24*/, 0 /*Original*/,
                                                  48000.0, false /*dither*/, true /*enableDsp*/, fmt);
        QVERIFY(!tid.isEmpty());
        QVERIFY(waitForRenderIdle(ctrl.renderEngine()));
        QCOMPARE(ctrl.renderStatus(), static_cast<int>(RenderStatus::Completed));
        DecodedRawAudio dec;
        QVERIFY2(decodeRawWithFFmpeg(ctrl.renderOutputFiles().first(), dec, decErr), qPrintable(decErr));
        QCOMPARE(dec.s24Interleaved.size(), origDec.s24Interleaved.size());
        size_t diffVsOrig = 0;
        double maxDiff = 0.0;
        for (size_t i = 0; i < dec.s24Interleaved.size(); ++i) {
            if (dec.s24Interleaved[i] != origDec.s24Interleaved[i]) {
                ++diffVsOrig;
                maxDiff = std::max(maxDiff, std::abs(static_cast<double>(dec.s24Interleaved[i] - origDec.s24Interleaved[i])) / 8388608.0);
            }
        }
        QVERIFY2(diffVsOrig > dec.s24Interleaved.size() / 2,
                 qPrintable(QString("Format %1 failed to apply PEQ (diffVsOrig=%2)").arg(fmt).arg(diffVsOrig)));
        QVERIFY2(maxDiff > 0.5, qPrintable(QString("Format %1 maxDiff too small: %2").arg(fmt).arg(maxDiff)));
        wet24NoDither.push_back(std::move(dec.s24Interleaved));
    }
    for (size_t k = 1; k < wet24NoDither.size(); ++k) {
        QCOMPARE(wet24NoDither[k], wet24NoDither[0]);
    }

    // 2b. 24-bit, dither ON: WAV / FLAC / ALAC / WavPack must ALSO match bit-for-bit
    std::vector<std::vector<int32_t>> wet24Dither;
    for (int fmt = 0; fmt <= 3; ++fmt) {
        const QString tid = ctrl.startTrackRender(QStringLiteral("A"), 1 /*Int24*/, 0 /*Original*/,
                                                  48000.0, true /*dither*/, true /*enableDsp*/, fmt);
        QVERIFY(!tid.isEmpty());
        QVERIFY(waitForRenderIdle(ctrl.renderEngine()));
        QCOMPARE(ctrl.renderStatus(), static_cast<int>(RenderStatus::Completed));
        DecodedRawAudio dec;
        QVERIFY2(decodeRawWithFFmpeg(ctrl.renderOutputFiles().first(), dec, decErr), qPrintable(decErr));
        wet24Dither.push_back(std::move(dec.s24Interleaved));
    }
    for (size_t k = 1; k < wet24Dither.size(); ++k) {
        QCOMPARE(wet24Dither[k], wet24Dither[0]);
    }

    // 2c. 16-bit, dither OFF: WAV / FLAC / ALAC / WavPack must match bit-for-bit
    std::vector<std::vector<int16_t>> wet16;
    for (int fmt = 0; fmt <= 3; ++fmt) {
        const QString tid = ctrl.startTrackRender(QStringLiteral("A"), 0 /*Int16*/, 0 /*Original*/,
                                                  48000.0, false /*dither*/, true /*enableDsp*/, fmt);
        QVERIFY(!tid.isEmpty());
        QVERIFY(waitForRenderIdle(ctrl.renderEngine()));
        QCOMPARE(ctrl.renderStatus(), static_cast<int>(RenderStatus::Completed));
        DecodedRawAudio dec;
        QVERIFY2(decodeRawWithFFmpeg(ctrl.renderOutputFiles().first(), dec, decErr), qPrintable(decErr));
        wet16.push_back(std::move(dec.s16Interleaved));
    }
    for (size_t k = 1; k < wet16.size(); ++k) {
        QCOMPARE(wet16[k], wet16[0]);
    }

    // 3. Reverse order + applyPerDspPreset (exact PresetModalPopup LOAD path):
    // Save as user Per-DSP PEQ preset, reset to Unity, enable PEQ FIRST, apply via applyPerDspPreset, render WAV & FLAC
    QVERIFY(ctrl.savePerDspPreset(QStringLiteral("peq"), QStringLiteral("BassCutTrebleBoostTest"), true));
    QVERIFY(ctrl.applyGlobalDspPreset(QStringLiteral("Unity")));
    ctrl.setDspNodeBypass(QStringLiteral("PEQ"), false);
    QVERIFY(ctrl.applyPerDspPreset(QStringLiteral("peq"), QStringLiteral("BassCutTrebleBoostTest")));
    for (int fmt : {0, 1, 2, 3}) {
        const QString tid = ctrl.startTrackRender(QStringLiteral("A"), 1 /*Int24*/, 0 /*Original*/,
                                                  48000.0, false /*dither*/, true /*enableDsp*/, fmt);
        QVERIFY(!tid.isEmpty());
        QVERIFY(waitForRenderIdle(ctrl.renderEngine()));
        DecodedRawAudio dec;
        QVERIFY2(decodeRawWithFFmpeg(ctrl.renderOutputFiles().first(), dec, decErr), qPrintable(decErr));
        QCOMPARE(dec.s24Interleaved, wet24NoDither[0]);
    }

    wsMgr.closeWorkspaceForShutdown();
}

void TestRenderFormatConversion::testControllerGlobalPresetAndSessionRestoreAllFormats() {
    const QString wsDir = m_tempDir->filePath("ctrl_global_ws");
    const QString srcDir = m_tempDir->filePath("ctrl_global_src");
    QVERIFY(QDir().mkpath(wsDir));
    QVERIFY(QDir().mkpath(srcDir));

    const QString track1 = srcDir + "/01_pink.wav";
    const QString track2 = srcDir + "/02_pink.wav";
    QVERIFY(writePinkNoise96k24BitWav(track1, 24000));
    QVERIFY(writePinkNoise96k24BitWav(track2, 24000));
    const QString presetPath = writeBassCutTrebleBoostPresetJson(m_tempDir->filePath("global_peq_src.json"));
    QVERIFY(!presetPath.isEmpty());

    DecodedRawAudio origDec;
    QString decErr;
    QVERIFY2(decodeRawWithFFmpeg(track1, origDec, decErr), qPrintable(decErr));

    auto& wsMgr = WorkspaceManager::instance();
    wsMgr.simulateAppRestartForTesting();
    QString wsErr;
    QVERIFY2(wsMgr.registerAndOpenWorkspace(wsDir, wsErr), qPrintable(wsErr));

    EngineController ctrl;
    QVERIFY(ctrl.initialize(/*offlineMode=*/true));
    QVERIFY(ctrl.loadTrack("A", track1));

    // Configure PEQ + Compressor, save as Global Preset
    QVERIFY(ctrl.applyDspPresetFromFile(presetPath));
    ctrl.setDspNodeBypass(QStringLiteral("PEQ"), false);
    ctrl.setCompressorParams(-18.0, 3.0, 5.0, 80.0, 2.0, 4.0);
    ctrl.setDspNodeBypass(QStringLiteral("Compressor"), false);
    const QString globalName = QStringLiteral("TestGlobalPeqCompAllFormats");
    QVERIFY(ctrl.saveGlobalDspPreset(globalName, true));

    // Reset to Unity, then apply Global preset (no intervening edits)
    QVERIFY(ctrl.applyGlobalDspPreset(QStringLiteral("Unity")));
    QCOMPARE(ctrl.renderEngine().captureTemplateSnapshot().peqEnabled, false);
    QCOMPARE(ctrl.renderEngine().captureTemplateSnapshot().compEnabled, false);

    QVERIFY(ctrl.applyGlobalDspPreset(globalName));
    {
        const RenderDspSnapshot snap = ctrl.renderEngine().captureTemplateSnapshot();
        QCOMPARE(snap.peqEnabled, true);
        QCOMPARE(snap.compEnabled, true);
        QCOMPARE(snap.peqLeftBands[2].gainDb, 18.0);
        QCOMPARE(snap.compThresholdDb, -18.0);
    }

    // Render all 4 formats right after Global preset apply
    std::vector<std::vector<int32_t>> globalRef;
    for (int fmt = 0; fmt <= 3; ++fmt) {
        const QString tid = ctrl.startTrackRender(QStringLiteral("A"), 1 /*Int24*/, 0 /*Original*/,
                                                  48000.0, false /*dither*/, true /*enableDsp*/, fmt);
        QVERIFY(!tid.isEmpty());
        QVERIFY(waitForRenderIdle(ctrl.renderEngine()));
        DecodedRawAudio dec;
        QVERIFY2(decodeRawWithFFmpeg(ctrl.renderOutputFiles().first(), dec, decErr), qPrintable(decErr));
        QVERIFY(dec.s24Interleaved != origDec.s24Interleaved);
        globalRef.push_back(std::move(dec.s24Interleaved));
    }
    for (size_t k = 1; k < globalRef.size(); ++k) {
        QCOMPARE(globalRef[k], globalRef[0]);
    }

    // Save session state, reset to Unity, then restoreSessionState (simulated restart)
    const QString sessionPath = m_tempDir->filePath("session_state_restore.json");
    QVERIFY(ctrl.saveSessionState(sessionPath));
    QVERIFY(ctrl.applyGlobalDspPreset(QStringLiteral("Unity")));
    QCOMPARE(ctrl.renderEngine().captureTemplateSnapshot().peqEnabled, false);
    QCOMPARE(ctrl.renderEngine().captureTemplateSnapshot().compEnabled, false);

    QVERIFY(ctrl.restoreSessionState(sessionPath));
    {
        const RenderDspSnapshot snap = ctrl.renderEngine().captureTemplateSnapshot();
        QCOMPARE(snap.peqEnabled, true);
        QCOMPARE(snap.compEnabled, true);
        QCOMPARE(snap.peqLeftBands[2].gainDb, 18.0);
        QCOMPARE(snap.compThresholdDb, -18.0);
    }

    // Immediately render all 4 formats after session restore without touching any DSP control
    for (int fmt = 0; fmt <= 3; ++fmt) {
        const QString tid = ctrl.startTrackRender(QStringLiteral("A"), 1 /*Int24*/, 0 /*Original*/,
                                                  48000.0, false /*dither*/, true /*enableDsp*/, fmt);
        QVERIFY(!tid.isEmpty());
        QVERIFY(waitForRenderIdle(ctrl.renderEngine()));
        DecodedRawAudio dec;
        QVERIFY2(decodeRawWithFFmpeg(ctrl.renderOutputFiles().first(), dec, decErr), qPrintable(decErr));
        QCOMPARE(dec.s24Interleaved, globalRef[0]);
    }

    // Album Render across all 4 formats: both tracks must match single-track reference bit-for-bit
    for (int fmt = 0; fmt <= 3; ++fmt) {
        const QString tid = ctrl.startAlbumRender(srcDir, 1 /*Int24*/, 0 /*Original*/,
                                                  48000.0, false /*dither*/, true /*enableDsp*/, fmt);
        QVERIFY(!tid.isEmpty());
        QVERIFY(waitForRenderIdle(ctrl.renderEngine()));
        const QStringList outs = ctrl.renderOutputFiles();
        QCOMPARE(outs.size(), 2);
        for (const QString& outPath : outs) {
            DecodedRawAudio dec;
            QVERIFY2(decodeRawWithFFmpeg(outPath, dec, decErr), qPrintable(decErr));
            QCOMPARE(dec.s24Interleaved, globalRef[0]);
        }
    }

    // Cleanup user global preset created during test
    (void)ctrl.deleteUserDspPreset(QStringLiteral("global"), QStringLiteral("peq"), globalName);
    wsMgr.closeWorkspaceForShutdown();
}

void TestRenderFormatConversion::testSyncOffSemanticsAndSetterTemplateSync() {
    const QString wsDir = m_tempDir->filePath("ctrl_sync_ws");
    const QString srcDir = m_tempDir->filePath("ctrl_sync_src");
    QVERIFY(QDir().mkpath(wsDir));
    QVERIFY(QDir().mkpath(srcDir));

    const QString srcTrack = srcDir + "/sync_test.wav";
    QVERIFY(writePinkNoise96k24BitWav(srcTrack, 24000));
    const QString presetPath = writeBassCutTrebleBoostPresetJson(m_tempDir->filePath("sync_peq.json"));
    QVERIFY(!presetPath.isEmpty());

    DecodedRawAudio origDec;
    QString decErr;
    QVERIFY2(decodeRawWithFFmpeg(srcTrack, origDec, decErr), qPrintable(decErr));

    auto& wsMgr = WorkspaceManager::instance();
    wsMgr.simulateAppRestartForTesting();
    QString wsErr;
    QVERIFY2(wsMgr.registerAndOpenWorkspace(wsDir, wsErr), qPrintable(wsErr));

    EngineController ctrl;
    QVERIFY(ctrl.initialize(/*offlineMode=*/true));
    QVERIFY(ctrl.loadTrack("A", srcTrack));

    // 1. Verify EVERY Master DSP setter immediately updates m_templateChain when SYNC is ON
    ctrl.setPeqBand(false, 3, 1200.0, 6.5, 1.4, 0, true);
    QCOMPARE(ctrl.renderEngine().captureTemplateSnapshot().peqLeftBands[3].gainDb, 6.5);
    ctrl.setPeqBandEnabled(false, 3, false);
    QCOMPARE(ctrl.renderEngine().captureTemplateSnapshot().peqLeftBands[3].enabled, false);

    ctrl.setGeqBandGain(10, 4.5);
    QCOMPARE(ctrl.renderEngine().captureTemplateSnapshot().geqGains[10], 4.5);
    ctrl.setGeqBandEnabled(10, false);
    QCOMPARE(ctrl.renderEngine().captureTemplateSnapshot().geqBandEnabled[10], false);
    ctrl.resetAllGeqBands();
    QCOMPARE(ctrl.renderEngine().captureTemplateSnapshot().geqGains[10], 0.0);

    ctrl.setDspNodeBypass(QStringLiteral("Filter"), false);
    ctrl.setFilterParams(120.0, true, 1, 14000.0, true, 2, 0.707, 0.707);
    {
        const RenderDspSnapshot snap = ctrl.renderEngine().captureTemplateSnapshot();
        QCOMPARE(snap.hpfEnabled, true);
        QCOMPARE(snap.lpfEnabled, true);
        QCOMPARE(snap.hpfFrequency, 120.0);
        QCOMPARE(snap.lpfFrequency, 14000.0);
    }

    ctrl.setCompressorParams(-20.0, 4.0, 10.0, 120.0, 3.0, 6.0);
    ctrl.setDspNodeBypass(QStringLiteral("Compressor"), false);
    QCOMPARE(ctrl.renderEngine().captureTemplateSnapshot().compEnabled, true);
    QCOMPARE(ctrl.renderEngine().captureTemplateSnapshot().compThresholdDb, -20.0);

    ctrl.setLimiterParams(-1.5, 60.0, 2.0);
    ctrl.setDspNodeBypass(QStringLiteral("Limiter"), false);
    QCOMPARE(ctrl.renderEngine().captureTemplateSnapshot().limiterEnabled, true);
    QCOMPARE(ctrl.renderEngine().captureTemplateSnapshot().limiterCeilingDb, -1.5);

    ctrl.setReverbParams(0.65, 0.4, 0.25, 12.0, true, 1.8);
    ctrl.setDspNodeBypass(QStringLiteral("Reverb"), false);
    QCOMPARE(ctrl.renderEngine().captureTemplateSnapshot().reverbEnabled, true);
    QCOMPARE(ctrl.renderEngine().captureTemplateSnapshot().reverbWetLevel, 0.25);

    // 2. Verify SYNC OFF semantics: UI summary reports syncEnabled=false & activeCount=0,
    // and Render produces strictly DRY output (NOT a stale historical PEQ snapshot!)
    QVERIFY(ctrl.applyGlobalDspPreset(QStringLiteral("Unity")));
    QVERIFY(ctrl.applyDspPresetFromFile(presetPath));
    ctrl.setDspNodeBypass(QStringLiteral("PEQ"), false);
    {
        const QVariantMap sumOn = ctrl.getRenderDspSummary();
        QCOMPARE(sumOn["syncEnabled"].toBool(), true);
        QCOMPARE(sumOn["activeCount"].toInt(), 1);
        QVERIFY(sumOn["activeNodes"].toStringList().contains(QStringLiteral("PEQ")));
    }

    ctrl.setSyncMasterDspToRender(false);
    {
        const QVariantMap sumOff = ctrl.getRenderDspSummary();
        QCOMPARE(sumOff["syncEnabled"].toBool(), false);
        QCOMPARE(sumOff["activeCount"].toInt(), 0);
        QVERIFY(sumOff["activeNodes"].toStringList().isEmpty());
    }

    // Both WAV and FLAC must render strictly DRY (bit-identical to original) when SYNC is OFF
    for (int fmt : {0, 1}) {
        const QString tid = ctrl.startTrackRender(QStringLiteral("A"), 1 /*Int24*/, 0 /*Original*/,
                                                  48000.0, false /*dither*/, true /*enableDsp*/, fmt);
        QVERIFY(!tid.isEmpty());
        QVERIFY(waitForRenderIdle(ctrl.renderEngine()));
        DecodedRawAudio dec;
        QVERIFY2(decodeRawWithFFmpeg(ctrl.renderOutputFiles().first(), dec, decErr), qPrintable(decErr));
        QCOMPARE(dec.s24Interleaved, origDec.s24Interleaved);
    }

    // Session save + restore with sync_master_dsp=false must stay consistently dry
    const QString syncOffSession = m_tempDir->filePath("session_sync_off.json");
    QVERIFY(ctrl.saveSessionState(syncOffSession));
    ctrl.setSyncMasterDspToRender(true);
    QVERIFY(ctrl.restoreSessionState(syncOffSession));
    QCOMPARE(ctrl.syncMasterDspToRenderEnabled(), false);
    QCOMPARE(ctrl.getRenderDspSummary()["activeCount"].toInt(), 0);
    {
        const QString tid = ctrl.startTrackRender(QStringLiteral("A"), 1 /*Int24*/, 0 /*Original*/,
                                                  48000.0, false /*dither*/, true /*enableDsp*/, 0);
        QVERIFY(!tid.isEmpty());
        QVERIFY(waitForRenderIdle(ctrl.renderEngine()));
        DecodedRawAudio dec;
        QVERIFY2(decodeRawWithFFmpeg(ctrl.renderOutputFiles().first(), dec, decErr), qPrintable(decErr));
        QCOMPARE(dec.s24Interleaved, origDec.s24Interleaved);
    }

    // Re-enabling SYNC immediately re-syncs PEQ and both WAV & FLAC render wet and bit-identical
    ctrl.setSyncMasterDspToRender(true);
    QCOMPARE(ctrl.getRenderDspSummary()["activeCount"].toInt(), 1);
    std::vector<int32_t> wavWet, flacWet;
    for (int fmt : {0, 1}) {
        const QString tid = ctrl.startTrackRender(QStringLiteral("A"), 1 /*Int24*/, 0 /*Original*/,
                                                  48000.0, false /*dither*/, true /*enableDsp*/, fmt);
        QVERIFY(!tid.isEmpty());
        QVERIFY(waitForRenderIdle(ctrl.renderEngine()));
        DecodedRawAudio dec;
        QVERIFY2(decodeRawWithFFmpeg(ctrl.renderOutputFiles().first(), dec, decErr), qPrintable(decErr));
        QVERIFY(dec.s24Interleaved != origDec.s24Interleaved);
        if (fmt == 0) wavWet = std::move(dec.s24Interleaved);
        else flacWet = std::move(dec.s24Interleaved);
    }
    QCOMPARE(wavWet, flacWet);

    wsMgr.closeWorkspaceForShutdown();
}

void TestRenderFormatConversion::testQmlRenderPanelEndToEndAllFormatsWithPeq() {
    const QString wsDir = m_tempDir->filePath("qml_e2e_ws");
    const QString srcDir = m_tempDir->filePath("qml_e2e_src");
    QVERIFY(QDir().mkpath(wsDir));
    QVERIFY(QDir().mkpath(srcDir));

    const QString srcTrack = srcDir + "/qml_pink_96k.wav";
    QVERIFY(writePinkNoise96k24BitWav(srcTrack, 24000));
    const QString presetPath = writeBassCutTrebleBoostPresetJson(m_tempDir->filePath("qml_peq.json"));
    QVERIFY(!presetPath.isEmpty());

    DecodedRawAudio origDec;
    QString decErr;
    QVERIFY2(decodeRawWithFFmpeg(srcTrack, origDec, decErr), qPrintable(decErr));

    auto& wsMgr = WorkspaceManager::instance();
    wsMgr.simulateAppRestartForTesting();
    QString wsErr;
    QVERIFY2(wsMgr.registerAndOpenWorkspace(wsDir, wsErr), qPrintable(wsErr));

    auto& ctrl = EngineController::instance();
    QVERIFY(ctrl.initialize(/*offlineMode=*/true));
    QVERIFY(ctrl.loadTrack("A", srcTrack));
    QVERIFY(ctrl.applyDspPresetFromFile(presetPath));
    ctrl.setDspNodeBypass(QStringLiteral("PEQ"), false);

    QVERIFY(m_qmlEngine != nullptr);
    QQmlComponent panelComp(m_qmlEngine.get(),
                            QUrl::fromLocalFile(QStringLiteral(DESK32_SOURCE_DIR "/qml/RenderPanel.qml")));
    if (panelComp.isError()) qWarning() << panelComp.errors();
    QVERIFY2(panelComp.status() == QQmlComponent::Ready, qPrintable(panelComp.errorString()));
    std::unique_ptr<QObject> rootObj(panelComp.create());
    QVERIFY2(rootObj != nullptr, qPrintable(panelComp.errorString()));

    auto* formatCombo = rootObj->findChild<QObject*>(QStringLiteral("renderFormatCombo"));
    auto* ditherCheck = rootObj->findChild<QObject*>(QStringLiteral("renderDitherCheck"));
    auto* statusLabel = rootObj->findChild<QObject*>(QStringLiteral("renderDspStatusLabel"));
    auto* renderBtn = rootObj->findChild<QObject*>(QStringLiteral("renderTrackButton"));
    QVERIFY(formatCombo != nullptr);
    QVERIFY(ditherCheck != nullptr);
    QVERIFY(statusLabel != nullptr);
    QVERIFY(renderBtn != nullptr);

    // Status strip must display Active Render DSP: PEQ
    QCoreApplication::processEvents();
    QVERIFY2(statusLabel->property("text").toString().contains(QStringLiteral("PEQ")),
             qPrintable(statusLabel->property("text").toString()));

    // Verify SYNC OFF text explicitly states Dry output
    ctrl.setSyncMasterDspToRender(false);
    QCoreApplication::processEvents();
    QVERIFY2(statusLabel->property("text").toString().contains(QStringLiteral("SYNC OFF")),
             qPrintable(statusLabel->property("text").toString()));
    QVERIFY2(statusLabel->property("text").toString().contains(QStringLiteral("Dry")),
             qPrintable(statusLabel->property("text").toString()));

    // Re-enable SYNC and uncheck dither to mirror real-machine verification
    ctrl.setSyncMasterDspToRender(true);
    ditherCheck->setProperty("checked", false);
    QCoreApplication::processEvents();

    // Click actual QML Render Track button for WAV(0), FLAC(1), ALAC(2), WavPack(3), WAV(0)
    std::vector<std::vector<int32_t>> qmlOutputs;
    for (int fmt : {0, 1, 2, 3, 0}) {
        formatCombo->setProperty("currentIndex", fmt);
        QCoreApplication::processEvents();
        QSignalSpy doneSpy(&ctrl.renderEngine(), &RenderEngine::renderTaskFinished);
        QMetaObject::invokeMethod(renderBtn, "clicked");
        QVERIFY(doneSpy.wait(10000));
        QVERIFY(waitForRenderIdle(ctrl.renderEngine()));
        QCOMPARE(ctrl.renderStatus(), static_cast<int>(RenderStatus::Completed));

        const QString outPath = ctrl.renderOutputFiles().first();
        DecodedRawAudio dec;
        QVERIFY2(decodeRawWithFFmpeg(outPath, dec, decErr), qPrintable(decErr));
        QVERIFY2(dec.s24Interleaved != origDec.s24Interleaved,
                 qPrintable(QString("QML render for format %1 produced dry output!").arg(fmt)));
        qmlOutputs.push_back(std::move(dec.s24Interleaved));
    }

    // All 5 QML renders (WAV, FLAC, ALAC, WavPack, WAV) must be 100% mutually bit-identical
    for (size_t k = 1; k < qmlOutputs.size(); ++k) {
        QCOMPARE(qmlOutputs[k], qmlOutputs[0]);
    }

    QVERIFY(ctrl.applyGlobalDspPreset(QStringLiteral("Unity")));
    wsMgr.closeWorkspaceForShutdown();
}

void TestRenderFormatConversion::testSection3ExactReproAndDitherAndDigestLogs() {
    // 1. Reproduce §3 exact real-machine session sequence (sess-1796025033696-0f914a55):
    //    startup -> session restore (Listening Correction 'Vocal Air' + External Insert slot 2)
    //    -> open workspace -> delete old render outputs -> load Deck A (old output, then original)
    //    -> modal Per-DSP PEQ apply ('BASS CUT & TREBLE BOOST', exact v2 16-band shape with 5 active L/R bands)
    //    -> PEQ bypass disengaged -> Deck A Play / Stop -> Render WAV / FLAC / ALAC / WavPack with apply_dither=true
    // 2. Also verify §5 item 5 mathematically: dry + apply_dither=true MUST alter ~24% of 24-bit samples (never bit-identical)
    // 3. Also verify §5 item 2 / §6: 3-point PEQ digest + RenderTrack execution stats are logged and match preset values.
    const QString wsDir = m_tempDir->filePath("sec3_ws");
    const QString srcDir = m_tempDir->filePath("sec3_src");
    QVERIFY(QDir().mkpath(wsDir));
    QVERIFY(QDir().mkpath(srcDir));

    const QString origTrack = srcDir + "/pink_noise_30s_96k_24bit.wav";
    QVERIFY(writePinkNoise96k24BitWav(origTrack, 48000));

    DecodedRawAudio origDec;
    QString decErr;
    QVERIFY2(decodeRawWithFFmpeg(origTrack, origDec, decErr), qPrintable(decErr));
    QCOMPARE(origDec.sampleRate, 96000u);
    QCOMPARE(origDec.s24Interleaved.size(), static_cast<size_t>(48000 * 2));

    // Create simulated old render folder I and old folders E..H inside workspace
    const QString oldDirI = wsDir + "/I20261130_154208_117";
    const QString oldDirE = wsDir + "/E20261130_152244_001";
    QVERIFY(QDir().mkpath(oldDirI));
    QVERIFY(QDir().mkpath(oldDirE));
    const QString oldTrackI = oldDirI + "/pink_noise_30s_96k_24bit.wav";
    QVERIFY(QFile::copy(origTrack, oldTrackI));
    QVERIFY(QFile::copy(origTrack, oldDirE + "/pink_noise_30s_96k_24bit.wav"));

    // Write session_state.json matching §3 step 1 (Listening Correction = Vocal Air, External Insert slot 2, Master DSP bypassed)
    const QString sessionPath = m_tempDir->filePath("sec3_session_state.json");
    {
        const char* kSessionJson = R"({
            "version": 1,
            "master_dsp": {
                "peq": { "enabled": false, "preamp_db": 0.0, "left_bands": [], "right_bands": [] },
                "geq": { "enabled": false, "gains": [0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0] },
                "filter": { "enabled": false, "hpf_enabled": false, "lpf_enabled": false },
                "compressor": { "enabled": false },
                "limiter": { "enabled": false },
                "reverb": { "enabled": false }
            },
            "listening_correction": {
                "preset_name": "Vocal Air",
                "preamp_db": 0.0,
                "left_bands": [
                    {"frequency": 630.0, "gainDb": -1.0, "Q": 1.0, "type": 0, "enabled": true},
                    {"frequency": 2500.0, "gainDb": 2.0, "Q": 1.0, "type": 0, "enabled": true},
                    {"frequency": 6300.0, "gainDb": 3.0, "Q": 1.0, "type": 0, "enabled": true}
                ],
                "right_bands": [
                    {"frequency": 630.0, "gainDb": -1.0, "Q": 1.0, "type": 0, "enabled": true},
                    {"frequency": 2500.0, "gainDb": 2.0, "Q": 1.0, "type": 0, "enabled": true},
                    {"frequency": 6300.0, "gainDb": 3.0, "Q": 1.0, "type": 0, "enabled": true}
                ]
            },
            "external_insert": {
                "insert_position": 2,
                "disconnect_policy": 0
            },
            "render_nodes": {
                "sync_master_dsp": true,
                "PEQ": true, "GEQ": true, "Filter": true,
                "Compressor": true, "Reverb": true, "Limiter": true
            },
            "global_dsp_bypass": false
        })";
        QFile sf(sessionPath);
        QVERIFY(sf.open(QIODevice::WriteOnly));
        sf.write(kSessionJson);
    }

    // Write exact v2 Per-DSP PEQ user preset file matching §2 BASS_CUT___TREBLE_BOOST.json
    auto& ctrl = EngineController::instance();
    const QString presetDir = m_tempDir->filePath("test_presets/dsp/peq");
    QVERIFY(QDir().mkpath(presetDir));
    const QString presetFilePath = presetDir + "/BASS_CUT___TREBLE_BOOST.json";
    {
        auto buildSide = [](double f0, double g0, double f1, double g1,
                            double f2, double g2, double f3, double g3, double f4, double g4) {
            QJsonArray arr;
            struct BSpec { double f; double g; bool en; };
            const std::vector<BSpec> active = {
                {f0, g0, true}, {f1, g1, true}, {f2, g2, true}, {f3, g3, true}, {f4, g4, true}
            };
            for (int i = 0; i < 16; ++i) {
                QJsonObject b;
                if (i < 5) {
                    b.insert("freq_hz", active[static_cast<size_t>(i)].f);
                    b.insert("gain_db", active[static_cast<size_t>(i)].g);
                    b.insert("q", 0.707);
                    b.insert("type", "peak");
                    b.insert("enabled", true);
                } else {
                    b.insert("freq_hz", 1000.0);
                    b.insert("gain_db", 0.0);
                    b.insert("q", 0.707);
                    b.insert("type", "peak");
                    b.insert("enabled", false);
                }
                arr.append(b);
            }
            QJsonObject side;
            side.insert("bands", arr);
            return side;
        };
        QJsonObject dsp;
        dsp.insert("preamp_db", 0.0);
        dsp.insert("left", buildSide(20.0, -18.0, 43.8, -12.64, 4634.0, 18.0, 12594.0, 18.0, 20000.0, 18.0));
        dsp.insert("right", buildSide(20.0, -18.0, 44.5, -14.16, 5109.0, 18.0, 12793.0, 18.0, 20000.0, 18.0));
        QJsonObject root;
        root.insert("format", "desk32-dsp-preset");
        root.insert("version", 2);
        root.insert("kind", "per-dsp");
        root.insert("scope", "mastering-chain");
        root.insert("target", "peq");
        root.insert("id", "user.bass-cut-treble-boost-sec3");
        root.insert("name", "BASS CUT & TREBLE BOOST");
        root.insert("is_factory", false);
        root.insert("dsp", dsp);
        QFile pf(presetFilePath);
        QVERIFY(pf.open(QIODevice::WriteOnly));
        pf.write(QJsonDocument(root).toJson(QJsonDocument::Indented));
    }

    auto& wsMgr = WorkspaceManager::instance();
    wsMgr.simulateAppRestartForTesting();

    // §3 Step 1: Startup + session restore (Vocal Air + External Insert slot 2)
    QVERIFY(ctrl.initialize(/*offlineMode=*/true));
    QVERIFY(ctrl.restoreSessionState(sessionPath));
    QCOMPARE(ctrl.externalInsertPosition(), 2);
    QCOMPARE(ctrl.listeningPresetName(), QStringLiteral("Vocal Air"));

    // §3 Step 2: Open workspace
    QString wsErr;
    QVERIFY2(wsMgr.registerAndOpenWorkspace(wsDir, wsErr), qPrintable(wsErr));

    // §5 Item 5 proof BEFORE PEQ is enabled: dry (PEQ bypassed) + apply_dither=true MUST alter ~24% of 24-bit samples
    QVERIFY(ctrl.loadTrack("A", origTrack));
    {
        std::vector<std::vector<int32_t>> dryDithered;
        for (int fmt = 0; fmt <= 3; ++fmt) {
            const QString tid = ctrl.startTrackRender(QStringLiteral("A"), 1 /*Int24*/, 0 /*Original*/,
                                                      48000.0, true /*apply_dither=true*/, true /*enableDsp*/, fmt);
            QVERIFY(!tid.isEmpty());
            QVERIFY(waitForRenderIdle(ctrl.renderEngine()));
            DecodedRawAudio dec;
            QVERIFY2(decodeRawWithFFmpeg(ctrl.renderOutputFiles().first(), dec, decErr), qPrintable(decErr));
            size_t diffCnt = 0;
            int32_t maxIntDiff = 0;
            for (size_t i = 0; i < dec.s24Interleaved.size(); ++i) {
                const int32_t d = std::abs(dec.s24Interleaved[i] - origDec.s24Interleaved[i]);
                if (d > 0) {
                    ++diffCnt;
                    maxIntDiff = std::max(maxIntDiff, d);
                }
            }
            // TPDF dither on 24-bit PCM changes ~24.4% of samples by +-1 LSB (never bit-identical to original)
            QVERIFY2(diffCnt > dec.s24Interleaved.size() / 5,
                     qPrintable(QString("Dry + apply_dither=true changed too few samples for fmt=%1: %2")
                                    .arg(fmt).arg(diffCnt)));
            QVERIFY2(maxIntDiff <= 2, qPrintable(QString("Unexpected dry dither max diff: %1").arg(maxIntDiff)));
            dryDithered.push_back(std::move(dec.s24Interleaved));
        }
        for (size_t k = 1; k < dryDithered.size(); ++k) {
            QCOMPARE(dryDithered[k], dryDithered[0]);
        }
    }

    // §3 Step 3 & 4: Load old output I to Deck A, delete old outputs E & I, reload original to Deck A
    QVERIFY(ctrl.loadTrack("A", oldTrackI));
    QVERIFY(QDir(oldDirE).removeRecursively());
    QVERIFY(QDir(oldDirI).removeRecursively());
    wsMgr.refreshIndexAfterInternalWrite();
    QVERIFY(ctrl.loadTrack("A", origTrack));

    // §3 Step 5: Apply Per-DSP PEQ preset via exact modal path (applyPerDspPreset with id)
    QVERIFY(ctrl.applyPerDspPreset(QStringLiteral("peq"), QStringLiteral("user.bass-cut-treble-boost-sec3")));

    // §3 Step 6: PEQ Bypass Disengaged
    ctrl.setDspNodeBypass(QStringLiteral("PEQ"), false);

    // §3 Step 7: Deck A Play -> Stop
    ctrl.play(QStringLiteral("A"));
    QTest::qWait(80);
    ctrl.stop(QStringLiteral("A"));

    // §3 Step 8: Render O (WAV) -> P (FLAC) -> Q (ALAC) -> R (WavPack) with apply_dither=true
    std::vector<std::vector<int32_t>> sec3Outputs;
    QStringList taskIds;
    for (int fmt = 0; fmt <= 3; ++fmt) {
        const QString tid = ctrl.startTrackRender(QStringLiteral("A"), 1 /*Int24*/, 0 /*Original*/,
                                                  48000.0, true /*apply_dither=true*/, true /*enableDsp*/, fmt);
        QVERIFY(!tid.isEmpty());
        taskIds.append(tid);
        QVERIFY(waitForRenderIdle(ctrl.renderEngine()));
        QCOMPARE(ctrl.renderStatus(), static_cast<int>(RenderStatus::Completed));

        const QString outPath = ctrl.renderOutputFiles().first();
        DecodedRawAudio dec;
        QVERIFY2(decodeRawWithFFmpeg(outPath, dec, decErr), qPrintable(decErr));
        QCOMPARE(dec.s24Interleaved.size(), origDec.s24Interleaved.size());
        size_t diffCnt = 0;
        double maxDiff = 0.0;
        for (size_t i = 0; i < dec.s24Interleaved.size(); ++i) {
            if (dec.s24Interleaved[i] != origDec.s24Interleaved[i]) {
                ++diffCnt;
                maxDiff = std::max(maxDiff, std::abs(static_cast<double>(dec.s24Interleaved[i] - origDec.s24Interleaved[i])) / 8388608.0);
            }
        }
        QVERIFY2(diffCnt > dec.s24Interleaved.size() / 2,
                 qPrintable(QString("§3 repro fmt=%1 did NOT apply PEQ! diffCnt=%2").arg(fmt).arg(diffCnt)));
        QVERIFY2(maxDiff > 0.5, qPrintable(QString("§3 repro fmt=%1 maxDiff too small: %2").arg(fmt).arg(maxDiff)));
        sec3Outputs.push_back(std::move(dec.s24Interleaved));
    }

    // All 4 outputs (WAV / FLAC / ALAC / WavPack) MUST be 100% mutually bit-identical
    for (size_t k = 1; k < sec3Outputs.size(); ++k) {
        QCOMPARE(sec3Outputs[k], sec3Outputs[0]);
    }

    // §5 Item 2 / §6: Verify 3-point PEQ digest + RenderTrack execution stats in LogService
    desk32::core::log::LogService::instance().flush();
    const auto allEvents = desk32::core::log::LogService::instance().queryLogs();

    bool verifiedPresetApplyDigest = false;
    bool verifiedQueuePostSyncDigest = false;
    bool verifiedJobStartSnapshotDigest = false;
    bool verifiedTrackExecStats = false;

    auto verifyPeqDigestObj = [](const QJsonObject& dig, bool expectEnabled) {
        QCOMPARE(dig.value("enabled").toBool(), expectEnabled);
        QCOMPARE(dig.value("preamp_db").toDouble(), 0.0);
        QCOMPARE(dig.value("enabled_bands_l").toInt(), 5);
        QCOMPARE(dig.value("enabled_bands_r").toInt(), 5);
        QCOMPARE(dig.value("nonzero_bands_l").toInt(), 5);
        QCOMPARE(dig.value("nonzero_bands_r").toInt(), 5);
        QVERIFY(std::abs(dig.value("gain_sum_l").toDouble() - 23.36) < 0.01);
        QVERIFY(std::abs(dig.value("gain_sum_r").toDouble() - 21.84) < 0.01);
        QVERIFY(std::abs(dig.value("abs_gain_sum_l").toDouble() - 84.64) < 0.01);
        QVERIFY(std::abs(dig.value("abs_gain_sum_r").toDouble() - 86.16) < 0.01);
        QVERIFY(!dig.contains("bands_l"));
        QVERIFY(!dig.contains("bands_r"));
    };

    for (const auto& ev : allEvents) {
        const QJsonObject det = QJsonDocument::fromJson(QByteArray::fromStdString(ev.detailsJson)).object();
        if (ev.operation == "ApplyDspPreset" && det.value("preset_id").toString() == "user.bass-cut-treble-boost-sec3") {
            QCOMPARE(det.value("sync_master_dsp").toBool(), true);
            QCOMPARE(det.value("include_peq").toBool(), true);
            // At preset apply time (before Step 6 NodeBypass), PEQ node is still bypassed, but all 5 L/R bands are loaded
            verifyPeqDigestObj(det.value("ui_peq").toObject(), false);
            verifyPeqDigestObj(det.value("template_peq").toObject(), false);
            verifiedPresetApplyDigest = true;
        } else if (ev.operation == "QueueTrackRender" && det.value("task_id").toString() == taskIds.first()) {
            QCOMPARE(det.value("sync_master_dsp").toBool(), true);
            QCOMPARE(det.value("enable_master_dsp").toBool(), true);
            QCOMPARE(det.value("include_peq").toBool(), true);
            QCOMPARE(det.value("apply_dither").toBool(), true);
            verifyPeqDigestObj(det.value("ui_peq").toObject(), true);
            verifyPeqDigestObj(det.value("template_peq").toObject(), true);
            verifiedQueuePostSyncDigest = true;
        } else if (ev.operation == "TrackRender" && ev.status == "Info" &&
                   ev.operationId == ("RENDER_" + taskIds.first().toStdString())) {
            QCOMPARE(det.value("enable_master_dsp").toBool(), true);
            QCOMPARE(det.value("include_peq").toBool(), true);
            QCOMPARE(det.value("dsp_peq_enabled").toBool(), true);
            verifyPeqDigestObj(det.value("snapshot_peq").toObject(), true);
            verifiedJobStartSnapshotDigest = true;
        } else if (ev.operation == "RenderTrack" && ev.status == "Success" &&
                   ev.parentOperationId == ("RENDER_" + taskIds.first().toStdString())) {
            QCOMPARE(det.value("chain_enabled").toBool(), true);
            QCOMPARE(det.value("chain_peq_enabled").toBool(), true);
            QCOMPARE(det.value("dither_applied").toBool(), true);
            QCOMPARE(det.value("frames_processed").toInteger(), static_cast<qint64>(48000));
            QVERIFY(det.value("dsp_samples_modified").toInteger() > 48000);
            QVERIFY(det.value("dsp_max_abs_diff").toDouble() > 0.5);
            QVERIFY(det.value("dsp_rms_diff_dbfs").toDouble() > -30.0);
            QVERIFY(!det.value("final_output_path").toString().isEmpty());
            verifyPeqDigestObj(det.value("chain_peq").toObject(), true);
            verifiedTrackExecStats = true;
        }
    }

    QVERIFY2(verifiedPresetApplyDigest, "Missing ApplyDspPreset PEQ digest in log");
    QVERIFY2(verifiedQueuePostSyncDigest, "Missing QueueTrackRender post-sync PEQ digest in log");
    QVERIFY2(verifiedJobStartSnapshotDigest, "Missing TrackRender job-start snapshot PEQ digest in log");
    QVERIFY2(verifiedTrackExecStats, "Missing RenderTrack execution stats + chain_peq digest in log");

    QVERIFY(ctrl.applyGlobalDspPreset(QStringLiteral("Unity")));
    wsMgr.closeWorkspaceForShutdown();
}

void TestRenderFormatConversion::testDspDiffStatsMatchWrittenAudioAcrossClampedOutputs() {
    const QString wsDir = m_tempDir->filePath("dsp_stats_ws");
    const QString srcDir = m_tempDir->filePath("dsp_stats_src");
    QVERIFY(QDir().mkpath(wsDir));
    QVERIFY(QDir().mkpath(srcDir));

    const QString origTrack = srcDir + "/pink_96k_24bit.wav";
    QVERIFY(writePinkNoise96k24BitWav(origTrack, 48000));

    DecodedRawAudio origDec;
    QString decErr;
    QVERIFY2(decodeRawWithFFmpeg(origTrack, origDec, decErr), qPrintable(decErr));
    QCOMPARE(origDec.sampleRate, 96000);
    QCOMPARE(origDec.s24Interleaved.size(), static_cast<size_t>(48000 * 2));

    auto origToDouble = [](int32_t s24) -> double {
        return static_cast<double>(s24) / 8388608.0;
    };

    auto& wsMgr = WorkspaceManager::instance();
    wsMgr.simulateAppRestartForTesting();
    QString wsErr;
    QVERIFY2(wsMgr.registerAndOpenWorkspace(wsDir, wsErr), qPrintable(wsErr));

    auto& ctrl = EngineController::instance();
    QVERIFY(ctrl.initialize(/*offlineMode=*/true));
    QVERIFY(ctrl.applyGlobalDspPreset(QStringLiteral("Unity")));
    QVERIFY(ctrl.loadTrack("A", origTrack));

    auto findRenderTrackStats = [](const QString& taskId, QJsonObject& outDet) -> bool {
        desk32::core::log::LogService::instance().flush();
        const auto events = desk32::core::log::LogService::instance().queryLogs();
        const std::string parentOp = ("RENDER_" + taskId).toStdString();
        for (const auto& ev : events) {
            if (ev.operation == "RenderTrack" && ev.status == "Success" &&
                ev.parentOperationId == parentOp) {
                outDet = QJsonDocument::fromJson(QByteArray::fromStdString(ev.detailsJson)).object();
                return true;
            }
        }
        return false;
    };

    struct DiffMetrics {
        uint64_t diffCount = 0;
        double maxAbs = 0.0;
        double rmsDbfs = -999.0;
    };
    auto measureDecodedDiff = [&](const DecodedRawAudio& dec) -> DiffMetrics {
        DiffMetrics m;
        const size_t n = origDec.s24Interleaved.size();
        double sumSq = 0.0;
        for (size_t i = 0; i < n; ++i) {
            const double refVal = origToDouble(origDec.s24Interleaved[i]);
            const double outVal = !dec.fltInterleaved.empty()
                                      ? static_cast<double>(dec.fltInterleaved[i])
                                      : origToDouble(dec.s24Interleaved[i]);
            const double d = std::abs(outVal - refVal);
            if (d > 0.0) {
                ++m.diffCount;
                if (d > m.maxAbs) m.maxAbs = d;
                sumSq += d * d;
            }
        }
        const double rms = (n > 0 && sumSq > 0.0) ? std::sqrt(sumSq / static_cast<double>(n)) : 0.0;
        m.rmsDbfs = (rms > 0.0) ? (20.0 * std::log10(rms)) : -999.0;
        return m;
    };

    // 1. Dry render + dither ON must still log zero DSP modification stats
    {
        const QString tid = ctrl.startTrackRender(QStringLiteral("A"), 1 /*Int24*/, 0 /*Original*/,
                                                  48000.0, true /*apply_dither=true*/, true /*enableDsp*/, 0 /*WAV*/);
        QVERIFY(!tid.isEmpty());
        QVERIFY(waitForRenderIdle(ctrl.renderEngine()));
        QJsonObject det;
        QVERIFY(findRenderTrackStats(tid, det));
        QCOMPARE(det.value("dsp_samples_modified").toInteger(), static_cast<qint64>(0));
        QCOMPARE(det.value("dsp_max_abs_diff").toDouble(), 0.0);
        QCOMPARE(det.value("dsp_rms_diff_dbfs").toDouble(), -999.0);
    }

    // 2. High-boost PEQ (BASS CUT & TREBLE BOOST) where unclamped RenderChain output exceeds [-1.0, 1.0].
    //    Verify 24-bit WAV/FLAC/ALAC/WavPack AND Float32 WAV log stats matching the actual clamped output files.
    const QString presetPath = writeBassCutTrebleBoostPresetJson(m_tempDir->filePath("BASS_CUT_TREBLE_BOOST_STATS.json"));
    QVERIFY(!presetPath.isEmpty());
    QVERIFY(ctrl.applyDspPresetFromFile(presetPath));
    ctrl.setDspNodeBypass(QStringLiteral("PEQ"), false);

    struct TargetCase {
        int fmt;
        int bitDepth;
    };
    const std::vector<TargetCase> cases = {
        {0, 1}, // WAV 24-bit
        {1, 1}, // FLAC 24-bit
        {2, 1}, // ALAC 24-bit
        {3, 1}, // WavPack 24-bit
        {0, 2}, // WAV Float32
    };

    double baselineMaxAbs = -1.0;
    double baselineRmsDbfs = 0.0;
    qint64 baselineModified = -1;

    for (const auto& tc : cases) {
        const QString tid = ctrl.startTrackRender(QStringLiteral("A"), tc.bitDepth, 0 /*Original*/,
                                                  48000.0, false /*dither*/, true /*enableDsp*/, tc.fmt);
        QVERIFY(!tid.isEmpty());
        QVERIFY(waitForRenderIdle(ctrl.renderEngine()));
        QCOMPARE(ctrl.renderStatus(), static_cast<int>(RenderStatus::Completed));

        QJsonObject det;
        QVERIFY(findRenderTrackStats(tid, det));
        const qint64 loggedModified = det.value("dsp_samples_modified").toInteger();
        const double loggedMaxAbs = det.value("dsp_max_abs_diff").toDouble();
        const double loggedRmsDbfs = det.value("dsp_rms_diff_dbfs").toDouble();

        // Clamped output against [-0.45, 0.45] input must have max diff <= 1.45 (not ~4.9 unclamped)
        QVERIFY2(loggedMaxAbs > 0.5 && loggedMaxAbs <= 1.45,
                 qPrintable(QString("Unexpected unclamped dsp_max_abs_diff=%1").arg(loggedMaxAbs)));
        QVERIFY2(loggedRmsDbfs < 0.0 && loggedRmsDbfs > -10.0,
                 qPrintable(QString("Unexpected unclamped dsp_rms_diff_dbfs=%1").arg(loggedRmsDbfs)));

        if (baselineModified < 0) {
            baselineModified = loggedModified;
            baselineMaxAbs = loggedMaxAbs;
            baselineRmsDbfs = loggedRmsDbfs;
        } else {
            QCOMPARE(loggedModified, baselineModified);
            QCOMPARE(loggedMaxAbs, baselineMaxAbs);
            QCOMPARE(loggedRmsDbfs, baselineRmsDbfs);
        }

        DecodedRawAudio dec;
        QVERIFY2(decodeRawWithFFmpeg(ctrl.renderOutputFiles().first(), dec, decErr), qPrintable(decErr));
        const DiffMetrics actual = measureDecodedDiff(dec);

        // Max abs diff and RMS diff must match actual written audio within quantization/float32 precision
        QVERIFY2(std::abs(loggedMaxAbs - actual.maxAbs) < 1e-6,
                 qPrintable(QString("fmt=%1 depth=%2 loggedMaxAbs=%3 actual=%4")
                                .arg(tc.fmt).arg(tc.bitDepth).arg(loggedMaxAbs, 0, 'g', 12).arg(actual.maxAbs, 0, 'g', 12)));
        QVERIFY2(std::abs(loggedRmsDbfs - actual.rmsDbfs) < 1e-4,
                 qPrintable(QString("fmt=%1 depth=%2 loggedRms=%3 actual=%4")
                                .arg(tc.fmt).arg(tc.bitDepth).arg(loggedRmsDbfs, 0, 'g', 12).arg(actual.rmsDbfs, 0, 'g', 12)));

        if (tc.bitDepth == 2) {
            QCOMPARE(static_cast<uint64_t>(loggedModified), actual.diffCount);
        }
    }

    QVERIFY(ctrl.applyGlobalDspPreset(QStringLiteral("Unity")));
    wsMgr.closeWorkspaceForShutdown();
}

QTEST_MAIN(TestRenderFormatConversion)
#include "test_render_format_conversion.moc"

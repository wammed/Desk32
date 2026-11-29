#include <QtTest/QtTest>
#include <QDir>
#include <QFile>
#include <QProcess>
#include <QRegularExpression>
#include <QTemporaryDir>

#include "core/EngineController.hpp"
#include "engine/dsp/TruePeakDetector.hpp"
#include "engine/pipeline/AudioPipeline.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <new>
#include <numbers>
#include <vector>

namespace {

// Global atomic allocation counter for verifying zero heap allocation in RT process() paths.
// Uses std::atomic (matching test_reference_decks.cpp) to avoid TLS teardown hazards at exit.
std::atomic<bool> g_trackAllocs{false};
std::atomic<uint64_t> g_allocCount{0};

struct ScopedAllocGuard {
    ScopedAllocGuard() noexcept {
        g_allocCount.store(0, std::memory_order_relaxed);
        g_trackAllocs.store(true, std::memory_order_release);
    }
    ~ScopedAllocGuard() noexcept {
        g_trackAllocs.store(false, std::memory_order_release);
    }
    [[nodiscard]] uint64_t count() const noexcept {
        return g_allocCount.load(std::memory_order_acquire);
    }
};

void writeFloat32StereoWav(const QString& path,
                           const std::vector<double>& left,
                           const std::vector<double>& right,
                           uint32_t sampleRate) {
    const uint32_t frames = static_cast<uint32_t>(std::min(left.size(), right.size()));
    const uint32_t dataBytes = frames * 2u * sizeof(float);
    const uint32_t riffSize = 36u + dataBytes;

    QFile f(path);
    QVERIFY(f.open(QIODevice::WriteOnly));

    auto writeU32 = [&](uint32_t v) {
        char b[4] = {
            static_cast<char>(v & 0xFFu),
            static_cast<char>((v >> 8u) & 0xFFu),
            static_cast<char>((v >> 16u) & 0xFFu),
            static_cast<char>((v >> 24u) & 0xFFu),
        };
        f.write(b, 4);
    };
    auto writeU16 = [&](uint16_t v) {
        char b[2] = {
            static_cast<char>(v & 0xFFu),
            static_cast<char>((v >> 8u) & 0xFFu),
        };
        f.write(b, 2);
    };

    f.write("RIFF", 4);
    writeU32(riffSize);
    f.write("WAVE", 4);
    f.write("fmt ", 4);
    writeU32(16u);
    writeU16(3u); // IEEE float
    writeU16(2u); // stereo
    writeU32(sampleRate);
    writeU32(sampleRate * 8u);
    writeU16(8u);
    writeU16(32u);
    f.write("data", 4);
    writeU32(dataBytes);

    std::vector<float> interleaved(static_cast<size_t>(frames) * 2u);
    for (uint32_t i = 0; i < frames; ++i) {
        interleaved[static_cast<size_t>(i) * 2u] = static_cast<float>(left[i]);
        interleaved[static_cast<size_t>(i) * 2u + 1u] = static_cast<float>(right[i]);
    }
    f.write(reinterpret_cast<const char*>(interleaved.data()),
            static_cast<qint64>(interleaved.size() * sizeof(float)));
    f.close();
}

double linearToDb(double lin) {
    return (lin > 1e-12) ? (20.0 * std::log10(lin)) : -240.0;
}

} // namespace

#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmismatched-new-delete"
#endif

void* operator new(std::size_t size) {
    if (g_trackAllocs.load(std::memory_order_relaxed)) {
        g_allocCount.fetch_add(1, std::memory_order_relaxed);
    }
    if (void* p = std::malloc(size ? size : 1)) {
        return p;
    }
    throw std::bad_alloc();
}

void* operator new(std::size_t size, const std::nothrow_t&) noexcept {
    if (g_trackAllocs.load(std::memory_order_relaxed)) {
        g_allocCount.fetch_add(1, std::memory_order_relaxed);
    }
    return std::malloc(size ? size : 1);
}

void* operator new[](std::size_t size) {
    if (g_trackAllocs.load(std::memory_order_relaxed)) {
        g_allocCount.fetch_add(1, std::memory_order_relaxed);
    }
    if (void* p = std::malloc(size ? size : 1)) {
        return p;
    }
    throw std::bad_alloc();
}

void* operator new[](std::size_t size, const std::nothrow_t&) noexcept {
    if (g_trackAllocs.load(std::memory_order_relaxed)) {
        g_allocCount.fetch_add(1, std::memory_order_relaxed);
    }
    return std::malloc(size ? size : 1);
}

void* operator new(std::size_t size, std::align_val_t al) {
    if (g_trackAllocs.load(std::memory_order_relaxed)) {
        g_allocCount.fetch_add(1, std::memory_order_relaxed);
    }
    void* ptr = nullptr;
    const size_t align = std::max<size_t>(sizeof(void*), static_cast<size_t>(al));
    if (posix_memalign(&ptr, align, size ? size : 1) != 0) {
        throw std::bad_alloc();
    }
    return ptr;
}

void* operator new[](std::size_t size, std::align_val_t al) {
    if (g_trackAllocs.load(std::memory_order_relaxed)) {
        g_allocCount.fetch_add(1, std::memory_order_relaxed);
    }
    void* ptr = nullptr;
    const size_t align = std::max<size_t>(sizeof(void*), static_cast<size_t>(al));
    if (posix_memalign(&ptr, align, size ? size : 1) != 0) {
        throw std::bad_alloc();
    }
    return ptr;
}

void operator delete(void* ptr) noexcept {
    std::free(ptr);
}

void operator delete[](void* ptr) noexcept {
    std::free(ptr);
}

void operator delete(void* ptr, std::size_t) noexcept {
    std::free(ptr);
}

void operator delete[](void* ptr, std::size_t) noexcept {
    std::free(ptr);
}

void operator delete(void* ptr, std::align_val_t) noexcept {
    std::free(ptr);
}

void operator delete[](void* ptr, std::align_val_t) noexcept {
    std::free(ptr);
}

void operator delete(void* ptr, std::size_t, std::align_val_t) noexcept {
    std::free(ptr);
}

void operator delete[](void* ptr, std::size_t, std::align_val_t) noexcept {
    std::free(ptr);
}

#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

using desk32::core::EngineController;
using desk32::engine::dsp::TruePeakDetector;
using desk32::engine::format::SampleFormat;
using desk32::engine::pipeline::AudioPipeline;

class TestTruePeak : public QObject {
    Q_OBJECT

private slots:
    void testFilterDesignAndSymmetry() {
        TruePeakDetector det;
        det.prepare(48000.0, 512);
        QVERIFY(det.isPrepared());
        QCOMPARE(det.sampleRate(), 48000.0);
        QCOMPARE(det.maxBlockSize(), size_t(512));
        QCOMPARE(TruePeakDetector::OVERSAMPLE_FACTOR, size_t(4));
        QCOMPARE(TruePeakDetector::TAPS_PER_PHASE, size_t(16));
        QCOMPARE(TruePeakDetector::TOTAL_TAPS, size_t(65));

        // 1. Exact Type I linear-phase symmetry h[n] == h[N - 1 - n]
        const auto& h = det.prototypeCoefficients();
        for (size_t n = 0; n < TruePeakDetector::CENTER_TAP; ++n) {
            QCOMPARE(h[n], h[TruePeakDetector::TOTAL_TAPS - 1 - n]);
        }

        // 2. Phase 0 is exact Kronecker delta at PHASE0_DELAY_INDEX
        const auto& p0 = det.phaseCoefficients(0);
        for (size_t i = 0; i < TruePeakDetector::TAPS_PER_PHASE; ++i) {
            const double expected = (i == TruePeakDetector::PHASE0_DELAY_INDEX) ? 1.0 : 0.0;
            QVERIFY(std::abs(p0[i] - expected) < 1e-15);
        }

        // 3. Polyphase symmetry: Phase 1 == reverse(Phase 3), Phase 2 is self-symmetric, DC gain == 1.0
        const auto& p1 = det.phaseCoefficients(1);
        const auto& p2 = det.phaseCoefficients(2);
        const auto& p3 = det.phaseCoefficients(3);
        double sum1 = 0.0, sum2 = 0.0, sum3 = 0.0;
        for (size_t i = 0; i < TruePeakDetector::TAPS_PER_PHASE; ++i) {
            const size_t rev = TruePeakDetector::TAPS_PER_PHASE - 1 - i;
            QVERIFY(std::abs(p1[i] - p3[rev]) < 1e-15);
            QVERIFY(std::abs(p2[i] - p2[rev]) < 1e-15);
            sum1 += p1[i];
            sum2 += p2[i];
            sum3 += p3[i];
        }
        QVERIFY(std::abs(sum1 - 1.0) < 1e-12);
        QVERIFY(std::abs(sum2 - 1.0) < 1e-12);
        QVERIFY(std::abs(sum3 - 1.0) < 1e-12);

        // 4. Measure stopband attenuation and passband flatness on normalized polyphase filter
        std::array<double, TruePeakDetector::TOTAL_TAPS> hNorm = h;
        for (size_t phase = 1; phase < 4; ++phase) {
            const auto& pc = det.phaseCoefficients(phase);
            for (size_t i = 0; i < TruePeakDetector::TAPS_PER_PHASE; ++i) {
                const size_t k = TruePeakDetector::TAPS_PER_PHASE - 1 - i;
                hNorm[4 * k + phase] = pc[i];
            }
        }
        auto magDbAtFsRatio = [&](double fOverFs) {
            const double f4x = fOverFs / 4.0;
            double re = 0.0;
            for (size_t n = 0; n < TruePeakDetector::TOTAL_TAPS; ++n) {
                const double d = static_cast<double>(n) - static_cast<double>(TruePeakDetector::CENTER_TAP);
                re += hNorm[n] * std::cos(2.0 * std::numbers::pi * f4x * d);
            }
            return 20.0 * std::log10(std::max(std::abs(re) / 4.0, 1e-15));
        };

        const double pb15k = magDbAtFsRatio(15000.0 / 48000.0);
        const double pb18k = magDbAtFsRatio(18000.0 / 48000.0);
        const double pb20k = magDbAtFsRatio(20000.0 / 48000.0);

        // Find maximum stopband sidelobe peak for f > 0.5 * fs up to 2.0 * fs
        std::vector<double> sbMags;
        for (int idx = 250; idx <= 1000; ++idx) {
            sbMags.push_back(magDbAtFsRatio(static_cast<double>(idx) / 500.0));
        }
        double maxStopbandLobeDb = -200.0;
        for (size_t i = 1; i + 1 < sbMags.size(); ++i) {
            if (sbMags[i] > sbMags[i - 1] && sbMags[i] > sbMags[i + 1]) {
                maxStopbandLobeDb = std::max(maxStopbandLobeDb, sbMags[i]);
            }
        }
        std::fprintf(stderr,
                     "[TruePeakDesign] N=%zu (M=%zu/ph) Kaiser beta=%.1f | PB@48k: 15k=%+.3fdB, 18k=%+.3fdB, 20k=%+.3fdB | StopbandMax=%.2fdB\n",
                     TruePeakDetector::TOTAL_TAPS, TruePeakDetector::TAPS_PER_PHASE,
                     TruePeakDetector::KAISER_BETA, pb15k, pb18k, pb20k, maxStopbandLobeDb);
        QVERIFY(std::abs(pb15k) < 0.01);
        QVERIFY(std::abs(pb18k) < 0.10);
        QVERIFY(maxStopbandLobeDb <= -75.0);
    }

    void testInterSamplePeakAccuracyAndFfmpegCrossCheck() {
        constexpr uint32_t sr = 48000;
        constexpr size_t totalFrames = 48000; // 1.0 s
        constexpr size_t fade = 2048;
        const double samplePeakTarget = 0.95; // -0.4455 dBFS
        const double truePeakTheoryL = samplePeakTarget * std::sqrt(2.0); // +2.5648 dBTP
        const double truePeakTheoryR = 0.50; // -6.0206 dBTP

        std::vector<double> sigL(totalFrames), sigR(totalFrames);
        for (size_t i = 0; i < totalFrames; ++i) {
            double env = 1.0;
            if (i < fade) {
                env = 0.5 * (1.0 - std::cos(std::numbers::pi * static_cast<double>(i) / static_cast<double>(fade)));
            } else if (i >= totalFrames - fade) {
                env = 0.5 * (1.0 - std::cos(std::numbers::pi * static_cast<double>(totalFrames - 1 - i) / static_cast<double>(fade)));
            }
            // L: fs/4 sine at phase pi/4 -> samples hit +/-0.95 while inter-sample peak reaches +/-0.95*sqrt(2)
            sigL[i] = env * truePeakTheoryL * std::sin(2.0 * std::numbers::pi * 0.25 * static_cast<double>(i) + (std::numbers::pi / 4.0));
            // R: 997 Hz sine at 0.50 (-6.0206 dBFS / -6.0206 dBTP)
            sigR[i] = env * truePeakTheoryR * std::sin(2.0 * std::numbers::pi * 997.0 * static_cast<double>(i) / static_cast<double>(sr));
        }

        // Measure in realistic 256-frame blocks
        TruePeakDetector det;
        det.prepare(static_cast<double>(sr), 256);
        double maxSpL = 0.0, maxSpR = 0.0;
        double maxTpL = 0.0, maxTpR = 0.0;
        for (size_t off = 0; off < totalFrames; off += 256) {
            const size_t n = std::min<size_t>(256, totalFrames - off);
            for (size_t i = 0; i < n; ++i) {
                maxSpL = std::max(maxSpL, std::abs(sigL[off + i]));
                maxSpR = std::max(maxSpR, std::abs(sigR[off + i]));
            }
            double bTpL = 0.0, bTpR = 0.0;
            det.process(sigL.data() + off, sigR.data() + off, n, bTpL, bTpR);
            maxTpL = std::max(maxTpL, bTpL);
            maxTpR = std::max(maxTpR, bTpR);
        }

        const double spLDb = linearToDb(maxSpL);
        const double tpLDb = linearToDb(maxTpL);
        const double theoryLDb = linearToDb(truePeakTheoryL);
        const double spRDb = linearToDb(maxSpR);
        const double tpRDb = linearToDb(maxTpR);
        const double theoryRDb = linearToDb(truePeakTheoryR);

        std::fprintf(stderr,
                     "[TruePeakAccuracy] L (fs/4 @ pi/4): SP=%.4f dBFS | Theory TP=%.4f dBTP | Measured TP=%.4f dBTP (err=%+.4f dB)\n",
                     spLDb, theoryLDb, tpLDb, tpLDb - theoryLDb);
        std::fprintf(stderr,
                     "[TruePeakAccuracy] R (997Hz sine):  SP=%.4f dBFS | Theory TP=%.4f dBTP | Measured TP=%.4f dBTP (err=%+.4f dB)\n",
                     spRDb, theoryRDb, tpRDb, tpRDb - theoryRDb);

        QVERIFY(maxTpL > maxSpL + 0.35);
        QVERIFY(std::abs(tpLDb - theoryLDb) < 0.02);
        QVERIFY(maxTpR >= maxSpR - 1e-12);
        QVERIFY(std::abs(tpRDb - theoryRDb) < 0.02);

        // Multi-rate check (44.1k, 96k, 192k) and steady-state DC check
        for (double testSr : {44100.0, 96000.0, 192000.0}) {
            det.prepare(testSr, 128);
            std::vector<double> dcL(128, 0.75), dcR(128, -0.40);
            double tpL = 0.0, tpR = 0.0;
            // Warm up 16-tap FIR delay line past step transient, then verify steady-state DC gain == 1.0
            det.process(dcL.data(), dcR.data(), dcL.size(), tpL, tpR);
            det.process(dcL.data(), dcR.data(), dcL.size(), tpL, tpR);
            QVERIFY(std::abs(tpL - 0.75) < 1e-12);
            QVERIFY(std::abs(tpR - 0.40) < 1e-12);
        }

        // Cross-check with external ffmpeg ebur128=peak=true
        QTemporaryDir tmpDir;
        QVERIFY(tmpDir.isValid());
        const QString wavPath = tmpDir.filePath(QStringLiteral("isp_verify.wav"));
        writeFloat32StereoWav(wavPath, sigL, sigR, sr);

        QProcess proc;
        proc.start(QStringLiteral("ffmpeg"),
                   {QStringLiteral("-hide_banner"), QStringLiteral("-nostats"),
                    QStringLiteral("-i"), wavPath,
                    QStringLiteral("-filter_complex"), QStringLiteral("ebur128=peak=true"),
                    QStringLiteral("-f"), QStringLiteral("null"), QStringLiteral("-")});
        if (proc.waitForStarted(3000) && proc.waitForFinished(10000) && proc.exitCode() == 0) {
            const QString stderrOut = QString::fromUtf8(proc.readAllStandardError());
            QRegularExpression re(QStringLiteral("True peak:\\s*\\n\\s*Peak:\\s*([+-]?[0-9]+\\.[0-9]+)\\s*dBFS"));
            const auto m = re.match(stderrOut);
            QVERIFY2(m.hasMatch(), qPrintable(stderrOut));
            const double ffmpegTpDb = m.captured(1).toDouble();
            std::fprintf(stderr,
                         "[TruePeakAccuracy] External ffmpeg ebur128 True Peak: %.1f dBTP vs Desk32: %.4f dBTP (diff=%+.4f dB)\n",
                         ffmpegTpDb, tpLDb, tpLDb - ffmpegTpDb);
            QVERIFY(std::abs(tpLDb - ffmpegTpDb) < 0.15);
        } else {
            QWARN("ffmpeg not available for external cross-check");
        }
    }

    void testPipelineIntegrationAndBitPerfectInvariant() {
        AudioPipeline pipeline(48000.0, 256);
        constexpr size_t frames = 256;
        std::vector<double> bufL(frames), bufR(frames);
        std::vector<float> pcmOut(frames * 2, 0.0f);

        // Generate 4 blocks of smooth fs/4 inter-sample peak sine on L and 997 Hz on R
        const double ampL = 0.80 * std::sqrt(2.0); // SP = 0.80, TP = 1.1314
        for (int blk = 0; blk < 4; ++blk) {
            for (size_t i = 0; i < frames; ++i) {
                const size_t n = static_cast<size_t>(blk) * frames + i;
                const double env = std::min(1.0, static_cast<double>(n) / 256.0);
                bufL[i] = env * ampL * std::sin(2.0 * std::numbers::pi * 0.25 * static_cast<double>(n) + (std::numbers::pi / 4.0));
                bufR[i] = env * 0.50 * std::sin(2.0 * std::numbers::pi * 997.0 * static_cast<double>(n) / 48000.0);
            }
            pipeline.process(bufL.data(), bufR.data(), frames, pcmOut.data(),
                             SampleFormat::Float32, false, nullptr, nullptr, 1.0, true);
        }

        const auto tel = pipeline.currentTelemetry();
        QVERIFY(std::abs(tel.masterPeakL - 0.80) < 0.01);
        QVERIFY(tel.masterTruePeakL > tel.masterPeakL + 0.25);
        QVERIFY(std::abs(tel.masterTruePeakL - ampL) < 0.02);
        QVERIFY(tel.masterTruePeakHoldL >= tel.masterTruePeakL);
        QVERIFY(std::abs(tel.masterTruePeakR - 0.50) < 0.01);

        // Bit-Perfect L1 telemetry must remain strictly unaffected!
        QVERIFY(tel.level1SamplesIdentical);
        QCOMPARE(tel.level1MaxAbsDiff, 0.0);
        QVERIFY(tel.level1OutputPcmLossless);

        // Reset True Peak hold lock-free and verify immediate clear
        pipeline.resetTruePeakHold();
        const auto telReset = pipeline.currentTelemetry();
        QCOMPARE(telReset.masterTruePeakHoldL, 0.0);
        QCOMPARE(telReset.masterTruePeakHoldR, 0.0);

        // Sample rate change + prepared instance swap + reclamation
        pipeline.setGraphSampleRate(192000.0);
        pipeline.prepareTruePeakDetector(192000.0, 128);
        std::fill(bufL.begin(), bufL.end(), 0.25);
        std::fill(bufR.begin(), bufR.end(), 0.25);
        pipeline.process(bufL.data(), bufR.data(), 128, pcmOut.data(),
                         SampleFormat::Float32, false, nullptr, nullptr, 1.0, false);
        pipeline.reclaimRetiredMemory();
        const auto telAfterRate = pipeline.currentTelemetry();
        QVERIFY(telAfterRate.masterTruePeakHoldL >= 0.249);
    }

    void testResetLifecycleStopPauseAndNaturalEof() {
        QTemporaryDir tmpDir;
        QVERIFY(tmpDir.isValid());

        // Create a 0.35s stereo WAV with clear inter-sample peak on L and 997Hz sine on R
        constexpr uint32_t sr = 48000;
        constexpr size_t totalFrames = 16800; // 0.35 s
        constexpr size_t fade = 512;
        std::vector<double> sigL(totalFrames), sigR(totalFrames);
        const double ampL = 0.70 * std::sqrt(2.0); // SP=0.70, TP≈0.9899
        for (size_t i = 0; i < totalFrames; ++i) {
            double env = 1.0;
            if (i < fade) {
                env = 0.5 * (1.0 - std::cos(std::numbers::pi * static_cast<double>(i) / static_cast<double>(fade)));
            } else if (i >= totalFrames - fade) {
                env = 0.5 * (1.0 - std::cos(std::numbers::pi * static_cast<double>(totalFrames - 1 - i) / static_cast<double>(fade)));
            }
            sigL[i] = env * ampL * std::sin(2.0 * std::numbers::pi * 0.25 * static_cast<double>(i) + (std::numbers::pi / 4.0));
            sigR[i] = env * 0.50 * std::sin(2.0 * std::numbers::pi * 997.0 * static_cast<double>(i) / static_cast<double>(sr));
        }
        const QString wavPath = tmpDir.filePath(QStringLiteral("short_isp.wav"));
        writeFloat32StereoWav(wavPath, sigL, sigR, sr);

        EngineController ctrl;
        QVERIFY(ctrl.initialize(true)); // offline simulation backend drives real audio callbacks
        ctrl.setMasterGain(1.0);
        ctrl.setListeningVolume(1.0);
        ctrl.setMasterMute(false);
        ctrl.setDirectModeEnabled(true); // unity bypass so signal reaches master output cleanly

        QVERIFY(ctrl.loadTrack(QStringLiteral("A"), wavPath));
        QCOMPARE(ctrl.masterTruePeakHoldL(), 0.0);
        QCOMPARE(ctrl.masterTruePeakHoldR(), 0.0);

        auto* deckA = ctrl.deckManager()->deck('A');
        QVERIFY(deckA != nullptr);
        std::vector<float> outBuf(512 * 2, 0.0f);

        // 1. Play and drive deterministic offline audio callbacks -> verify True Peak Hold accumulates (> sample peak 0.70 on L)
        ctrl.play(QStringLiteral("A"));
        QTRY_VERIFY_WITH_TIMEOUT(deckA->worker().ringBuffer().availableRead() >= 2048, 3000);
        for (int blk = 0; blk < 6; ++blk) {
            ctrl.renderOfflineBlock(outBuf.data(), 512);
        }
        QVERIFY2(ctrl.masterTruePeakHoldL() > 0.90 && ctrl.masterTruePeakHoldR() > 0.45,
                 qPrintable(QString("holdL=%1 holdR=%2").arg(ctrl.masterTruePeakHoldL()).arg(ctrl.masterTruePeakHoldR())));
        const double heldL = ctrl.masterTruePeakHoldL();
        const double heldR = ctrl.masterTruePeakHoldR();

        // 2. Pause -> instantaneous TP drops to 0, but True Peak Hold MUST be preserved!
        ctrl.pause(QStringLiteral("A"));
        for (int blk = 0; blk < 4; ++blk) {
            ctrl.renderOfflineBlock(outBuf.data(), 512);
        }
        QVERIFY(ctrl.masterTruePeakL() < 0.01);
        QVERIFY(std::abs(ctrl.masterTruePeakHoldL() - heldL) < 1e-6);
        QVERIFY(std::abs(ctrl.masterTruePeakHoldR() - heldR) < 1e-6);

        // 3. Stopping an INACTIVE deck (Deck B) must NOT reset Deck A's held True Peak
        ctrl.stop(QStringLiteral("B"));
        ctrl.renderOfflineBlock(outBuf.data(), 512);
        QVERIFY(std::abs(ctrl.masterTruePeakHoldL() - heldL) < 1e-6);

        // 4. Stop switch on active deck -> MUST reset True Peak Hold to 0.0
        ctrl.stop(QStringLiteral("A"));
        QCOMPARE(ctrl.masterTruePeakHoldL(), 0.0);
        QCOMPARE(ctrl.masterTruePeakHoldR(), 0.0);

        // 5. Natural EOF (standalone track end) -> MUST reset True Peak Hold to 0.0
        ctrl.play(QStringLiteral("A"));
        QTRY_VERIFY_WITH_TIMEOUT(deckA->worker().ringBuffer().availableRead() >= 2048, 3000);
        for (int blk = 0; blk < 6; ++blk) {
            ctrl.renderOfflineBlock(outBuf.data(), 512);
        }
        QVERIFY(ctrl.masterTruePeakHoldL() > 0.90);
        // Pump blocks until the 0.35s track reaches natural EOF and transitions to Stopped
        for (int blk = 0; blk < 100 && deckA->state() != desk32::engine::deck::TransportState::Stopped; ++blk) {
            ctrl.renderOfflineBlock(outBuf.data(), 512);
            QCoreApplication::processEvents();
        }
        QCOMPARE(deckA->state(), desk32::engine::deck::TransportState::Stopped);
        ctrl.renderOfflineBlock(outBuf.data(), 512);
        QCOMPARE(ctrl.masterTruePeakHoldL(), 0.0);
        QCOMPARE(ctrl.masterTruePeakHoldR(), 0.0);

        // 6. Folder session natural EOF (EndOfFolder) -> MUST reset True Peak Hold to 0.0
        QVERIFY(ctrl.startFolderSession(QStringLiteral("A"), tmpDir.path(), {QStringLiteral("short_isp.wav")}));
        ctrl.play(QStringLiteral("A"));
        QTRY_VERIFY_WITH_TIMEOUT(deckA->worker().ringBuffer().availableRead() >= 2048, 3000);
        for (int blk = 0; blk < 6; ++blk) {
            ctrl.renderOfflineBlock(outBuf.data(), 512);
        }
        QVERIFY(ctrl.masterTruePeakHoldL() > 0.90);
        for (int blk = 0; blk < 100 && deckA->state() != desk32::engine::deck::TransportState::Stopped; ++blk) {
            ctrl.renderOfflineBlock(outBuf.data(), 512);
            QCoreApplication::processEvents();
            QTest::qWait(5);
        }
        QTRY_VERIFY_WITH_TIMEOUT(deckA->state() == desk32::engine::deck::TransportState::Stopped, 3000);
        ctrl.renderOfflineBlock(outBuf.data(), 512);
        QCOMPARE(ctrl.masterTruePeakHoldL(), 0.0);
        QCOMPARE(ctrl.masterTruePeakHoldR(), 0.0);
    }

    void cleanupTestCase() {
        desk32::engine::render::RenderEngine::instance().stop();
        desk32::engine::render::RenderSequenceManager::instance().close();
        desk32::core::log::LogService::instance().stop();
    }

    void testZeroHeapAllocationInProcess() {
        TruePeakDetector det;
        det.prepare(192000.0, 128);

        AudioPipeline pipeline(192000.0, 128);
        constexpr size_t frames = 128;
        std::array<double, frames> inL{}, inR{};
        std::array<float, frames * 2> pcmOut{};
        for (size_t i = 0; i < frames; ++i) {
            inL[i] = 0.7 * std::sin(2.0 * std::numbers::pi * 0.25 * static_cast<double>(i) + 0.785);
            inR[i] = 0.5 * std::cos(2.0 * std::numbers::pi * 0.1 * static_cast<double>(i));
        }

        // Warm up 1 block before enabling allocation guard
        double tpL = 0.0, tpR = 0.0;
        det.process(inL.data(), inR.data(), frames, tpL, tpR);
        pipeline.process(inL.data(), inR.data(), frames, pcmOut.data(), SampleFormat::Float32, false);

        {
            ScopedAllocGuard guard;
            for (int iter = 0; iter < 200; ++iter) {
                det.process(inL.data(), inR.data(), frames, tpL, tpR);
            }
            QCOMPARE(guard.count(), uint64_t(0));
        }
        {
            ScopedAllocGuard guard;
            for (int iter = 0; iter < 200; ++iter) {
                pipeline.process(inL.data(), inR.data(), frames, pcmOut.data(), SampleFormat::Float32, false);
            }
            QCOMPARE(guard.count(), uint64_t(0));
        }
    }

    void testPerformance192kHz128Frames() {
        constexpr double sr = 192000.0;
        constexpr size_t frames = 128;
        constexpr double quantumUs = (static_cast<double>(frames) / sr) * 1e6; // 666.67 us

        TruePeakDetector det;
        det.prepare(sr, frames);

        std::array<double, frames> inL{}, inR{};
        for (size_t i = 0; i < frames; ++i) {
            inL[i] = 0.9 * std::sin(2.0 * std::numbers::pi * 0.25 * static_cast<double>(i) + 0.78539816339);
            inR[i] = 0.8 * std::cos(2.0 * std::numbers::pi * 0.17 * static_cast<double>(i));
        }

        double sinkL = 0.0, sinkR = 0.0;
        // Warmup
        for (int i = 0; i < 500; ++i) {
            det.process(inL.data(), inR.data(), frames, sinkL, sinkR);
        }

        constexpr int iters = 10000;
        std::vector<double> timesUs(iters);
        for (int i = 0; i < iters; ++i) {
            const auto t0 = std::chrono::steady_clock::now();
            det.process(inL.data(), inR.data(), frames, sinkL, sinkR);
            const auto t1 = std::chrono::steady_clock::now();
            timesUs[static_cast<size_t>(i)] =
                std::chrono::duration<double, std::micro>(t1 - t0).count();
        }
        std::sort(timesUs.begin(), timesUs.end());
        double sumUs = 0.0;
        for (double v : timesUs) sumUs += v;
        const double meanUs = sumUs / static_cast<double>(iters);
        const double p99Us = timesUs[static_cast<size_t>(iters * 99 / 100)];
        const double maxUs = timesUs.back();

        // Also benchmark full AudioPipeline::process() at 192kHz / 128f
        AudioPipeline pipeline(sr, frames);
        std::array<float, frames * 2> pcmOut{};
        for (int i = 0; i < 200; ++i) {
            auto blkL = inL;
            auto blkR = inR;
            pipeline.process(blkL.data(), blkR.data(), frames, pcmOut.data(), SampleFormat::Float32, false);
        }
        constexpr int pipeIters = 2000;
        std::vector<double> pipeTimesUs(pipeIters);
        for (int i = 0; i < pipeIters; ++i) {
            auto blkL = inL;
            auto blkR = inR;
            const auto t0 = std::chrono::steady_clock::now();
            pipeline.process(blkL.data(), blkR.data(), frames, pcmOut.data(), SampleFormat::Float32, false);
            const auto t1 = std::chrono::steady_clock::now();
            pipeTimesUs[static_cast<size_t>(i)] =
                std::chrono::duration<double, std::micro>(t1 - t0).count();
        }
        std::sort(pipeTimesUs.begin(), pipeTimesUs.end());
        double pipeSumUs = 0.0;
        for (double v : pipeTimesUs) pipeSumUs += v;
        const double pipeMeanUs = pipeSumUs / static_cast<double>(pipeIters);
        const double pipeP99Us = pipeTimesUs[static_cast<size_t>(pipeIters * 99 / 100)];

        std::fprintf(stderr,
                     "[TruePeakPerf 192kHz/128f | quantum=%.2f us] Detector: mean=%.2f us (%.2f%%), p99=%.2f us, max=%.2f us | FullPipeline: mean=%.2f us (%.2f%%), p99=%.2f us (sink=%.3f/%.3f)\n",
                     quantumUs, meanUs, (meanUs / quantumUs) * 100.0, p99Us, maxUs,
                     pipeMeanUs, (pipeMeanUs / quantumUs) * 100.0, pipeP99Us, sinkL, sinkR);

        QVERIFY(sinkL > 0.0 && sinkR > 0.0);
        QVERIFY(meanUs < quantumUs * 0.25);
        QVERIFY(pipeMeanUs < quantumUs * 0.50);
    }
};

QTEST_MAIN(TestTruePeak)
#include "test_true_peak.moc"

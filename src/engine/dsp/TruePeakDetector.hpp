#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <numbers>

namespace desk32::engine::dsp {

/// 4x Oversampling Polyphase Linear-Phase FIR True Peak Detector (D-P2-4).
///
/// Filter specification:
/// - Oversampling factor: 4x
/// - Architecture: Type I linear-phase symmetric FIR, 4-branch polyphase decomposition
/// - Total taps: 65 (center tap at index 32, an exact multiple of 4)
/// - Taps per polyphase branch: 16 (SIMD-friendly power of 2)
/// - Phase 0 is an exact Kronecker delta at delay 8 samples (0 MACs), preserving
///   original input samples identically and guaranteeing TruePeak >= SamplePeak.
/// - Active MAC work: 3 polyphase branches x 16 taps = 48 MACs/sample/channel.
/// - Window: Kaiser window (beta = 7.5), cutoff at Nyquist (0.5 * fs = 0.125 * 4fs).
/// - Stopband attenuation: ~75.8 dB; passband droop at 48 kHz: 0.000 dB @ 15 kHz,
///   -0.046 dB @ 18 kHz, -0.521 dB @ 20 kHz.
///
/// Real-time safety contract:
/// - All coefficients and stereo delay lines are pre-allocated and initialized in
///   prepare(sampleRate, maxBlockSize) on the Control Thread.
/// - process() and processSample() perform strictly zero heap allocations, zero locks,
///   zero branches in the FIR inner loop, and zero extra block copies.
class TruePeakDetector {
public:
    static constexpr size_t OVERSAMPLE_FACTOR = 4;
    static constexpr size_t TAPS_PER_PHASE = 16;
    static constexpr size_t TOTAL_TAPS = OVERSAMPLE_FACTOR * TAPS_PER_PHASE + 1; // 65
    static constexpr size_t CENTER_TAP = TOTAL_TAPS / 2;                         // 32
    static constexpr size_t GROUP_DELAY_SAMPLES = CENTER_TAP / OVERSAMPLE_FACTOR; // 8
    static constexpr size_t PHASE0_DELAY_INDEX = TAPS_PER_PHASE - 1 - GROUP_DELAY_SAMPLES; // 7
    static constexpr size_t DELAY_BUFFER_SIZE = 2 * TAPS_PER_PHASE;              // 32 (double-mirrored)
    static constexpr double KAISER_BETA = 7.5;

    static_assert((TAPS_PER_PHASE & (TAPS_PER_PHASE - 1)) == 0,
                  "TAPS_PER_PHASE must be a power of two for branchless ring masking");
    static_assert(CENTER_TAP % OVERSAMPLE_FACTOR == 0,
                  "CENTER_TAP must be divisible by OVERSAMPLE_FACTOR so Phase 0 is an exact delta");

    /// Intrusive lock-free retirement pointer (matches Compressor / PeakLimiter prepareInstance pattern)
    TruePeakDetector* nextRetired{nullptr};

    TruePeakDetector() noexcept {
        prepare(48000.0, 4096);
    }

    /// Control Thread preparation: generates symmetric Kaiser-windowed sinc prototype,
    /// builds unity-DC-gain polyphase coefficient tables, and initializes stereo delay lines.
    void prepare(double sampleRate, size_t maxBlockSize) noexcept {
        m_sampleRate = (sampleRate > 0.0) ? sampleRate : 48000.0;
        m_maxBlockSize = std::max<size_t>(1, maxBlockSize);

        const double invI0Beta = 1.0 / besselI0(KAISER_BETA);
        const double halfLen = static_cast<double>(CENTER_TAP);

        // 1. Build 65-tap Type I linear-phase symmetric prototype h[n] = sinc((n - 32) / 4) * w_Kaiser(n)
        for (size_t n = 0; n < TOTAL_TAPS; ++n) {
            const double x = static_cast<double>(n) - halfLen;
            const double sincVal = (n == CENTER_TAP)
                ? 1.0
                : (std::sin(std::numbers::pi * x / static_cast<double>(OVERSAMPLE_FACTOR)) /
                   (std::numbers::pi * x / static_cast<double>(OVERSAMPLE_FACTOR)));
            const double u = x / halfLen;
            const double rad = std::max(0.0, 1.0 - (u * u));
            const double win = besselI0(KAISER_BETA * std::sqrt(rad)) * invI0Beta;
            m_prototype[n] = sincVal * win;
        }
        // Enforce exact bitwise symmetry h[n] == h[N - 1 - n]
        for (size_t n = 0; n < CENTER_TAP; ++n) {
            const double sym = 0.5 * (m_prototype[n] + m_prototype[TOTAL_TAPS - 1 - n]);
            m_prototype[n] = sym;
            m_prototype[TOTAL_TAPS - 1 - n] = sym;
        }

        // 2. Decompose into 4 polyphase branches stored in chronological dot-product order
        //    d[0] = x[m - 15], ..., d[7] = x[m - 8], ..., d[15] = x[m]
        //    Phase 0 is an exact impulse at d[7] (x[m - 8]).
        m_phaseCoeffs[0].fill(0.0);
        m_phaseCoeffs[0][PHASE0_DELAY_INDEX] = 1.0;

        for (size_t phase = 1; phase < OVERSAMPLE_FACTOR; ++phase) {
            double dcSum = 0.0;
            for (size_t i = 0; i < TAPS_PER_PHASE; ++i) {
                const size_t k = (TAPS_PER_PHASE - 1) - i;
                const double c = m_prototype[OVERSAMPLE_FACTOR * k + phase];
                m_phaseCoeffs[phase][i] = c;
                dcSum += c;
            }
            if (std::abs(dcSum) > 1e-12) {
                const double invGain = 1.0 / dcSum;
                for (size_t i = 0; i < TAPS_PER_PHASE; ++i) {
                    m_phaseCoeffs[phase][i] *= invGain;
                }
            }
        }

        // Enforce exact mirror symmetry between Phase 1 and Phase 3, and self-symmetry of Phase 2
        for (size_t i = 0; i < TAPS_PER_PHASE; ++i) {
            const size_t rev = (TAPS_PER_PHASE - 1) - i;
            const double p13 = 0.5 * (m_phaseCoeffs[1][i] + m_phaseCoeffs[3][rev]);
            m_phaseCoeffs[1][i] = p13;
            m_phaseCoeffs[3][rev] = p13;
            if (i < rev) {
                const double p2 = 0.5 * (m_phaseCoeffs[2][i] + m_phaseCoeffs[2][rev]);
                m_phaseCoeffs[2][i] = p2;
                m_phaseCoeffs[2][rev] = p2;
            }
        }

        reset();
        m_prepared = true;
    }

    /// Audio Thread safe reset (zero allocation): clears stereo FIR delay lines.
    void reset() noexcept {
        m_delayL.fill(0.0);
        m_delayR.fill(0.0);
        m_writeIdx = 0;
    }

    /// Preserve FIR delay state across prepared-instance swaps when sample rate is unchanged.
    void inheritStateFrom(const TruePeakDetector& prev) noexcept {
        if (std::abs(m_sampleRate - prev.m_sampleRate) <= 0.5) {
            m_delayL = prev.m_delayL;
            m_delayR = prev.m_delayR;
            m_writeIdx = prev.m_writeIdx;
        } else {
            reset();
        }
    }

    /// Process a single stereo sample pair and update running block True Peak maxima (linear).
    /// Strictly zero allocation, zero locks, branchless double-mirrored delay line.
    inline void processSample(double inL, double inR, double& peakL, double& peakR) noexcept {
        const size_t w = m_writeIdx;
        m_delayL[w] = inL;
        m_delayL[w + TAPS_PER_PHASE] = inL;
        m_delayR[w] = inR;
        m_delayR[w + TAPS_PER_PHASE] = inR;

        const double* dL = &m_delayL[w + 1];
        const double* dR = &m_delayR[w + 1];

        // Phase 0: exact delayed original sample x[m - 8] (0 MACs)
        double maxL = std::abs(dL[PHASE0_DELAY_INDEX]);
        double maxR = std::abs(dR[PHASE0_DELAY_INDEX]);

        // Phases 1, 2, 3: 16-tap polyphase FIR interpolation
        const double* c1 = m_phaseCoeffs[1].data();
        const double* c2 = m_phaseCoeffs[2].data();
        const double* c3 = m_phaseCoeffs[3].data();

        double y1L = 0.0, y2L = 0.0, y3L = 0.0;
        double y1R = 0.0, y2R = 0.0, y3R = 0.0;
        for (size_t k = 0; k < TAPS_PER_PHASE; ++k) {
            const double sL = dL[k];
            const double sR = dR[k];
            const double k1 = c1[k];
            const double k2 = c2[k];
            const double k3 = c3[k];
            y1L += sL * k1;
            y2L += sL * k2;
            y3L += sL * k3;
            y1R += sR * k1;
            y2R += sR * k2;
            y3R += sR * k3;
        }

        const double a1L = std::abs(y1L);
        const double a2L = std::abs(y2L);
        const double a3L = std::abs(y3L);
        const double a1R = std::abs(y1R);
        const double a2R = std::abs(y2R);
        const double a3R = std::abs(y3R);

        if (a1L > maxL) maxL = a1L;
        if (a2L > maxL) maxL = a2L;
        if (a3L > maxL) maxL = a3L;
        if (maxL > peakL) peakL = maxL;

        if (a1R > maxR) maxR = a1R;
        if (a2R > maxR) maxR = a2R;
        if (a3R > maxR) maxR = a3R;
        if (maxR > peakR) peakR = maxR;

        m_writeIdx = (w + 1) & (TAPS_PER_PHASE - 1);
    }

    /// Process a stereo float64 block and output block True Peak (L/R, linear).
    /// Strictly zero allocation, zero locks.
    void process(const double* left, const double* right, size_t frameCount,
                 double& outTruePeakL, double& outTruePeakR) noexcept {
        outTruePeakL = 0.0;
        outTruePeakR = 0.0;
        if (!left || !right || frameCount == 0) {
            return;
        }
        double peakL = 0.0;
        double peakR = 0.0;
        double samplePeakL = 0.0;
        double samplePeakR = 0.0;
        for (size_t i = 0; i < frameCount; ++i) {
            const double lVal = left[i];
            const double rVal = right[i];
            const double al = std::abs(lVal);
            const double ar = std::abs(rVal);
            if (al > samplePeakL) samplePeakL = al;
            if (ar > samplePeakR) samplePeakR = ar;
            processSample(lVal, rVal, peakL, peakR);
        }
        outTruePeakL = std::max(peakL, samplePeakL);
        outTruePeakR = std::max(peakR, samplePeakR);
    }

    [[nodiscard]] bool isPrepared() const noexcept { return m_prepared; }
    [[nodiscard]] double sampleRate() const noexcept { return m_sampleRate; }
    [[nodiscard]] size_t maxBlockSize() const noexcept { return m_maxBlockSize; }
    [[nodiscard]] const std::array<double, TOTAL_TAPS>& prototypeCoefficients() const noexcept {
        return m_prototype;
    }
    [[nodiscard]] const std::array<double, TAPS_PER_PHASE>& phaseCoefficients(size_t phase) const noexcept {
        return m_phaseCoeffs[phase < OVERSAMPLE_FACTOR ? phase : 0];
    }

private:
    /// Modified Bessel function of the first kind, order 0: I_0(x)
    static double besselI0(double x) noexcept {
        double sum = 1.0;
        double term = 1.0;
        const double halfX = 0.5 * x;
        for (int k = 1; k <= 32; ++k) {
            const double ratio = halfX / static_cast<double>(k);
            term *= ratio * ratio;
            sum += term;
            if (term < 1e-16 * sum) {
                break;
            }
        }
        return sum;
    }

    double m_sampleRate{48000.0};
    size_t m_maxBlockSize{4096};
    bool m_prepared{false};

    alignas(64) std::array<double, TOTAL_TAPS> m_prototype{};
    alignas(64) std::array<std::array<double, TAPS_PER_PHASE>, OVERSAMPLE_FACTOR> m_phaseCoeffs{};
    alignas(64) std::array<double, DELAY_BUFFER_SIZE> m_delayL{};
    alignas(64) std::array<double, DELAY_BUFFER_SIZE> m_delayR{};
    size_t m_writeIdx{0};
};

} // namespace desk32::engine::dsp

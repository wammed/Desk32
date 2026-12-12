#pragma once

#include "ReferenceDeck.hpp"
#include <array>
#include <chrono>
#include <memory>
#include <thread>
#include <atomic>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <mutex>

namespace desk32::engine::deck {

/// Section 2.3 Deck Switching 2-Mode System
enum class SwitchingMode {
    Normal,       ///< Section 2.3 Mode 1: Maintains each deck's transport state and position independently.
    Comparative,  ///< Section 2.3 Mode 2: Aligns target playhead to source playhead (+ offset), plays target, pauses source.

    // Semantic aliases:
    ParallelSolo = Normal,
    Exclusive = Comparative
};

struct TransitionMetrics {
    uint16_t seq = 0;
    size_t fadeOutFrames = 0;
    size_t zeroFrames = 0;
    size_t fadeInFrames = 0;
    double graphRateHz = 48000.0;
    double totalMs = 0.0;
};

struct SwitchResult {
    char sourceDeck;
    char targetDeck;
    SwitchingMode mode;
    double muteTimeMs;
    bool success;
    bool hadSeek = false;
    int64_t seekBeforeFrame = 0;
    double seekDurationMs = 0.0;
    decoder::SeekResult seekResult{};
    double callDurationMs = 0.0;
    size_t rampFrames = 0;
    size_t plannedFadeOutFrames = 0;
    size_t plannedZeroFrames = 0;
    size_t plannedFadeInFrames = 0;
    bool hasLastMeasuredTransition = false;
    size_t lastMeasuredFadeOutFrames = 0;
    size_t lastMeasuredZeroFrames = 0;
    size_t lastMeasuredFadeInFrames = 0;
    double lastMeasuredTransitionMs = 0.0;
    uint32_t holdSeq = 0;
};

/// 4-Deck Reference System Manager (Decks A, B, C, D)
/// Implements Section 2.1 - 2.3 & Exit Criteria.
class DeckManager {
public:
    enum class TransitionPhase : uint8_t {
        Idle = 0,
        FadeOut = 1,
        FadeIn = 2,
        Crossfade = 3
    };

    explicit DeckManager(double graphRate = 48000.0);
    ~DeckManager();

    [[nodiscard]] double graphRate() const noexcept { return m_graphRate.load(std::memory_order_relaxed); }
    void setGraphRate(double rate) {
        m_graphRate.store(rate, std::memory_order_relaxed);
        for (auto& d : m_decks) {
            if (d) {
                d->configureGraphRate(rate);
            }
        }
    }

    [[nodiscard]] char activeDeckId() const noexcept { return m_activeDeckId.load(std::memory_order_relaxed); }
    [[nodiscard]] char previousDeckId() const noexcept { return m_previousDeckId.load(std::memory_order_relaxed); }
    [[nodiscard]] char audibleDeckId() const noexcept { return m_audibleDeckId.load(std::memory_order_acquire); }
    [[nodiscard]] TransitionPhase transitionPhase() const noexcept {
        return static_cast<TransitionPhase>(m_rtPhaseMirror.load(std::memory_order_acquire));
    }
    [[nodiscard]] double currentTransitionGain() const noexcept {
        return m_rtGainMirror.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool isHoldingAtZero() const noexcept {
        return m_rtHoldingMirror.load(std::memory_order_acquire);
    }
    [[nodiscard]] uint32_t activeHoldSeq() const noexcept {
        return m_activeHoldSeq.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool isHoldReady(uint32_t holdSeq) const noexcept {
        return holdSeq != 0 && m_rtHoldReadySeq.load(std::memory_order_acquire) == holdSeq;
    }
    [[nodiscard]] bool hasPendingSwitch() const noexcept {
        const uint64_t req = m_switchRequest.load(std::memory_order_acquire);
        return unpackSeq(req) != m_rtAckedSeq.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool needsFadeOutOrWaitBeforeRateChange() const noexcept {
        if (hasPendingSwitch() || isHoldingAtZero()) {
            return true;
        }
        const auto phase = transitionPhase();
        if (phase == TransitionPhase::FadeOut) {
            return true;
        }
        if (phase == TransitionPhase::FadeIn) {
            return currentTransitionGain() > 1e-9;
        }
        const ReferenceDeck* active = activeDeck();
        return active && active->isPlaying();
    }

    [[nodiscard]] TransitionMetrics lastTransitionMetrics() const noexcept {
        TransitionMetrics out{};
        const uint64_t packed = m_lastCompletedTransitionPacked.load(std::memory_order_acquire);
        const uint16_t seq = static_cast<uint16_t>(packed & 0xFFFFULL);
        if (seq == 0) {
            return out;
        }
        out.seq = seq;
        out.fadeOutFrames = static_cast<size_t>((packed >> 16) & 0xFFFFULL);
        out.zeroFrames = static_cast<size_t>((packed >> 32) & 0xFFFFULL);
        out.fadeInFrames = static_cast<size_t>((packed >> 48) & 0xFFFFULL);
        const double rate = m_lastMeasuredGraphRate.load(std::memory_order_relaxed);
        out.graphRateHz = (rate > 0.0) ? rate : 48000.0;
        out.totalMs = static_cast<double>(out.fadeOutFrames + out.zeroFrames + out.fadeInFrames) *
                      1000.0 / out.graphRateHz;
        return out;
    }

    ReferenceDeck* deck(char id) {
        size_t idx = static_cast<size_t>(id - 'A');
        return (idx < 4) ? m_decks[idx].get() : nullptr;
    }

    const ReferenceDeck* deck(char id) const {
        size_t idx = static_cast<size_t>(id - 'A');
        return (idx < 4) ? m_decks[idx].get() : nullptr;
    }

    ReferenceDeck* activeDeck() {
        return deck(m_activeDeckId.load(std::memory_order_relaxed));
    }

    const ReferenceDeck* activeDeck() const {
        return deck(m_activeDeckId.load(std::memory_order_relaxed));
    }

    /// Perform deck switching with mode selection (Section 2.3).
    /// When holdAtFlip is true (Direct Mode sample-rate change), the Audio Thread holds
    /// at gain 0.0 after flipping to target until releaseRateChangeHold() is called
    /// (with auto-release on 500 ms timeout or a subsequent switch request).
    SwitchResult switchDeck(char targetId, SwitchingMode mode, bool holdAtFlip = false) {
        char sourceId = m_activeDeckId.load(std::memory_order_relaxed);
        if (sourceId == targetId) {
            return {sourceId, targetId, mode, 0.0, true};
        }

        auto start = std::chrono::steady_clock::now();

        ReferenceDeck* src = deck(sourceId);
        ReferenceDeck* tgt = deck(targetId);

        if (!src || !tgt) {
            return {sourceId, targetId, mode, 0.0, false};
        }

        const bool srcWasPlaying = src->isPlaying();
        bool hadSeek = false;
        int64_t seekBeforeFrame = 0;
        double seekDurationMs = 0.0;
        decoder::SeekResult seekResult{};

        if (mode == SwitchingMode::Comparative) {
            // Comparative mode (Section 2.3 & 2.7.5):
            // Terminate any active Folder Session on comparative-switched decks while keeping loaded track context
            src->terminateFolderSession("comparative_switch");
            tgt->terminateFolderSession("comparative_switch");

            // Prepare target position and playback BEFORE mutating/pausing source deck or arming transition
            // so audio callback never sees a paused source gap prior to crossfade/fade-out.
            double currentTimeSec = 0.0;
            if (src->trackInfo().sampleRate > 0) {
                currentTimeSec = static_cast<double>(src->playhead()) / src->trackInfo().sampleRate;
            }

            int64_t targetFrame = static_cast<int64_t>(currentTimeSec * tgt->trackInfo().sampleRate) + tgt->offsetFrames();
            if (targetFrame < 0) targetFrame = 0;
            seekBeforeFrame = tgt->playhead();
            const auto seekStart = std::chrono::steady_clock::now();
            seekResult = tgt->seekWithResult(targetFrame);
            seekDurationMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - seekStart).count();
            hadSeek = true;
            tgt->play();
        } else {
            // Normal mode (Section 2.3 & §2.7.5):
            // Only the active deck advances playback; any other playing deck pauses and preserves its position.
            // Folder Session decks additionally auto-resume when reselected (§2.7.5).
            if (tgt->folderSession().isActive() && tgt->wasPausedByNormalSwitch()) {
                tgt->setPausedByNormalSwitch(false);
                tgt->play();
            }
        }

        m_previousDeckId.store(sourceId, std::memory_order_relaxed);
        m_activeDeckId.store(targetId, std::memory_order_relaxed);

        // Arm 10 ms equal-power overlap crossfade for same-rate active switches,
        // or symmetric serial fade-out (-> hold at zero) -> fade-in for rate changes / paused targets.
        const bool useOverlapCrossfade = (!holdAtFlip && srcWasPlaying && tgt->isPlaying() && sourceId != targetId);
        const double rate = m_graphRate.load(std::memory_order_relaxed);
        size_t rampFrames = 0;
        size_t plannedFadeOut = 0;
        size_t plannedFadeIn = 0;
        double audioTransitionMs = 0.0;
        uint32_t holdSeq = 0;
        {
            std::lock_guard<std::mutex> lock(m_switchControlMutex);
            holdSeq = armSwitchTransitionLocked(targetId, rate, srcWasPlaying, holdAtFlip,
                                                useOverlapCrossfade, false,
                                                rampFrames, plannedFadeOut, plannedFadeIn, audioTransitionMs);
        }

        pauseOtherDecks(tgt, mode == SwitchingMode::Normal);

        const TransitionMetrics prevMetrics = lastTransitionMetrics();

        auto end = std::chrono::steady_clock::now();
        double elapsedMs = std::chrono::duration<double, std::milli>(end - start).count();

        SwitchResult res{sourceId, targetId, mode, audioTransitionMs, true,
                         hadSeek, seekBeforeFrame, seekDurationMs, seekResult};
        res.callDurationMs = elapsedMs;
        res.rampFrames = rampFrames;
        res.plannedFadeOutFrames = plannedFadeOut;
        res.plannedZeroFrames = 0;
        res.plannedFadeInFrames = plannedFadeIn;
        res.holdSeq = holdSeq;
        if (prevMetrics.seq > 0) {
            res.hasLastMeasuredTransition = true;
            res.lastMeasuredFadeOutFrames = prevMetrics.fadeOutFrames;
            res.lastMeasuredZeroFrames = prevMetrics.zeroFrames;
            res.lastMeasuredFadeInFrames = prevMetrics.fadeInFrames;
            res.lastMeasuredTransitionMs = prevMetrics.totalMs;
        }
        return res;
    }

    /// Direct Mode renegotiation: re-negotiates graph rate directly with backend (Section 2.6)
    SwitchResult directModeSwitch(char targetId) {
        char sourceId = m_activeDeckId.load(std::memory_order_relaxed);
        auto start = std::chrono::steady_clock::now();

        ReferenceDeck* src = deck(sourceId);
        ReferenceDeck* tgt = deck(targetId);
        if (!tgt) {
            return {sourceId, targetId, SwitchingMode::Normal, 0.0, false};
        }

        const bool srcWasPlaying = (src && src->isPlaying());

        // Backend sample rate reconfiguration & resampler bypass for Direct Mode (P0-09)
        const double targetRate = tgt->trackInfo().sampleRate;
        if (targetRate > 0.0) {
            setGraphRate(targetRate);
        }

        pauseOtherDecks(tgt, false);
        tgt->play();
        m_previousDeckId.store(sourceId, std::memory_order_relaxed);
        m_activeDeckId.store(targetId, std::memory_order_relaxed);

        const double rate = m_graphRate.load(std::memory_order_relaxed);
        size_t rampFrames = 0;
        size_t plannedFadeOut = 0;
        size_t plannedFadeIn = 0;
        double audioTransitionMs = 0.0;
        {
            std::lock_guard<std::mutex> lock(m_switchControlMutex);
            (void)armSwitchTransitionLocked(targetId, rate, srcWasPlaying, false,
                                            false, false,
                                            rampFrames, plannedFadeOut, plannedFadeIn, audioTransitionMs);
        }

        const TransitionMetrics prevMetrics = lastTransitionMetrics();

        auto finish = std::chrono::steady_clock::now();
        double elapsedMs = std::chrono::duration<double, std::milli>(finish - start).count();

        SwitchResult res{sourceId, targetId, SwitchingMode::Normal, audioTransitionMs, true};
        res.callDurationMs = elapsedMs;
        res.rampFrames = rampFrames;
        res.plannedFadeOutFrames = plannedFadeOut;
        res.plannedZeroFrames = 0;
        res.plannedFadeInFrames = plannedFadeIn;
        if (prevMetrics.seq > 0) {
            res.hasLastMeasuredTransition = true;
            res.lastMeasuredFadeOutFrames = prevMetrics.fadeOutFrames;
            res.lastMeasuredZeroFrames = prevMetrics.zeroFrames;
            res.lastMeasuredFadeInFrames = prevMetrics.fadeInFrames;
            res.lastMeasuredTransitionMs = prevMetrics.totalMs;
        }
        return res;
    }

    /// Arm a 5 ms fade-in ramp when idle (e.g. after Direct Mode sample-rate renegotiation without deck switch).
    void armDeclickFadeInIfIdle() {
        std::lock_guard<std::mutex> lock(m_switchControlMutex);
        const uint64_t prevReq = m_switchRequest.load(std::memory_order_relaxed);
        const uint32_t prevSeq = unpackSeq(prevReq);
        const uint32_t acked = m_rtAckedSeq.load(std::memory_order_acquire);
        if (prevSeq != acked ||
            m_rtPhaseMirror.load(std::memory_order_acquire) != static_cast<uint8_t>(TransitionPhase::Idle)) {
            return;
        }
        const char activeId = m_activeDeckId.load(std::memory_order_relaxed);
        const double rate = m_graphRate.load(std::memory_order_relaxed);
        size_t rampFrames = 0, plannedOut = 0, plannedIn = 0;
        double transitionMs = 0.0;
        (void)armSwitchTransitionLocked(activeId, rate, false, false, false, false,
                                        rampFrames, plannedOut, plannedIn, transitionMs);
    }

    /// Arm a 6 ms raised-cosine declick fade-in on the active deck (Phase B transport Play/Resume/Advance).
    void armTransportFadeIn() {
        std::lock_guard<std::mutex> lock(m_switchControlMutex);
        const uint32_t seq = m_activeHoldSeq.load(std::memory_order_relaxed);
        if (seq != 0) {
            m_holdReleaseSeq.store(seq, std::memory_order_release);
            m_activeHoldSeq.store(0, std::memory_order_release);
            return;
        }
        const char activeId = m_activeDeckId.load(std::memory_order_relaxed);
        const double rate = m_graphRate.load(std::memory_order_relaxed);
        size_t rampFrames = 0, plannedOut = 0, plannedIn = 0;
        double transitionMs = 0.0;
        (void)armSwitchTransitionLocked(activeId, rate, false, false, false, true,
                                        rampFrames, plannedOut, plannedIn, transitionMs);
    }

    /// Arm fade-out -> hold-at-zero on the currently active deck for non-switch rate changes
    /// (e.g. Direct Mode toggle or track load/advance while playing or mid-transition).
    uint32_t requestHoldAtZero() {
        std::lock_guard<std::mutex> lock(m_switchControlMutex);
        const uint32_t existingHold = m_activeHoldSeq.load(std::memory_order_relaxed);
        if (existingHold != 0 &&
            m_holdReleaseSeq.load(std::memory_order_acquire) != existingHold) {
            return existingHold;
        }
        const char activeId = m_activeDeckId.load(std::memory_order_relaxed);
        const double rate = m_graphRate.load(std::memory_order_relaxed);
        const auto* active = deck(activeId);
        const auto phase = transitionPhase();
        const bool srcActive = (active && active->isPlaying()) ||
                               (phase == TransitionPhase::FadeOut) ||
                               (phase == TransitionPhase::Crossfade) ||
                               (phase == TransitionPhase::FadeIn && currentTransitionGain() > 1e-9);
        size_t rampFrames = 0, plannedOut = 0, plannedIn = 0;
        double transitionMs = 0.0;
        return armSwitchTransitionLocked(activeId, rate, srcActive, true, false, false,
                                         rampFrames, plannedOut, plannedIn, transitionMs);
    }

    /// Arm 6 ms raised-cosine fade-out -> hold-at-zero on the active deck for Phase B transport actions
    /// (Pause, Stop, Seek, Track Load/Switch) without changing active deck ID.
    uint32_t requestTransportFadeOutHold() {
        std::lock_guard<std::mutex> lock(m_switchControlMutex);
        const uint32_t existingHold = m_activeHoldSeq.load(std::memory_order_relaxed);
        if (existingHold != 0 &&
            m_holdReleaseSeq.load(std::memory_order_acquire) != existingHold) {
            return existingHold;
        }
        const char activeId = m_activeDeckId.load(std::memory_order_relaxed);
        const double rate = m_graphRate.load(std::memory_order_relaxed);
        const auto* active = deck(activeId);
        const auto phase = transitionPhase();
        const bool srcActive = (active && active->isPlaying()) ||
                               (phase == TransitionPhase::FadeOut) ||
                               (phase == TransitionPhase::Crossfade) ||
                               (phase == TransitionPhase::FadeIn && currentTransitionGain() > 1e-9);
        size_t rampFrames = 0, plannedOut = 0, plannedIn = 0;
        double transitionMs = 0.0;
        return armSwitchTransitionLocked(activeId, rate, srcActive, true, false, true,
                                         rampFrames, plannedOut, plannedIn, transitionMs);
    }

    void releaseRateChangeHold(uint32_t holdSeq) {
        std::lock_guard<std::mutex> lock(m_switchControlMutex);
        if (holdSeq != 0) {
            m_holdReleaseSeq.store(holdSeq, std::memory_order_release);
            if (m_activeHoldSeq.load(std::memory_order_relaxed) == holdSeq) {
                m_activeHoldSeq.store(0, std::memory_order_release);
            }
        }
    }

    void releaseActiveHoldIfAny() {
        std::lock_guard<std::mutex> lock(m_switchControlMutex);
        const uint32_t seq = m_activeHoldSeq.load(std::memory_order_relaxed);
        if (seq != 0) {
            m_holdReleaseSeq.store(seq, std::memory_order_release);
            m_activeHoldSeq.store(0, std::memory_order_release);
        }
    }

    /// Quick toggle between Deck A and Deck B
    SwitchResult quickSwitchAB(SwitchingMode mode = SwitchingMode::Comparative, bool holdAtFlip = false) {
        char target = (m_activeDeckId.load(std::memory_order_relaxed) == 'A') ? 'B' : 'A';
        return switchDeck(target, mode, holdAtFlip);
    }

    /// Render planar audio block from the currently audible deck through the symmetric transition state machine.
    /// In Normal mode, active decks in background also advance frames to maintain synchronization.
    /// Uses pre-allocated member buffers to guarantee strictly ZERO dynamic memory allocation on the Audio Thread.
    size_t renderActiveBlock(double* outLeft, double* outRight, size_t frames) {
        if (frames == 0 || !outLeft || !outRight) {
            return 0;
        }

        // 1. Check for new switch request from Control Thread (lock-free, single acquire load)
        const uint64_t req = m_switchRequest.load(std::memory_order_acquire);
        const uint32_t reqSeq = unpackSeq(req);
        if (reqSeq != m_rtSeenSeq) {
            m_rtSeenSeq = reqSeq;
            m_rtAckedSeq.store(reqSeq, std::memory_order_release);

            const char newTarget = unpackTarget(req);
            const size_t rampFrames = std::max<size_t>(1, unpackRampFrames(req));
            const bool srcActive = unpackSourceActive(req);
            const bool holdAtZero = unpackHoldAtZero(req);
            const bool overlapCrossfade = unpackOverlapCrossfade(req);
            const bool raisedCosine = unpackRaisedCosine(req);
            m_rtRampTotalFrames = rampFrames;
            m_rtRampStep = 1.0 / static_cast<double>(m_rtRampTotalFrames);
            m_rtTargetDeckId = newTarget;
            m_rtUseRaisedCosine = raisedCosine;

            if (holdAtZero) {
                m_rtHoldArmed = true;
                m_rtHoldForSeq = reqSeq;
                m_rtHoldingAtZero = false;
                m_rtHoldStartNs = 0;
                m_rtHoldFrames = 0;
                const double gr = m_graphRate.load(std::memory_order_relaxed);
                m_rtHoldSampleRate = (gr > 0.0) ? gr : 48000.0;
            } else {
                // Next switch without hold automatically releases any prior hold
                m_rtHoldArmed = false;
                m_rtHoldingAtZero = false;
                m_rtHoldForSeq = 0;
                m_rtHoldStartNs = 0;
                m_rtHoldFrames = 0;
            }

            if (overlapCrossfade && !holdAtZero) {
                if (m_rtPhase == TransitionPhase::Idle) {
                    m_rtDeckGains.fill(0.0);
                    m_rtDeckGains[deckIndex(m_rtAudibleDeckId)] = m_rtGain;
                }
                const size_t newTgtIdx = deckIndex(newTarget);
                ReferenceDeck* tgtDeck = m_decks[newTgtIdx].get();
                const bool tgtAudibleAndSought =
                    (m_rtDeckGains[newTgtIdx] > 1e-6) && tgtDeck &&
                    m_rtDeckHasWorkerSeq[newTgtIdx] &&
                    (tgtDeck->worker().stateTransitionSeq() != m_rtDeckWorkerSeq[newTgtIdx]);
                if (tgtAudibleAndSought) {
                    // Target deck was sought while still audible (e.g., rapid Comparative A->B->A).
                    // Fade out all currently audible decks cleanly to 0.0 before fading in the sought target.
                    m_rtRampTotalFrames = std::max<size_t>(1, rampFrames / 2);
                    m_rtRampStep = 1.0 / static_cast<double>(m_rtRampTotalFrames);
                    m_rtRampStartGains = m_rtDeckGains;
                    const double peakGain = *std::max_element(m_rtDeckGains.begin(), m_rtDeckGains.end());
                    m_rtRampStartGain = peakGain;
                    m_rtRampDoneFrames = 0;
                    m_rtPhase = TransitionPhase::FadeOut;
                    beginRtMeasurement();
                } else {
                    m_rtRampStartGains = m_rtDeckGains;
                    m_rtRampDoneFrames = 0;
                    m_rtPhase = TransitionPhase::Crossfade;
                    beginRtMeasurement();
                }
            } else if (m_rtPhase == TransitionPhase::Idle) {
                m_rtDeckGains.fill(0.0);
                m_rtDeckGains[deckIndex(m_rtAudibleDeckId)] = m_rtGain;
                if (srcActive && m_rtGain > 1e-9) {
                    m_rtRampStartGains = m_rtDeckGains;
                    m_rtRampStartGain = m_rtGain;
                    m_rtRampDoneFrames = 0;
                    m_rtPhase = TransitionPhase::FadeOut;
                    beginRtMeasurement();
                } else {
                    m_rtAudibleDeckId = newTarget;
                    m_audibleDeckId.store(m_rtAudibleDeckId, std::memory_order_release);
                    m_rtGain = 0.0;
                    m_rtDeckGains.fill(0.0);
                    m_rtRampStartGain = 0.0;
                    m_rtRampDoneFrames = 0;
                    m_rtLastSampleL = 0.0;
                    m_rtLastSampleR = 0.0;
                    m_rtDeckLastL.fill(0.0);
                    m_rtDeckLastR.fill(0.0);
                    m_rtHasAudibleWorkerSeq = false;
                    m_rtDeckHasWorkerSeq[deckIndex(newTarget)] = false;
                    m_rtPhase = TransitionPhase::FadeIn;
                    beginRtMeasurement();
                }
            } else if (m_rtPhase == TransitionPhase::Crossfade) {
                m_rtRampStartGains = m_rtDeckGains;
                const double peakGain = *std::max_element(m_rtDeckGains.begin(), m_rtDeckGains.end());
                m_rtRampStartGain = peakGain;
                m_rtRampDoneFrames = 0;
                if (srcActive || peakGain > 1e-9) {
                    m_rtPhase = TransitionPhase::FadeOut;
                    beginRtMeasurement();
                } else {
                    m_rtAudibleDeckId = newTarget;
                    m_audibleDeckId.store(m_rtAudibleDeckId, std::memory_order_release);
                    m_rtGain = 0.0;
                    m_rtDeckGains.fill(0.0);
                    m_rtLastSampleL = 0.0;
                    m_rtLastSampleR = 0.0;
                    m_rtDeckLastL.fill(0.0);
                    m_rtDeckLastR.fill(0.0);
                    m_rtHasAudibleWorkerSeq = false;
                    m_rtDeckHasWorkerSeq[deckIndex(newTarget)] = false;
                    m_rtPhase = TransitionPhase::FadeIn;
                    beginRtMeasurement();
                }
            } else if (m_rtPhase == TransitionPhase::FadeOut) {
                // Continue fading out smoothly from current m_rtGain / per-deck gains toward 0.0, then flip to latest target.
                if (!m_rtMeasuringTransition) {
                    beginRtMeasurement();
                }
            } else { // TransitionPhase::FadeIn
                if (m_rtGain <= 1e-9) {
                    // Had not started ramping target yet (e.g. target stayed Paused/Stopped): flip immediately.
                    m_rtAudibleDeckId = newTarget;
                    m_audibleDeckId.store(m_rtAudibleDeckId, std::memory_order_release);
                    m_rtGain = 0.0;
                    m_rtDeckGains.fill(0.0);
                    m_rtRampStartGain = 0.0;
                    m_rtRampDoneFrames = 0;
                    m_rtLastSampleL = 0.0;
                    m_rtLastSampleR = 0.0;
                    m_rtHasAudibleWorkerSeq = false;
                    m_rtDeckHasWorkerSeq[deckIndex(newTarget)] = false;
                    beginRtMeasurement();
                } else {
                    // Reverse direction continuously from current m_rtGain down to 0.0.
                    m_rtRampStartGains.fill(0.0);
                    m_rtRampStartGains[deckIndex(m_rtAudibleDeckId)] = m_rtGain;
                    m_rtRampStartGain = m_rtGain;
                    m_rtRampDoneFrames = 0;
                    m_rtPhase = TransitionPhase::FadeOut;
                }
            }
        }

        // 2. Render audio frames across Crossfade / FadeOut -> Flip -> FadeIn -> Idle without gain discontinuities
        size_t pos = 0;
        size_t totalRendered = 0;
        static constexpr double kPi = 3.14159265358979323846;
        static constexpr double kHalfPi = 1.57079632679489661923;

        while (pos < frames) {
            const size_t rem = frames - pos;
            double* dstL = outLeft + pos;
            double* dstR = outRight + pos;
            ReferenceDeck* audible = deck(m_rtAudibleDeckId);

            if (m_rtPhase == TransitionPhase::Crossfade) {
                const size_t tgtIdx = deckIndex(m_rtTargetDeckId);
                const size_t stepsLeft = (m_rtRampTotalFrames > m_rtRampDoneFrames)
                                             ? (m_rtRampTotalFrames - m_rtRampDoneFrames)
                                             : 0;
                if (stepsLeft == 0) {
                    m_rtGain = 1.0;
                    m_rtDeckGains.fill(0.0);
                    m_rtDeckGains[tgtIdx] = 1.0;
                    m_rtAudibleDeckId = m_rtTargetDeckId;
                    m_audibleDeckId.store(m_rtAudibleDeckId, std::memory_order_release);
                    m_rtPhase = TransitionPhase::Idle;
                    finishRtMeasurement();
                    continue;
                }

                const size_t chunk = std::min(std::min(rem, stepsLeft), size_t(4096));
                std::fill_n(dstL, chunk, 0.0);
                std::fill_n(dstR, chunk, 0.0);

                ReferenceDeck* tgtDeck = m_decks[tgtIdx].get();
                size_t inRead = 0;
                if (tgtDeck) {
                    inRead = tgtDeck->renderBlock(m_xfadeL.data(), m_xfadeR.data(), chunk);
                    m_rtDeckWorkerSeq[tgtIdx] = tgtDeck->worker().stateTransitionSeq();
                    m_rtDeckHasWorkerSeq[tgtIdx] = true;
                    if (tgtIdx == deckIndex(m_rtAudibleDeckId)) {
                        m_rtAudibleWorkerSeq = m_rtDeckWorkerSeq[tgtIdx];
                        m_rtHasAudibleWorkerSeq = true;
                    }
                    for (size_t i = 0; i < inRead; ++i) {
                        const double progress = static_cast<double>(m_rtRampDoneFrames + i + 1) /
                                                static_cast<double>(m_rtRampTotalFrames);
                        double gIn = m_rtRampStartGains[tgtIdx] +
                                     (1.0 - m_rtRampStartGains[tgtIdx]) * std::sin(kHalfPi * progress);
                        if (m_rtRampDoneFrames + i + 1 >= m_rtRampTotalFrames) {
                            gIn = 1.0;
                        }
                        m_rtDeckGains[tgtIdx] = gIn;
                        m_rtDeckLastL[tgtIdx] = m_xfadeL[i];
                        m_rtDeckLastR[tgtIdx] = m_xfadeR[i];
                        dstL[i] += m_xfadeL[i] * gIn;
                        dstR[i] += m_xfadeR[i] * gIn;
                    }
                }
                if (inRead < chunk) {
                    const double progress = static_cast<double>(m_rtRampDoneFrames + chunk) /
                                            static_cast<double>(m_rtRampTotalFrames);
                    m_rtDeckGains[tgtIdx] = (m_rtRampDoneFrames + chunk >= m_rtRampTotalFrames)
                                                ? 1.0
                                                : (m_rtRampStartGains[tgtIdx] +
                                                   (1.0 - m_rtRampStartGains[tgtIdx]) * std::sin(kHalfPi * progress));
                }

                for (size_t d = 0; d < 4; ++d) {
                    if (d == tgtIdx) continue;
                    if (m_rtRampStartGains[d] <= 1e-9) {
                        m_rtDeckGains[d] = 0.0;
                        if (m_decks[d] && m_decks[d]->state() == TransportState::Playing) {
                            m_decks[d]->renderBlock(m_discardL.data(), m_discardR.data(), chunk);
                        }
                        continue;
                    }
                    ReferenceDeck* outDeck = m_decks[d].get();
                    const size_t outRead = outDeck
                        ? outDeck->renderFadeOutBlock(m_xfadeL.data(), m_xfadeR.data(), chunk,
                                                      m_rtDeckWorkerSeq[d], m_rtDeckHasWorkerSeq[d])
                        : 0;
                    for (size_t i = 0; i < chunk; ++i) {
                        if (i < outRead) {
                            m_rtDeckLastL[d] = m_xfadeL[i];
                            m_rtDeckLastR[d] = m_xfadeR[i];
                        }
                        const double progress = static_cast<double>(m_rtRampDoneFrames + i + 1) /
                                                static_cast<double>(m_rtRampTotalFrames);
                        double gOut = m_rtRampStartGains[d] * std::cos(kHalfPi * progress);
                        if (m_rtRampDoneFrames + i + 1 >= m_rtRampTotalFrames) {
                            gOut = 0.0;
                        }
                        m_rtDeckGains[d] = gOut;
                        const double sL = (i < outRead) ? m_xfadeL[i] : m_rtDeckLastL[d];
                        const double sR = (i < outRead) ? m_xfadeR[i] : m_rtDeckLastR[d];
                        dstL[i] += sL * gOut;
                        dstR[i] += sR * gOut;
                    }
                }

                m_rtRampDoneFrames += chunk;
                m_rtGain = m_rtDeckGains[tgtIdx];
                m_rtLastSampleL = dstL[chunk - 1];
                m_rtLastSampleR = dstR[chunk - 1];
                if (m_rtMeasuringTransition) {
                    m_rtMeasFadeOutFrames += chunk;
                    m_rtMeasFadeInFrames += chunk;
                }
                totalRendered += std::max(inRead, size_t{0});
                pos += chunk;

                if (m_rtRampDoneFrames * 2 >= m_rtRampTotalFrames && m_rtAudibleDeckId != m_rtTargetDeckId) {
                    m_rtAudibleDeckId = m_rtTargetDeckId;
                    m_audibleDeckId.store(m_rtAudibleDeckId, std::memory_order_release);
                    m_rtAudibleWorkerSeq = m_rtDeckWorkerSeq[tgtIdx];
                    m_rtHasAudibleWorkerSeq = m_rtDeckHasWorkerSeq[tgtIdx];
                }
                if (m_rtRampDoneFrames >= m_rtRampTotalFrames) {
                    m_rtGain = 1.0;
                    m_rtDeckGains.fill(0.0);
                    m_rtDeckGains[tgtIdx] = 1.0;
                    m_rtDeckLastL.fill(0.0);
                    m_rtDeckLastR.fill(0.0);
                    m_rtAudibleDeckId = m_rtTargetDeckId;
                    m_audibleDeckId.store(m_rtAudibleDeckId, std::memory_order_release);
                    m_rtAudibleWorkerSeq = m_rtDeckWorkerSeq[tgtIdx];
                    m_rtHasAudibleWorkerSeq = m_rtDeckHasWorkerSeq[tgtIdx];
                    m_rtPhase = TransitionPhase::Idle;
                    finishRtMeasurement();
                }
            } else if (m_rtPhase == TransitionPhase::FadeOut) {
                const size_t audIdx = deckIndex(m_rtAudibleDeckId);
                bool multiDeckFade = false;
                for (size_t d = 0; d < 4; ++d) {
                    if (d != audIdx && m_rtRampStartGains[d] > 1e-9) {
                        multiDeckFade = true;
                        break;
                    }
                }
                const size_t stepsLeft = (m_rtUseRaisedCosine || multiDeckFade)
                    ? ((m_rtRampTotalFrames > m_rtRampDoneFrames) ? (m_rtRampTotalFrames - m_rtRampDoneFrames) : 0)
                    : ((m_rtGain > 1e-9)
                           ? std::max<size_t>(1, static_cast<size_t>(std::ceil((m_rtGain / m_rtRampStep) - 1e-9)))
                           : 0);
                if (stepsLeft == 0) {
                    m_rtGain = 0.0;
                    m_rtDeckGains.fill(0.0);
                    m_rtLastSampleL = 0.0;
                    m_rtLastSampleR = 0.0;
                    m_rtDeckLastL.fill(0.0);
                    m_rtDeckLastR.fill(0.0);
                    m_rtHasAudibleWorkerSeq = false;
                    m_rtDeckHasWorkerSeq[deckIndex(m_rtTargetDeckId)] = false;
                    m_rtRampDoneFrames = 0;
                    m_rtRampStartGain = 0.0;
                    m_rtAudibleDeckId = m_rtTargetDeckId;
                    m_audibleDeckId.store(m_rtAudibleDeckId, std::memory_order_release);
                    m_rtPhase = TransitionPhase::FadeIn;
                    continue;
                }

                const size_t chunk = std::min(std::min(rem, stepsLeft), size_t(4096));

                size_t totalChunkRead = 0;
                if (!multiDeckFade) {
                    const size_t read = audible
                        ? audible->renderFadeOutBlock(dstL, dstR, chunk, m_rtAudibleWorkerSeq, m_rtHasAudibleWorkerSeq)
                        : 0;
                    if (!audible) {
                        std::fill_n(dstL, chunk, 0.0);
                        std::fill_n(dstR, chunk, 0.0);
                    }
                    for (size_t i = 0; i < chunk; ++i) {
                        if (i < read) {
                            m_rtLastSampleL = dstL[i];
                            m_rtLastSampleR = dstR[i];
                        }
                        if (m_rtUseRaisedCosine) {
                            ++m_rtRampDoneFrames;
                            const double progress = std::min(1.0, static_cast<double>(m_rtRampDoneFrames) /
                                                                  static_cast<double>(m_rtRampTotalFrames));
                            m_rtGain = m_rtRampStartGain * 0.5 * (1.0 + std::cos(kPi * progress));
                            if (m_rtRampDoneFrames >= m_rtRampTotalFrames) m_rtGain = 0.0;
                        } else {
                            m_rtGain = std::max(0.0, m_rtGain - m_rtRampStep);
                        }
                        m_rtDeckGains[audIdx] = m_rtGain;
                    m_rtDeckLastL[audIdx] = m_rtLastSampleL;
                    m_rtDeckLastR[audIdx] = m_rtLastSampleR;
                        if (i < read) {
                            dstL[i] *= m_rtGain;
                            dstR[i] *= m_rtGain;
                        } else {
                            dstL[i] = m_rtLastSampleL * m_rtGain;
                            dstR[i] = m_rtLastSampleR * m_rtGain;
                        }
                    }
                    advanceBackgroundDecks(audible, chunk);
                    totalChunkRead = read;
                } else {
                    std::fill_n(dstL, chunk, 0.0);
                    std::fill_n(dstR, chunk, 0.0);
                    for (size_t d = 0; d < 4; ++d) {
                        if (m_rtRampStartGains[d] <= 1e-9) {
                            if (m_decks[d] && m_decks[d]->state() == TransportState::Playing) {
                                m_decks[d]->renderBlock(m_discardL.data(), m_discardR.data(), chunk);
                            }
                            continue;
                        }
                        ReferenceDeck* fd = m_decks[d].get();
                        const size_t r = fd
                            ? fd->renderFadeOutBlock(m_xfadeL.data(), m_xfadeR.data(), chunk,
                                                     m_rtDeckWorkerSeq[d], m_rtDeckHasWorkerSeq[d])
                            : 0;
                        totalChunkRead = std::max(totalChunkRead, r);
                        for (size_t i = 0; i < chunk; ++i) {
                            if (i < r) {
                                m_rtDeckLastL[d] = m_xfadeL[i];
                                m_rtDeckLastR[d] = m_xfadeR[i];
                            }
                            const double progress = std::min(1.0, static_cast<double>(m_rtRampDoneFrames + i + 1) /
                                                                  static_cast<double>(m_rtRampTotalFrames));
                            double gD = m_rtUseRaisedCosine
                                ? (m_rtRampStartGains[d] * 0.5 * (1.0 + std::cos(kPi * progress)))
                                : std::max(0.0, m_rtRampStartGains[d] * (1.0 - progress));
                            if (m_rtRampDoneFrames + i + 1 >= m_rtRampTotalFrames) gD = 0.0;
                            m_rtDeckGains[d] = gD;
                            const double sL = (i < r) ? m_xfadeL[i] : m_rtDeckLastL[d];
                            const double sR = (i < r) ? m_xfadeR[i] : m_rtDeckLastR[d];
                            dstL[i] += sL * gD;
                            dstR[i] += sR * gD;
                        }
                    }
                    m_rtRampDoneFrames += chunk;
                    m_rtGain = *std::max_element(m_rtDeckGains.begin(), m_rtDeckGains.end());
                }

                if (m_rtMeasuringTransition) {
                    m_rtMeasFadeOutFrames += chunk;
                }
                totalRendered += totalChunkRead;
                pos += chunk;

                if (m_rtGain <= 1e-9 || chunk == stepsLeft) {
                    m_rtGain = 0.0;
                    m_rtDeckGains.fill(0.0);
                    m_rtLastSampleL = 0.0;
                    m_rtLastSampleR = 0.0;
                    m_rtDeckLastL.fill(0.0);
                    m_rtDeckLastR.fill(0.0);
                    m_rtHasAudibleWorkerSeq = false;
                    m_rtDeckHasWorkerSeq[deckIndex(m_rtTargetDeckId)] = false;
                    m_rtRampDoneFrames = 0;
                    m_rtRampStartGain = 0.0;
                    m_rtAudibleDeckId = m_rtTargetDeckId;
                    m_audibleDeckId.store(m_rtAudibleDeckId, std::memory_order_release);
                    m_rtPhase = TransitionPhase::FadeIn;
                }
            } else if (m_rtPhase == TransitionPhase::FadeIn) {
                if (m_rtHoldArmed) {
                    if (m_holdReleaseSeq.load(std::memory_order_acquire) == m_rtHoldForSeq) {
                        m_rtHoldArmed = false;
                        m_rtHoldingAtZero = false;
                    } else {
                        if (!m_rtHoldingAtZero) {
                            m_rtHoldingAtZero = true;
                            m_rtHoldStartNs = steadyNowNs();
                            m_rtHoldFrames = 0;
                            m_rtGain = 0.0;
                            m_rtDeckGains.fill(0.0);
                            m_rtRampDoneFrames = 0;
                            m_rtRampStartGain = 0.0;
                            m_rtPhaseMirror.store(static_cast<uint8_t>(m_rtPhase), std::memory_order_release);
                            m_rtGainMirror.store(0.0, std::memory_order_release);
                            m_rtHoldingMirror.store(true, std::memory_order_release);
                            m_rtHoldReadySeq.store(m_rtHoldForSeq, std::memory_order_release);
                        }
                        const int64_t elapsedNs = steadyNowNs() - m_rtHoldStartNs;
                        const size_t maxHoldFrames = std::max<size_t>(
                            1, static_cast<size_t>(std::llround(m_rtHoldSampleRate * 0.5)));
                        if (elapsedNs >= 500'000'000LL || m_rtHoldFrames >= maxHoldFrames) {
                            m_rtHoldArmed = false;
                            m_rtHoldingAtZero = false;
                        } else {
                            std::fill_n(dstL, rem, 0.0);
                            std::fill_n(dstR, rem, 0.0);
                            m_rtGain = 0.0;
                            m_rtLastSampleL = 0.0;
                            m_rtLastSampleR = 0.0;
                            advanceBackgroundDecks(audible, rem);
                            if (m_rtMeasuringTransition) {
                                m_rtMeasZeroFrames += rem;
                            }
                            m_rtHoldFrames += rem;
                            pos += rem;
                            continue;
                        }
                    }
                }

                if (!audible || !audible->isPlaying()) {
                    std::fill_n(dstL, rem, 0.0);
                    std::fill_n(dstR, rem, 0.0);
                    m_rtGain = 0.0;
                    m_rtDeckGains.fill(0.0);
                    m_rtRampDoneFrames = 0;
                    m_rtRampStartGain = 0.0;
                    m_rtLastSampleL = 0.0;
                    m_rtLastSampleR = 0.0;
                    advanceBackgroundDecks(audible, rem);
                    if (m_rtMeasuringTransition) {
                        m_rtMeasZeroFrames += rem;
                    }
                    pos += rem;
                } else {
                    const size_t audIdx = deckIndex(m_rtAudibleDeckId);
                    const size_t stepsLeft = m_rtUseRaisedCosine
                        ? ((m_rtRampTotalFrames > m_rtRampDoneFrames) ? (m_rtRampTotalFrames - m_rtRampDoneFrames) : 0)
                        : ((m_rtGain < 1.0 - 1e-9)
                               ? std::max<size_t>(1, static_cast<size_t>(std::ceil(((1.0 - m_rtGain) / m_rtRampStep) - 1e-9)))
                               : 0);
                    if (stepsLeft == 0) {
                        m_rtGain = 1.0;
                        m_rtDeckGains.fill(0.0);
                        m_rtDeckGains[audIdx] = 1.0;
                        m_rtPhase = TransitionPhase::Idle;
                        finishRtMeasurement();
                        continue;
                    }

                    const size_t chunk = std::min(rem, stepsLeft);
                    const size_t read = audible->renderBlock(dstL, dstR, chunk);
                    m_rtAudibleWorkerSeq = audible->worker().stateTransitionSeq();
                    m_rtHasAudibleWorkerSeq = true;
                    m_rtDeckWorkerSeq[audIdx] = m_rtAudibleWorkerSeq;
                    m_rtDeckHasWorkerSeq[audIdx] = true;
                    for (size_t i = 0; i < read; ++i) {
                        m_rtLastSampleL = dstL[i];
                        m_rtLastSampleR = dstR[i];
                        if (m_rtUseRaisedCosine) {
                            ++m_rtRampDoneFrames;
                            const double progress = std::min(1.0, static_cast<double>(m_rtRampDoneFrames) /
                                                                  static_cast<double>(m_rtRampTotalFrames));
                            m_rtGain = m_rtRampStartGain +
                                       (1.0 - m_rtRampStartGain) * (0.5 * (1.0 - std::cos(kPi * progress)));
                            if (m_rtRampDoneFrames >= m_rtRampTotalFrames) m_rtGain = 1.0;
                        } else {
                            m_rtGain = std::min(1.0, m_rtGain + m_rtRampStep);
                        }
                        dstL[i] *= m_rtGain;
                        dstR[i] *= m_rtGain;
                    }
                    m_rtDeckGains[audIdx] = m_rtGain;
                    m_rtDeckLastL[audIdx] = m_rtLastSampleL;
                    m_rtDeckLastR[audIdx] = m_rtLastSampleR;
                    if (read < chunk) {
                        m_rtLastSampleL = 0.0;
                        m_rtLastSampleR = 0.0;
                    }

                    advanceBackgroundDecks(audible, chunk);
                    if (m_rtMeasuringTransition) {
                        m_rtMeasFadeInFrames += read;
                        if (read < chunk) {
                            m_rtMeasZeroFrames += (chunk - read);
                        }
                    }
                    totalRendered += read;
                    pos += chunk;

                    if (m_rtGain >= 1.0 - 1e-9 || read == stepsLeft) {
                        m_rtGain = 1.0;
                        m_rtDeckGains.fill(0.0);
                        m_rtDeckGains[audIdx] = 1.0;
                        m_rtPhase = TransitionPhase::Idle;
                        finishRtMeasurement();
                    }
                }
            } else { // TransitionPhase::Idle
                const size_t audIdx = deckIndex(m_rtAudibleDeckId);
                size_t read = 0;
                if (audible) {
                    read = audible->renderBlock(dstL, dstR, rem);
                    m_rtAudibleWorkerSeq = audible->worker().stateTransitionSeq();
                    m_rtHasAudibleWorkerSeq = true;
                    m_rtDeckWorkerSeq[audIdx] = m_rtAudibleWorkerSeq;
                    m_rtDeckHasWorkerSeq[audIdx] = true;
                } else {
                    std::fill_n(dstL, rem, 0.0);
                    std::fill_n(dstR, rem, 0.0);
                }
                m_rtGain = 1.0;
                m_rtDeckGains.fill(0.0);
                m_rtDeckGains[audIdx] = 1.0;
                m_rtLastSampleL = dstL[rem - 1];
                m_rtLastSampleR = dstR[rem - 1];
                m_rtDeckLastL[audIdx] = m_rtLastSampleL;
                m_rtDeckLastR[audIdx] = m_rtLastSampleR;
                advanceBackgroundDecks(audible, rem);
                totalRendered += read;
                pos += rem;
            }
        }

        m_rtPhaseMirror.store(static_cast<uint8_t>(m_rtPhase), std::memory_order_release);
        m_rtGainMirror.store(m_rtGain, std::memory_order_release);
        m_rtHoldingMirror.store(m_rtHoldingAtZero, std::memory_order_release);
        return totalRendered;
    }

    /// Backward-compatible interleaved rendering for Phase 0 benchmarks
    size_t renderBlock(double* outInterleaved, size_t frames) {
        ReferenceDeck* act = activeDeck();
        if (act) {
            return act->renderBlock(outInterleaved, frames);
        }
        std::fill_n(outInterleaved, frames * 2, 0.0);
        return 0;
    }

    /// Cooperative stop & join of all 4 deck decoder workers with per-worker timeout (Spec §4 / §4.1).
    /// Returns true if all workers stopped within timeoutMsPerDeck, false if any timed out.
    bool stopAllWorkersWithTimeout(uint32_t timeoutMsPerDeck = 3000,
                                   std::vector<char>* outTimedOutDecks = nullptr) {
        for (auto& d : m_decks) {
            if (d) {
                d->requestWorkerStop();
            }
        }
        bool allJoined = true;
        for (size_t i = 0; i < m_decks.size(); ++i) {
            if (m_decks[i] && !m_decks[i]->waitForWorkerStop(timeoutMsPerDeck)) {
                allJoined = false;
                if (outTimedOutDecks) {
                    outTimedOutDecks->push_back(static_cast<char>('A' + i));
                }
            }
        }
        return allJoined;
    }

private:
    static int64_t steadyNowNs() noexcept {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(
                   std::chrono::steady_clock::now().time_since_epoch())
            .count();
    }

    static size_t deckIndex(char id) noexcept {
        const char upper = (id >= 'a' && id <= 'd') ? static_cast<char>(id - 'a' + 'A') : id;
        return (upper >= 'A' && upper <= 'D') ? static_cast<size_t>(upper - 'A') : size_t(0);
    }

    static size_t computeRampFrames(double rate) noexcept {
        if (rate <= 0.0) {
            rate = 48000.0;
        }
        return static_cast<size_t>(std::clamp(std::llround(rate * 0.005), 32LL, 1024LL));
    }

    static size_t computeCrossfadeFrames(double rate) noexcept {
        if (rate <= 0.0) {
            rate = 48000.0;
        }
        return static_cast<size_t>(std::clamp(std::llround(rate * 0.010), 48LL, 2048LL));
    }

    static size_t computeDeclickFrames(double rate) noexcept {
        if (rate <= 0.0) {
            rate = 48000.0;
        }
        return static_cast<size_t>(std::clamp(std::llround(rate * 0.006), 32LL, 1536LL));
    }

    static uint64_t packSwitchRequest(uint32_t seq, char targetId, uint16_t rampFrames,
                                      bool sourceActive, bool holdAtZero,
                                      bool overlapCrossfade = false,
                                      bool raisedCosine = false) noexcept {
        return static_cast<uint64_t>(seq) |
               (static_cast<uint64_t>(static_cast<uint8_t>(targetId)) << 32) |
               (static_cast<uint64_t>(rampFrames) << 40) |
               (sourceActive ? (1ULL << 56) : 0ULL) |
               (holdAtZero ? (1ULL << 57) : 0ULL) |
               (overlapCrossfade ? (1ULL << 58) : 0ULL) |
               (raisedCosine ? (1ULL << 59) : 0ULL);
    }

    static uint32_t unpackSeq(uint64_t req) noexcept {
        return static_cast<uint32_t>(req & 0xFFFFFFFFULL);
    }

    static char unpackTarget(uint64_t req) noexcept {
        return static_cast<char>(static_cast<uint8_t>((req >> 32) & 0xFFULL));
    }

    static size_t unpackRampFrames(uint64_t req) noexcept {
        return static_cast<size_t>((req >> 40) & 0xFFFFULL);
    }

    static bool unpackSourceActive(uint64_t req) noexcept {
        return ((req >> 56) & 1ULL) != 0ULL;
    }

    static bool unpackHoldAtZero(uint64_t req) noexcept {
        return ((req >> 57) & 1ULL) != 0ULL;
    }

    static bool unpackOverlapCrossfade(uint64_t req) noexcept {
        return ((req >> 58) & 1ULL) != 0ULL;
    }

    static bool unpackRaisedCosine(uint64_t req) noexcept {
        return ((req >> 59) & 1ULL) != 0ULL;
    }

    uint32_t armSwitchTransitionLocked(char targetId, double rate, bool srcWasPlaying, bool holdAtZero,
                                       bool overlapCrossfade, bool raisedCosine,
                                       size_t& outRampFrames, size_t& outPlannedFadeOut,
                                       size_t& outPlannedFadeIn, double& outTransitionMs) {
        const size_t rampFrames = overlapCrossfade
            ? computeCrossfadeFrames(rate)
            : (raisedCosine ? computeDeclickFrames(rate) : computeRampFrames(rate));
        const uint64_t prevReq = m_switchRequest.load(std::memory_order_relaxed);
        const uint32_t prevSeq = unpackSeq(prevReq);
        const uint32_t acked = m_rtAckedSeq.load(std::memory_order_acquire);
        const bool prevUnackedActive = (prevSeq != acked) && unpackSourceActive(prevReq);
        const bool effectiveSourceActive = srcWasPlaying || prevUnackedActive;

        uint32_t nextSeq = prevSeq + 1;
        if (nextSeq == 0) {
            nextSeq = 1;
        }
        if (holdAtZero) {
            m_activeHoldSeq.store(nextSeq, std::memory_order_release);
        } else {
            m_activeHoldSeq.store(0, std::memory_order_release);
        }
        m_switchRequest.store(
            packSwitchRequest(nextSeq, targetId, static_cast<uint16_t>(rampFrames),
                              effectiveSourceActive, holdAtZero, overlapCrossfade, raisedCosine),
            std::memory_order_release);

        outRampFrames = rampFrames;
        const double effectiveRate = (rate > 0.0) ? rate : 48000.0;
        if (overlapCrossfade && effectiveSourceActive) {
            outPlannedFadeOut = rampFrames;
            outPlannedFadeIn = rampFrames;
            outTransitionMs = static_cast<double>(rampFrames) * 1000.0 / effectiveRate;
        } else {
            outPlannedFadeOut = effectiveSourceActive ? rampFrames : 0;
            outPlannedFadeIn = rampFrames;
            outTransitionMs = static_cast<double>(outPlannedFadeOut + outPlannedFadeIn) * 1000.0 / effectiveRate;
        }
        return holdAtZero ? nextSeq : 0;
    }

    void beginRtMeasurement() noexcept {
        m_rtMeasuringTransition = true;
        m_rtMeasFadeOutFrames = 0;
        m_rtMeasZeroFrames = 0;
        m_rtMeasFadeInFrames = 0;
    }

    void finishRtMeasurement() noexcept {
        if (!m_rtMeasuringTransition) {
            return;
        }
        m_rtMeasuringTransition = false;
        uint16_t seq = static_cast<uint16_t>(m_rtMeasSeq + 1);
        if (seq == 0) {
            seq = 1;
        }
        m_rtMeasSeq = seq;

        const uint64_t fo = std::min<size_t>(m_rtMeasFadeOutFrames, 0xFFFFu);
        const uint64_t zr = std::min<size_t>(m_rtMeasZeroFrames, 0xFFFFu);
        const uint64_t fi = std::min<size_t>(m_rtMeasFadeInFrames, 0xFFFFu);
        const double rate = m_graphRate.load(std::memory_order_relaxed);
        m_lastMeasuredGraphRate.store(rate > 0.0 ? rate : 48000.0, std::memory_order_relaxed);
        const uint64_t packed = static_cast<uint64_t>(seq) |
                                (fo << 16) |
                                (zr << 32) |
                                (fi << 48);
        m_lastCompletedTransitionPacked.store(packed, std::memory_order_release);
    }

    void advanceBackgroundDecks(const ReferenceDeck* audibleForChunk, size_t chunkFrames) noexcept {
        for (auto& d : m_decks) {
            if (d && d.get() != audibleForChunk && d->state() == TransportState::Playing) {
                size_t remaining = chunkFrames;
                while (remaining > 0) {
                    const size_t c = std::min(remaining, size_t(4096));
                    d->renderBlock(m_discardL.data(), m_discardR.data(), c);
                    remaining -= c;
                }
            }
        }
    }

    void pauseOtherDecks(const ReferenceDeck* target, bool markFolderSwitch) {
        for (auto& d : m_decks) {
            if (d && d.get() != target && d->isPlaying()) {
                d->pause();
                if (markFolderSwitch && d->folderSession().isActive()) {
                    d->setPausedByNormalSwitch(true);
                }
            }
        }
    }

    std::atomic<double> m_graphRate{48000.0};
    std::atomic<char> m_activeDeckId{'A'};
    std::atomic<char> m_previousDeckId{'B'};
    std::atomic<char> m_audibleDeckId{'A'};

    // Lock-free Control -> Audio transition signaling
    std::mutex m_switchControlMutex; // Control Thread only (never acquired on Audio Thread)
    std::atomic<uint64_t> m_switchRequest{0};
    std::atomic<uint32_t> m_rtAckedSeq{0};
    std::atomic<uint8_t> m_rtPhaseMirror{static_cast<uint8_t>(TransitionPhase::Idle)};
    std::atomic<double> m_rtGainMirror{1.0};
    std::atomic<bool> m_rtHoldingMirror{false};
    std::atomic<uint32_t> m_activeHoldSeq{0};
    std::atomic<uint32_t> m_holdReleaseSeq{0};
    std::atomic<uint32_t> m_rtHoldReadySeq{0};
    std::atomic<double> m_lastMeasuredGraphRate{48000.0};
    std::atomic<uint64_t> m_lastCompletedTransitionPacked{0};

    // Audio Thread-owned transition state machine (zero locks, zero allocations)
    char m_rtAudibleDeckId{'A'};
    char m_rtTargetDeckId{'A'};
    TransitionPhase m_rtPhase{TransitionPhase::Idle};
    double m_rtGain{1.0};
    double m_rtRampStep{1.0 / 240.0};
    size_t m_rtRampTotalFrames{240};
    size_t m_rtRampDoneFrames{0};
    double m_rtRampStartGain{1.0};
    bool m_rtUseRaisedCosine{false};
    std::array<double, 4> m_rtDeckGains{1.0, 0.0, 0.0, 0.0};
    std::array<double, 4> m_rtRampStartGains{1.0, 0.0, 0.0, 0.0};
    std::array<double, 4> m_rtDeckLastL{};
    std::array<double, 4> m_rtDeckLastR{};
    std::array<uint64_t, 4> m_rtDeckWorkerSeq{};
    std::array<bool, 4> m_rtDeckHasWorkerSeq{};
    uint32_t m_rtSeenSeq{0};
    double m_rtLastSampleL{0.0};
    double m_rtLastSampleR{0.0};
    uint64_t m_rtAudibleWorkerSeq{0};
    bool m_rtHasAudibleWorkerSeq{false};
    bool m_rtHoldArmed{false};
    bool m_rtHoldingAtZero{false};
    uint32_t m_rtHoldForSeq{0};
    int64_t m_rtHoldStartNs{0};
    size_t m_rtHoldFrames{0};
    double m_rtHoldSampleRate{48000.0};
    bool m_rtMeasuringTransition{false};
    size_t m_rtMeasFadeOutFrames{0};
    size_t m_rtMeasZeroFrames{0};
    size_t m_rtMeasFadeInFrames{0};
    uint16_t m_rtMeasSeq{0};

    std::array<std::unique_ptr<ReferenceDeck>, 4> m_decks;

    // Pre-allocated Audio Thread scratch buffers for background deck advancement and crossfade mixing (zero RT heap allocation)
    alignas(64) std::array<double, 4096> m_discardL{};
    alignas(64) std::array<double, 4096> m_discardR{};
    alignas(64) std::array<double, 4096> m_xfadeL{};
    alignas(64) std::array<double, 4096> m_xfadeR{};
};

} // namespace desk32::engine::deck

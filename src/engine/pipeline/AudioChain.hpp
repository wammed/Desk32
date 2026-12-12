#pragma once

#include "AudioNode.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

namespace desk32::engine::pipeline {

enum class ChainPurpose {
    MasteringChain,          ///< Upstream master chain before Logical Render Tap
    ListeningCorrectionChain,///< Downstream listening path (headphone/speaker correction)
    RenderMonitorChain       ///< Downstream render monitor audition path
};

class AudioChain {
public:
    static constexpr size_t MAX_NODES = 16; ///< Upper bound on DSP nodes per chain for bounded O(N) traversal (P0-29)
    static constexpr size_t DRY_SCRATCH_FRAMES = AudioNode::DEFAULT_MAX_BLOCK_SIZE;

    explicit AudioChain(std::string name, ChainPurpose purpose)
        : m_name(std::move(name))
        , m_purpose(purpose)
    {
        m_nodes.reserve(MAX_NODES);
    }

    [[nodiscard]] const std::string& name() const noexcept { return m_name; }
    [[nodiscard]] ChainPurpose purpose() const noexcept { return m_purpose; }

    /// Deep-clone chain and all contained DSP nodes (P0-08)
    [[nodiscard]] std::unique_ptr<AudioChain> clone() const {
        auto copy = std::make_unique<AudioChain>(m_name, m_purpose);
        for (const auto& node : m_nodes) {
            if (node) {
                copy->appendNode(node->clone());
            }
        }
        copy->setSampleRateOnly(m_sampleRate);
        copy->setBypassed(isBypassed());
        return copy;
    }

    /// Append node to chain with structural verification (Section 9.2).
    /// Returns false and rejects the node if affiliation rules are violated:
    /// - NodeAffiliation::ListeningCorrection can ONLY be added to ChainPurpose::ListeningCorrectionChain.
    /// - NodeAffiliation::RenderMonitorOnly can ONLY be added to ChainPurpose::RenderMonitorChain.
    bool appendNode(std::shared_ptr<AudioNode> node) {
        if (!node) {
            m_rejectedNodeCount.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        if (m_nodes.size() >= MAX_NODES) {
            m_rejectedNodeCount.fetch_add(1, std::memory_order_relaxed);
            return false; // Enforce bounded chain size (P0-29)
        }

        if (m_purpose == ChainPurpose::MasteringChain) {
            if (node->affiliation() == NodeAffiliation::ListeningCorrection ||
                node->affiliation() == NodeAffiliation::RenderMonitorOnly) {
                m_rejectedNodeCount.fetch_add(1, std::memory_order_relaxed);
                return false; // Structurally forbidden!
            }
        } else if (m_purpose == ChainPurpose::RenderMonitorChain) {
            if (node->affiliation() == NodeAffiliation::ListeningCorrection) {
                m_rejectedNodeCount.fetch_add(1, std::memory_order_relaxed);
                return false; // Listening Correction must NEVER enter Render Monitor
            }
        }

        m_nodes.push_back(std::move(node));
        return true;
    }

    /// Remove node at index (Control Thread / Chain Builder only, P0-29).
    bool removeNode(size_t index) {
        if (index >= m_nodes.size()) return false;
        m_nodes.erase(m_nodes.begin() + static_cast<std::ptrdiff_t>(index));
        return true;
    }

    /// Clear all nodes from chain (Control Thread / Chain Builder only, P0-29).
    void clearNodes() {
        m_nodes.clear();
    }

    [[nodiscard]] uint64_t rejectedNodeCount() const noexcept {
        return m_rejectedNodeCount.load(std::memory_order_relaxed);
    }

    void configure(double sampleRate) {
        m_sampleRate = sampleRate;
        for (auto& node : m_nodes) {
            node->configure(sampleRate);
        }
    }

    /// Update only the chain's stored sample rate without reconfiguring already-configured nodes.
    void setSampleRateOnly(double sampleRate) noexcept {
        m_sampleRate = sampleRate;
    }

    void reset() {
        for (auto& node : m_nodes) {
            node->reset();
        }
        m_hasProcessedBlock = false;
        m_chainFadeRemaining = 0;
        m_nodeFadeRemaining.fill(0);
    }

    /// Reclaim retired DSP instances across all nodes outside Audio Thread (P0-21)
    void reclaimRetiredNodes() noexcept {
        for (auto& node : m_nodes) {
            if (node) {
                node->reclaimRetired();
            }
        }
    }

    [[nodiscard]] size_t nodeCount() const noexcept { return m_nodes.size(); }
    [[nodiscard]] const std::vector<std::shared_ptr<AudioNode>>& nodes() const noexcept { return m_nodes; }
    [[nodiscard]] AudioNode* node(size_t index) noexcept { return index < m_nodes.size() ? m_nodes[index].get() : nullptr; }
    [[nodiscard]] const AudioNode* node(size_t index) const noexcept { return index < m_nodes.size() ? m_nodes[index].get() : nullptr; }
    [[nodiscard]] std::shared_ptr<AudioNode> nodeShared(size_t index) const noexcept { return index < m_nodes.size() ? m_nodes[index] : nullptr; }

    [[nodiscard]] int64_t totalLatencyFrames() const noexcept {
        int64_t total = 0;
        for (const auto& node : m_nodes) {
            if (!node->isBypassed()) {
                total += node->latencyFrames();
            }
        }
        return total;
    }

    [[nodiscard]] bool isBypassed() const noexcept { return m_bypassed.load(std::memory_order_relaxed); }
    void setBypassed(bool bypassed) noexcept { m_bypassed.store(bypassed, std::memory_order_relaxed); }

    /// Keep live external transports phase-locked when the entire chain is bypassed (e.g. Direct Mode)
    /// without touching dry audio buffers.
    inline void maintainBypassedTransports(size_t frameCount) noexcept {
        const size_t nNodes = std::min(m_nodes.size(), MAX_NODES);
        for (size_t i = 0; i < nNodes; ++i) {
            m_nodes[i]->maintainBypassedTransport(frameCount);
        }
    }

    /// Real-time audio processing (zero heap allocations).
    /// Executes sequentially across active nodes and applies ~5ms raised-cosine dry/wet smoothing on bypass transitions (§5.9).
    /// Node input/output trims remain in the signal path even when individual nodes or the chain are bypassed.
    inline void process(double* left, double* right, size_t frameCount) {
        const bool curChainBypass = m_bypassed.load(std::memory_order_relaxed);
        const size_t nNodes = std::min(m_nodes.size(), MAX_NODES);

        if (!m_hasProcessedBlock) {
            m_prevChainBypassed = curChainBypass;
            for (size_t i = 0; i < nNodes; ++i) {
                m_prevNodeBypassed[i] = m_nodes[i]->isBypassed();
            }
            m_hasProcessedBlock = true;
            if (curChainBypass) {
                applyAllNodeTrimsWhileBypassed(left, right, frameCount, nNodes);
                return;
            }
            for (size_t i = 0; i < nNodes; ++i) {
                auto& node = m_nodes[i];
                node->applyInputTrim(left, right, frameCount);
                if (!node->isBypassed() || node->wantsProcessWhileBypassed()) {
                    node->process(left, right, frameCount);
                } else {
                    node->processBypassedTrimsOnly(left, right, frameCount);
                    node->maintainBypassedTransport(frameCount);
                }
                node->applyOutputTrim(left, right, frameCount);
            }
            return;
        }

        const size_t fadeLen = static_cast<size_t>(std::clamp(m_sampleRate * 0.005, 16.0, 2048.0));
        if (curChainBypass != m_prevChainBypassed) {
            updateBypassFade(m_chainFadeRemaining, m_chainFadeTotal, m_chainFadeToBypass,
                             curChainBypass, fadeLen);
            m_prevChainBypassed = curChainBypass;
        }

        if (curChainBypass && m_chainFadeRemaining == 0) {
            applyAllNodeTrimsWhileBypassed(left, right, frameCount, nNodes);
            return;
        }

        const bool applyChainFade = (m_chainFadeRemaining > 0) && (frameCount <= DRY_SCRATCH_FRAMES);
        if (applyChainFade) {
            std::memcpy(m_chainDryL.data(), left, frameCount * sizeof(double));
            std::memcpy(m_chainDryR.data(), right, frameCount * sizeof(double));
        } else if (curChainBypass) {
            applyAllNodeTrimsWhileBypassed(left, right, frameCount, nNodes);
            return;
        }

        for (size_t i = 0; i < nNodes; ++i) {
            auto& node = m_nodes[i];
            const bool nodeBypass = node->isBypassed();
            const bool tailBypass = (node->bypassBehavior() == BypassBehavior::TailPreserving);

            if (nodeBypass != m_prevNodeBypassed[i]) {
                m_prevNodeBypassed[i] = nodeBypass;
                if (!tailBypass && !curChainBypass) {
                    updateBypassFade(m_nodeFadeRemaining[i], m_nodeFadeTotal[i], m_nodeFadeToBypass[i],
                                     nodeBypass, fadeLen);
                } else {
                    m_nodeFadeRemaining[i] = 0;
                }
            }

            node->applyInputTrim(left, right, frameCount);

            const bool fadingNode = (m_nodeFadeRemaining[i] > 0) && (frameCount <= DRY_SCRATCH_FRAMES);
            if (!nodeBypass) {
                if (fadingNode) {
                    std::memcpy(m_nodeDryL.data(), left, frameCount * sizeof(double));
                    std::memcpy(m_nodeDryR.data(), right, frameCount * sizeof(double));
                    node->processFadePair(left, right, m_nodeDryL.data(), m_nodeDryR.data(), frameCount);
                    applyCrossfade(left, right, m_nodeDryL.data(), m_nodeDryR.data(),
                                   frameCount, m_nodeFadeRemaining[i], m_nodeFadeTotal[i], m_nodeFadeToBypass[i]);
                } else {
                    m_nodeFadeRemaining[i] = 0;
                    node->process(left, right, frameCount);
                }
            } else if (tailBypass && node->wantsProcessWhileBypassed()) {
                m_nodeFadeRemaining[i] = 0;
                node->process(left, right, frameCount);
            } else if (fadingNode && m_nodeFadeToBypass[i]) {
                std::memcpy(m_nodeDryL.data(), left, frameCount * sizeof(double));
                std::memcpy(m_nodeDryR.data(), right, frameCount * sizeof(double));
                node->setRtFadeForceActive(true);
                node->processFadePair(left, right, m_nodeDryL.data(), m_nodeDryR.data(), frameCount);
                node->setRtFadeForceActive(false);
                applyCrossfade(left, right, m_nodeDryL.data(), m_nodeDryR.data(),
                               frameCount, m_nodeFadeRemaining[i], m_nodeFadeTotal[i], true);
                if (m_nodeFadeRemaining[i] == 0) {
                    node->onBypassFadeOutComplete();
                }
            } else {
                m_nodeFadeRemaining[i] = 0;
                node->processBypassedTrimsOnly(left, right, frameCount);
                node->maintainBypassedTransport(frameCount);
            }

            node->applyOutputTrim(left, right, frameCount);
        }

        if (applyChainFade) {
            applyAllNodeTrimsStatic(m_chainDryL.data(), m_chainDryR.data(), frameCount, nNodes);
            applyCrossfade(left, right, m_chainDryL.data(), m_chainDryR.data(),
                           frameCount, m_chainFadeRemaining, m_chainFadeTotal, m_chainFadeToBypass);
            if (m_chainFadeToBypass && m_chainFadeRemaining == 0) {
                for (size_t i = 0; i < nNodes; ++i) {
                    m_nodes[i]->onChainBypassFadeOutComplete();
                }
            }
        }
    }

private:
    inline void applyAllNodeTrimsWhileBypassed(double* left, double* right, size_t frameCount, size_t nNodes) noexcept {
        for (size_t i = 0; i < nNodes; ++i) {
            auto& node = m_nodes[i];
            m_prevNodeBypassed[i] = node->isBypassed();
            m_nodeFadeRemaining[i] = 0;
            node->applyInputTrim(left, right, frameCount);
            node->processBypassedTrimsOnly(left, right, frameCount);
            node->maintainBypassedTransport(frameCount);
            node->applyOutputTrim(left, right, frameCount);
        }
    }

    inline void applyAllNodeTrimsStatic(double* left, double* right, size_t frameCount, size_t nNodes) const noexcept {
        for (size_t i = 0; i < nNodes; ++i) {
            const auto& node = m_nodes[i];
            node->applyInputTrimStatic(left, right, frameCount);
            node->processBypassedTrimsStatic(left, right, frameCount);
            node->applyOutputTrimStatic(left, right, frameCount);
        }
    }
    static inline void updateBypassFade(size_t& remaining, size_t& total, bool& toBypass,
                                        bool newBypass, size_t fadeLen) noexcept
    {
        if (remaining > 0 && total > 0 && toBypass != newBypass) {
            const double doneRatio = static_cast<double>(total - remaining) / static_cast<double>(total);
            total = fadeLen;
            remaining = std::clamp(static_cast<size_t>(std::llround(doneRatio * static_cast<double>(fadeLen))),
                                   size_t{1}, fadeLen);
        } else {
            total = fadeLen;
            remaining = fadeLen;
        }
        toBypass = newBypass;
    }

    static inline void applyCrossfade(double* wetL, double* wetR,
                                      const double* dryL, const double* dryR,
                                      size_t frameCount,
                                      size_t& fadeRemaining, size_t fadeTotal,
                                      bool fadeToBypass) noexcept
    {
        if (fadeTotal == 0 || fadeRemaining == 0) {
            fadeRemaining = 0;
            return;
        }
        static constexpr double kPi = 3.14159265358979323846;
        const double invTotal = 1.0 / static_cast<double>(fadeTotal);
        for (size_t i = 0; i < frameCount; ++i) {
            if (fadeRemaining > 0) {
                const size_t done = fadeTotal - fadeRemaining;
                const double progress = static_cast<double>(done) * invTotal;
                const double wetWeight = fadeToBypass
                    ? 0.5 * (1.0 + std::cos(kPi * progress))
                    : 0.5 * (1.0 - std::cos(kPi * progress));
                const double dryWeight = 1.0 - wetWeight;
                wetL[i] = wetL[i] * wetWeight + dryL[i] * dryWeight;
                wetR[i] = wetR[i] * wetWeight + dryR[i] * dryWeight;
                --fadeRemaining;
            } else if (fadeToBypass) {
                wetL[i] = dryL[i];
                wetR[i] = dryR[i];
            }
        }
    }

    std::string m_name;
    ChainPurpose m_purpose;
    std::vector<std::shared_ptr<AudioNode>> m_nodes;
    double m_sampleRate = 48000.0;
    std::atomic<bool> m_bypassed{false};
    std::atomic<uint64_t> m_rejectedNodeCount{0};

    bool m_hasProcessedBlock{false};
    bool m_prevChainBypassed{false};
    size_t m_chainFadeRemaining{0};
    size_t m_chainFadeTotal{0};
    bool m_chainFadeToBypass{false};

    std::array<bool, MAX_NODES> m_prevNodeBypassed{};
    std::array<size_t, MAX_NODES> m_nodeFadeRemaining{};
    std::array<size_t, MAX_NODES> m_nodeFadeTotal{};
    std::array<bool, MAX_NODES> m_nodeFadeToBypass{};

    alignas(64) std::array<double, DRY_SCRATCH_FRAMES> m_chainDryL{};
    alignas(64) std::array<double, DRY_SCRATCH_FRAMES> m_chainDryR{};
    alignas(64) std::array<double, DRY_SCRATCH_FRAMES> m_nodeDryL{};
    alignas(64) std::array<double, DRY_SCRATCH_FRAMES> m_nodeDryR{};
};

} // namespace desk32::engine::pipeline

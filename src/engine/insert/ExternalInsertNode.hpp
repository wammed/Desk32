#pragma once

#include "engine/pipeline/AudioNode.hpp"
#include "ExternalInsertBridge.hpp"
#include "DelayCompensationBuffer.hpp"
#include <memory>

namespace desk32::engine::insert {

/// External Insert Node on the AudioChain.
/// Provides a single serial external insert connection point via PipeWire/JACK ports to external plugin hosts (e.g., Carla).
/// Features:
/// - Feedback loop detection & automatic bypass
/// - Real-time safe delay compensation (PDC)
/// - Strict separation of reported vs measured latency
/// - Smooth disconnect and recovery handling without clicks or XRUNs
/// - Strictly ZERO dynamic heap allocations in real-time audio callback
class ExternalInsertNode : public pipeline::AudioNode {
public:
    explicit ExternalInsertNode(std::string name = "External Insert",
                                pipeline::NodeAffiliation affiliation = pipeline::NodeAffiliation::RenderCommon,
                                std::shared_ptr<ExternalInsertBridge> bridge = nullptr)
        : pipeline::AudioNode(std::move(name), affiliation)
        , m_bridge(bridge ? bridge : std::make_shared<ExternalInsertBridge>())
        , m_delayBuffer(std::make_unique<DelayCompensationBuffer>())
    {
        if (!bridge) {
            // Default to bypassed until configured and activated
            setBypassed(true);
        } else {
            // Preserve shared bridge's bypass state without mutating it
            pipeline::AudioNode::setBypassed(m_bridge->isBypassed());
        }
    }

    ~ExternalInsertNode() override = default;

    ExternalInsertNode(const ExternalInsertNode&) = delete;
    ExternalInsertNode& operator=(const ExternalInsertNode&) = delete;

    void configure(double sampleRate) override {
        pipeline::AudioNode::configure(sampleRate);
        m_sampleRate = sampleRate;
    }

    void reset() override {
        m_delayBuffer->reset();
    }

    void reclaimRetired() noexcept override {
        if (m_bridge) {
            m_bridge->reclaimRetiredMocks();
        }
    }

    void setDelayCompensationFrames(size_t frames) noexcept {
        m_delayBuffer->setDelayFrames(frames);
        if (m_bridge) {
            m_bridge->setDelayCompensationFrames(frames);
        }
    }

    [[nodiscard]] int64_t latencyFrames() const noexcept override {
        const int64_t sharedDelay = m_bridge ? m_bridge->delayCompensationFrames() : -1;
        const size_t pdc = (sharedDelay >= 0) ? static_cast<size_t>(sharedDelay) : m_delayBuffer->delayFrames();
        return static_cast<int64_t>(m_bridge->reportedLatencyFrames() + pdc);
    }

    [[nodiscard]] ExternalInsertBridge& bridge() noexcept { return *m_bridge; }
    [[nodiscard]] const ExternalInsertBridge& bridge() const noexcept { return *m_bridge; }
    [[nodiscard]] std::shared_ptr<ExternalInsertBridge> bridgeShared() const noexcept { return m_bridge; }

    [[nodiscard]] DelayCompensationBuffer& delayBuffer() noexcept { return *m_delayBuffer; }
    [[nodiscard]] const DelayCompensationBuffer& delayBuffer() const noexcept { return *m_delayBuffer; }

    void setBypassed(bool bypassed) noexcept override {
        pipeline::AudioNode::setBypassed(bypassed);
        m_bridge->setBypass(bypassed);
    }

    /// Updates only this shadow/UI node's bypass flag without mutating the shared
    /// bridge bypass state (preserving RT block-boundary transitions via SetNodeBypass).
    void setLocalBypassOnly(bool bypassed) noexcept {
        pipeline::AudioNode::setBypassed(bypassed);
    }

    [[nodiscard]] bool isBypassed() const noexcept override {
        return pipeline::AudioNode::isBypassed() || m_bridge->isBypassed();
    }

    [[nodiscard]] pipeline::NodeState nodeState() const noexcept override {
        const auto st = m_bridge ? m_bridge->state() : InsertState::NotConfigured;
        if (st == InsertState::Error || st == InsertState::Disconnected ||
            st == InsertState::RateMismatch || st == InsertState::BufferMismatch) {
            return pipeline::NodeState::Error;
        }
        return pipeline::AudioNode::nodeState();
    }

    [[nodiscard]] std::shared_ptr<pipeline::AudioNode> clone() const override {
        const bool wasBypassed = isBypassed();
        auto node = std::make_shared<ExternalInsertNode>(m_name, m_affiliation, m_bridge);
        node->pipeline::AudioNode::setBypassed(wasBypassed);
        node->configure(m_sampleRate);
        node->copyTrimFrom(*this);
        node->delayBuffer().setDelayFrames(m_delayBuffer->delayFrames());
        return node;
    }

    /// Real-time audio processing callback.
    /// Audio Thread execution guarantees:
    /// - Zero dynamic memory allocations or deallocations
    /// - Zero blocking locks or waits
    /// - Planar double float buffers
    void maintainBypassedTransport(size_t frameCount) noexcept override {
        if (m_bridge && frameCount > 0) {
            m_bridge->maintainBypassedTransport(frameCount);
        }
        if (m_delayBuffer) {
            m_delayBuffer->resetFast();
        }
    }

    void onBypassFadeOutComplete() noexcept override {
        if (m_delayBuffer) {
            m_delayBuffer->resetFast();
        }
        if (m_bridge) {
            m_bridge->markBypassedAfterFadeOut();
        }
    }

    void process(double* left, double* right, size_t frameCount) override {
        if (!left || !right || frameCount == 0) return;

        // 1. If bypassed (and not in brief RT fade-out), pass through untouched (dry)
        //    while keeping live transport send/return rings phase-locked with silence.
        const bool forceActive = pipeline::AudioNode::isRtFadeForceActive();
        if (!forceActive && (m_bridge->isBypassed() || pipeline::AudioNode::isEffectivelyBypassed())) {
            m_bridge->maintainBypassedTransport(frameCount);
            m_delayBuffer->resetFast();
            return;
        }

        // 2. Process through External Insert Bridge (send to host / receive from host)
        m_bridge->process(left, right, frameCount, forceActive);

        // 3. Apply Plugin Delay Compensation (PDC) alignment if configured
        const int64_t sharedDelay = m_bridge->delayCompensationFrames();
        if (sharedDelay >= 0 && m_delayBuffer->delayFrames() != static_cast<size_t>(sharedDelay)) {
            m_delayBuffer->setDelayFrames(static_cast<size_t>(sharedDelay));
        }
        m_delayBuffer->process(left, right, frameCount);
    }

private:
    std::shared_ptr<ExternalInsertBridge> m_bridge;
    std::unique_ptr<DelayCompensationBuffer> m_delayBuffer;
};

} // namespace desk32::engine::insert


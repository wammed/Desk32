#pragma once

#include "ExternalInsertBridge.hpp"
#include "engine/buffer/PcmRingBuffer.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace desk32::engine::insert {

/// Shared lock-free ring-buffered transport base & deterministic simulation harness
/// for live graph External Insert transports (PipeWireInsertTransport & JackInsertTransport).
class BufferedInsertTransport : public IExternalInsertTransport {
public:
    static constexpr size_t RING_CAPACITY_FRAMES = 32768;

    BufferedInsertTransport()
        : m_simDelayL(RING_CAPACITY_FRAMES, 0.0)
        , m_simDelayR(RING_CAPACITY_FRAMES, 0.0)
    {}

    ~BufferedInsertTransport() override = default;

    [[nodiscard]] bool isConnected() const noexcept override {
        return m_connected.load(std::memory_order_acquire);
    }

    bool exchangeBlock(double* inOutLeft, double* inOutRight, size_t frames) noexcept override {
        if (!inOutLeft || !inOutRight || frames == 0 || !m_connected.load(std::memory_order_acquire)) {
            return false;
        }

        if (m_simulationMode.load(std::memory_order_acquire)) {
            const size_t delay = static_cast<size_t>(m_simLatencyFrames.load(std::memory_order_acquire));
            const size_t cap = m_simDelayL.size();
            const size_t mask = cap - 1;
            for (size_t i = 0; i < frames; ++i) {
                const size_t wIdx = (m_simWritePos + delay) & mask;
                m_simDelayL[wIdx] = inOutLeft[i];
                m_simDelayR[wIdx] = inOutRight[i];

                const size_t rIdx = m_simWritePos & mask;
                inOutLeft[i] = m_simDelayL[rIdx];
                inOutRight[i] = m_simDelayR[rIdx];
                m_simDelayL[rIdx] = 0.0;
                m_simDelayR[rIdx] = 0.0;
                ++m_simWritePos;
            }
            m_sendBlocksWritten.fetch_add(1, std::memory_order_relaxed);
            m_returnBlocksRead.fetch_add(1, std::memory_order_relaxed);
            return true;
        }

        if (m_returnOverflowDetected.exchange(false, std::memory_order_acq_rel)) {
            const size_t avail = m_returnRing.availableRead();
            const size_t keepTarget = std::max<size_t>(frames, m_expectedBufferSize);
            if (avail > keepTarget) {
                m_returnRing.discardConsumer(avail - keepTarget);
            }
        }

        size_t remaining = frames;
        size_t offset = 0;
        bool anyRead = false;
        bool hadWriteDrop = false;
        bool hadReadUnderrun = false;
        const uint64_t priorRetBlocks = m_returnBlocksRead.load(std::memory_order_relaxed);

        while (remaining > 0) {
            const size_t chunk = std::min(remaining, m_rtReadL.size());
            const size_t written = m_sendRing.writePlanar(inOutLeft + offset, inOutRight + offset, chunk);
            if (written < chunk) {
                hadWriteDrop = true;
            }

            const size_t read = m_returnRing.readPlanar(m_rtReadL.data(), m_rtReadR.data(), chunk);
            if (read > 0) {
                anyRead = true;
            }
            if (read < chunk) {
                hadReadUnderrun = true;
                std::fill(m_rtReadL.begin() + static_cast<std::ptrdiff_t>(read),
                          m_rtReadL.begin() + static_cast<std::ptrdiff_t>(chunk), 0.0);
                std::fill(m_rtReadR.begin() + static_cast<std::ptrdiff_t>(read),
                          m_rtReadR.begin() + static_cast<std::ptrdiff_t>(chunk), 0.0);
            }
            std::copy_n(m_rtReadL.data(), chunk, inOutLeft + offset);
            std::copy_n(m_rtReadR.data(), chunk, inOutRight + offset);
            offset += chunk;
            remaining -= chunk;
        }
        if (hadWriteDrop) {
            m_xrunOrUnderruns.fetch_add(1, std::memory_order_relaxed);
        }
        m_sendBlocksWritten.fetch_add(1, std::memory_order_relaxed);
        if (hadReadUnderrun && priorRetBlocks > 4) {
            m_xrunOrUnderruns.fetch_add(1, std::memory_order_relaxed);
        }
        m_returnBlocksRead.fetch_add(1, std::memory_order_relaxed);
        return anyRead;
    }

    bool exchangeSilence(size_t frames) noexcept override {
        if (frames == 0 || !m_connected.load(std::memory_order_acquire)) {
            return false;
        }

        if (m_simulationMode.load(std::memory_order_acquire)) {
            const size_t delay = static_cast<size_t>(m_simLatencyFrames.load(std::memory_order_acquire));
            const size_t cap = m_simDelayL.size();
            const size_t mask = cap - 1;
            for (size_t i = 0; i < frames; ++i) {
                const size_t wIdx = (m_simWritePos + delay) & mask;
                m_simDelayL[wIdx] = 0.0;
                m_simDelayR[wIdx] = 0.0;

                const size_t rIdx = m_simWritePos & mask;
                m_simDelayL[rIdx] = 0.0;
                m_simDelayR[rIdx] = 0.0;
                ++m_simWritePos;
            }
            m_sendBlocksWritten.fetch_add(1, std::memory_order_relaxed);
            m_returnBlocksRead.fetch_add(1, std::memory_order_relaxed);
            return true;
        }

        if (m_returnOverflowDetected.exchange(false, std::memory_order_acq_rel)) {
            const size_t avail = m_returnRing.availableRead();
            const size_t keepTarget = std::max<size_t>(frames, m_expectedBufferSize);
            if (avail > keepTarget) {
                m_returnRing.discardConsumer(avail - keepTarget);
            }
        }

        size_t remaining = frames;
        bool anyRead = false;
        bool hadWriteDrop = false;
        bool hadReadUnderrun = false;
        const uint64_t priorRetBlocks = m_returnBlocksRead.load(std::memory_order_relaxed);

        while (remaining > 0) {
            const size_t chunk = std::min(remaining, kZeroChunk.size());
            const size_t written = m_sendRing.writePlanar(kZeroChunk.data(), kZeroChunk.data(), chunk);
            if (written < chunk) {
                hadWriteDrop = true;
            }

            const size_t discarded = m_returnRing.discardConsumer(chunk);
            if (discarded > 0) {
                anyRead = true;
            }
            if (discarded < chunk) {
                hadReadUnderrun = true;
            }
            remaining -= chunk;
        }
        if (hadWriteDrop) {
            m_xrunOrUnderruns.fetch_add(1, std::memory_order_relaxed);
        }
        m_sendBlocksWritten.fetch_add(1, std::memory_order_relaxed);
        if (hadReadUnderrun && priorRetBlocks > 4) {
            m_xrunOrUnderruns.fetch_add(1, std::memory_order_relaxed);
        }
        m_returnBlocksRead.fetch_add(1, std::memory_order_relaxed);
        return anyRead;
    }

    [[nodiscard]] bool hasRateMismatch() const noexcept override {
        return m_rateMismatch.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool hasBufferMismatch() const noexcept override {
        return m_bufferMismatch.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool consumeGraphDisconnectEvent() noexcept override {
        return m_graphDisconnected.exchange(false, std::memory_order_acq_rel);
    }

    [[nodiscard]] InsertTransportDiagnostics diagnostics() const override {
        InsertTransportDiagnostics d;
        d.connected = m_connected.load(std::memory_order_acquire);
        d.simulationMode = m_simulationMode.load(std::memory_order_acquire);
        d.sendNodeId = m_sendNodeId.load(std::memory_order_acquire);
        d.returnNodeId = m_returnNodeId.load(std::memory_order_acquire);
        d.resolvedTargetPorts = m_resolvedTargetPorts.load(std::memory_order_acquire);
        d.activeLinksCreated = m_activeLinksCreated.load(std::memory_order_acquire);
        d.sendBlocksWritten = m_sendBlocksWritten.load(std::memory_order_relaxed);
        d.returnBlocksRead = m_returnBlocksRead.load(std::memory_order_relaxed);
        d.transportReturnCallbacks = m_transportReturnCallbacks.load(std::memory_order_relaxed);
        d.xrunOrUnderruns = m_xrunOrUnderruns.load(std::memory_order_relaxed);
        d.returnRingOverflowCount = m_returnRingOverflowCount.load(std::memory_order_relaxed);
        d.returnRingBufferedFrames = static_cast<uint32_t>(m_returnRing.availableRead());
        d.returnRingCapacityFrames = static_cast<uint32_t>(m_returnRing.capacity());
        d.negotiatedSendRate = m_negotiatedSendRate.load(std::memory_order_acquire);
        d.negotiatedReturnRate = m_negotiatedReturnRate.load(std::memory_order_acquire);
        d.negotiatedQuantum = m_negotiatedQuantum.load(std::memory_order_acquire);
        d.rateMismatchDetected = m_rateMismatch.load(std::memory_order_acquire);
        d.bufferMismatchDetected = m_bufferMismatch.load(std::memory_order_acquire);
        d.graphDisconnected = m_graphDisconnected.load(std::memory_order_acquire);
        std::lock_guard<std::mutex> lock(m_stateMutex);
        d.errorDetail = m_errorDetail;
        return d;
    }

    // Headless / CI Simulation & Event Injection Hooks
    void setSimulationMode(bool enabled) noexcept {
        m_simulationMode.store(enabled, std::memory_order_release);
    }
    void setSimulationLoopbackLatencyFrames(uint32_t frames) noexcept {
        m_simLatencyFrames.store(
            std::min<uint32_t>(frames, static_cast<uint32_t>(RING_CAPACITY_FRAMES / 2)),
            std::memory_order_release);
    }
    void simulateGraphNodeRemoved() noexcept {
        m_graphDisconnected.store(true, std::memory_order_release);
        m_connected.store(false, std::memory_order_release);
        std::lock_guard<std::mutex> lock(m_stateMutex);
        m_errorDetail = "Simulated graph disconnect for external insert node";
    }
    void simulateRateMismatch(uint32_t actualRate) noexcept {
        m_negotiatedSendRate.store(actualRate, std::memory_order_release);
        m_rateMismatch.store(true, std::memory_order_release);
        std::lock_guard<std::mutex> lock(m_stateMutex);
        m_errorDetail = "External insert stream rate mismatch (" + std::to_string(actualRate) + " Hz)";
    }
    void simulateBufferMismatch(uint32_t actualQuantum) noexcept {
        m_negotiatedQuantum.store(actualQuantum, std::memory_order_release);
        m_bufferMismatch.store(true, std::memory_order_release);
        std::lock_guard<std::mutex> lock(m_stateMutex);
        m_errorDetail = "External insert stream quantum mismatch (" + std::to_string(actualQuantum) + " frames)";
    }

protected:
    void resetCommonTransportState(const ExternalPortInfo& target,
                                   double engineSampleRate,
                                   size_t engineBufferSize)
    {
        {
            std::lock_guard<std::mutex> lock(m_stateMutex);
            m_targetConfig = target;
            m_expectedSampleRate = engineSampleRate > 0.0 ? engineSampleRate : 48000.0;
            m_expectedBufferSize = engineBufferSize > 0 ? engineBufferSize : 256;
            m_errorDetail.clear();
        }
        m_sendRing.fullReset();
        m_returnRing.fullReset();
        m_returnOverflowDetected.store(false, std::memory_order_release);
        std::fill(m_simDelayL.begin(), m_simDelayL.end(), 0.0);
        std::fill(m_simDelayR.begin(), m_simDelayR.end(), 0.0);
        m_simWritePos = 0;

        m_rateMismatch.store(false, std::memory_order_release);
        m_bufferMismatch.store(false, std::memory_order_release);
        m_graphDisconnected.store(false, std::memory_order_release);
        m_resolvedTargetPorts.store(0, std::memory_order_release);
        m_activeLinksCreated.store(0, std::memory_order_release);
        m_sendBlocksWritten.store(0, std::memory_order_release);
        m_returnBlocksRead.store(0, std::memory_order_release);
        m_transportReturnCallbacks.store(0, std::memory_order_release);
        m_xrunOrUnderruns.store(0, std::memory_order_release);
        m_returnRingOverflowCount.store(0, std::memory_order_release);
        m_negotiatedSendRate.store(0, std::memory_order_release);
        m_negotiatedReturnRate.store(0, std::memory_order_release);
        m_negotiatedQuantum.store(0, std::memory_order_release);
        m_sendNodeId.store(0, std::memory_order_release);
        m_returnNodeId.store(0, std::memory_order_release);
    }

    /// PRODUCER (PipeWire / JACK RT Thread) ONLY: Write returned audio frames into m_returnRing.
    /// Records an overflow flag if the consumer fell behind so the consumer can safely discard
    /// stale backlog on its next block without violating SPSC memory-safety guarantees.
    size_t writeReturnBlockFromTransport(const double* left, const double* right, size_t frames) noexcept {
        if (!left || !right || frames == 0) {
            return 0;
        }
        m_transportReturnCallbacks.fetch_add(1, std::memory_order_relaxed);
        const size_t written = m_returnRing.writePlanar(left, right, frames);
        if (written < frames) {
            m_returnOverflowDetected.store(true, std::memory_order_release);
            m_returnRingOverflowCount.fetch_add(1, std::memory_order_relaxed);
            m_xrunOrUnderruns.fetch_add(1, std::memory_order_relaxed);
        }
        return written;
    }

    bool completeSimulationConnect() noexcept {
        m_resolvedTargetPorts.store(4, std::memory_order_release);
        m_activeLinksCreated.store(4, std::memory_order_release);
        m_negotiatedSendRate.store(static_cast<uint32_t>(m_expectedSampleRate), std::memory_order_release);
        m_negotiatedReturnRate.store(static_cast<uint32_t>(m_expectedSampleRate), std::memory_order_release);
        m_negotiatedQuantum.store(static_cast<uint32_t>(m_expectedBufferSize), std::memory_order_release);
        m_connected.store(true, std::memory_order_release);
        return true;
    }

    mutable std::mutex m_stateMutex;
    ExternalPortInfo m_targetConfig;
    double m_expectedSampleRate = 48000.0;
    size_t m_expectedBufferSize = 256;
    std::string m_errorDetail;

    std::atomic<bool> m_simulationMode{false};
    std::atomic<uint32_t> m_simLatencyFrames{0};
    std::atomic<bool> m_connected{false};
    std::atomic<bool> m_rateMismatch{false};
    std::atomic<bool> m_bufferMismatch{false};
    std::atomic<bool> m_graphDisconnected{false};
    std::atomic<uint32_t> m_resolvedTargetPorts{0};
    std::atomic<uint32_t> m_activeLinksCreated{0};
    std::atomic<uint64_t> m_sendBlocksWritten{0};
    std::atomic<uint64_t> m_returnBlocksRead{0};
    std::atomic<uint64_t> m_transportReturnCallbacks{0};
    std::atomic<uint64_t> m_xrunOrUnderruns{0};
    std::atomic<uint64_t> m_returnRingOverflowCount{0};
    std::atomic<uint32_t> m_negotiatedSendRate{0};
    std::atomic<uint32_t> m_negotiatedReturnRate{0};
    std::atomic<uint32_t> m_negotiatedQuantum{0};
    std::atomic<uint32_t> m_sendNodeId{0};
    std::atomic<uint32_t> m_returnNodeId{0};
    std::atomic<bool> m_returnOverflowDetected{false};

    inline static constexpr std::array<double, 8192> kZeroChunk{};
    buffer::PcmRingBuffer m_sendRing{RING_CAPACITY_FRAMES};
    buffer::PcmRingBuffer m_returnRing{RING_CAPACITY_FRAMES};
    std::array<double, 8192> m_rtReadL{};
    std::array<double, 8192> m_rtReadR{};
    std::array<double, 8192> m_pwSendTmpL{};
    std::array<double, 8192> m_pwSendTmpR{};
    std::array<double, 8192> m_pwRetTmpL{};
    std::array<double, 8192> m_pwRetTmpR{};

    std::vector<double> m_simDelayL;
    std::vector<double> m_simDelayR;
    size_t m_simWritePos = 0;
};

} // namespace desk32::engine::insert

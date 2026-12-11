#pragma once

#include <cstdint>
#include <deque>
#include <mutex>
#include <vector>

namespace ir {

struct EncodedPacket {
    std::vector<uint8_t> data;
    int64_t pts100ns = 0;      // Monotonic QPC timestamp in 100ns units
    int64_t duration100ns = 0; // Frame/packet duration in 100ns units
    bool isKeyframe = false;
};

struct RingBufferStats {
    size_t packetCount = 0;
    size_t totalBytes = 0;
    double durationSec = 0.0;
};

// Thread-safe compressed packet ring buffer.
// For video, pruning only drops whole GOPs starting at a keyframe while retaining >= maxDuration100ns.
// For audio, every AAC frame is an independent clean point, so pruning drops packets older than maxDuration100ns.
class PacketRingBuffer {
public:
    explicit PacketRingBuffer(bool gopAligned) : gopAligned_(gopAligned) {}

    void SetMaxDurationSec(int seconds) {
        std::lock_guard<std::mutex> lock(mu_);
        maxDuration100ns_ = static_cast<int64_t>(seconds) * 10'000'000LL;
        PruneLocked();
    }

    void Clear() {
        std::lock_guard<std::mutex> lock(mu_);
        packets_.clear();
        totalBytes_ = 0;
    }

    void Push(EncodedPacket&& pkt) {
        std::lock_guard<std::mutex> lock(mu_);
        totalBytes_ += pkt.data.size();
        packets_.push_back(std::move(pkt));
        PruneLocked();
    }

    // Snapshot video starting from the earliest keyframe covering [latest - durationSec, latest].
    // Returns startPts100ns (the keyframe timestamp) and endPts100ns via out-params.
    std::vector<EncodedPacket> SnapshotVideo(int durationSec, int64_t& outStartPts, int64_t& outEndPts) const {
        std::lock_guard<std::mutex> lock(mu_);
        outStartPts = 0;
        outEndPts = 0;
        if (packets_.empty()) return {};

        const int64_t latestPts = packets_.back().pts100ns;
        const int64_t targetStart = latestPts - static_cast<int64_t>(durationSec) * 10'000'000LL;

        // Find the last keyframe at or before targetStart; if none, find the earliest keyframe in buffer.
        size_t startIdx = packets_.size();
        for (size_t i = 0; i < packets_.size(); ++i) {
            if (packets_[i].isKeyframe) {
                if (packets_[i].pts100ns <= targetStart) {
                    startIdx = i;
                } else {
                    if (startIdx == packets_.size()) {
                        startIdx = i;
                    }
                    break;
                }
            }
        }
        if (startIdx >= packets_.size()) {
            return {};
        }

        outStartPts = packets_[startIdx].pts100ns;
        outEndPts = latestPts;

        std::vector<EncodedPacket> out;
        out.reserve(packets_.size() - startIdx);
        for (size_t i = startIdx; i < packets_.size(); ++i) {
            out.push_back(packets_[i]);
        }
        return out;
    }

    // Snapshot audio packets overlapping [startPts, endPts].
    std::vector<EncodedPacket> SnapshotRange(int64_t startPts, int64_t endPts) const {
        std::lock_guard<std::mutex> lock(mu_);
        std::vector<EncodedPacket> out;
        if (packets_.empty()) return out;

        for (const auto& p : packets_) {
            if (p.pts100ns + p.duration100ns < startPts) continue;
            if (p.pts100ns > endPts + 2'000'000LL) break; // small 200ms tail margin
            out.push_back(p);
        }
        return out;
    }

    RingBufferStats GetStats() const {
        std::lock_guard<std::mutex> lock(mu_);
        RingBufferStats s;
        s.packetCount = packets_.size();
        s.totalBytes = totalBytes_;
        if (packets_.size() >= 2) {
            int64_t span = packets_.back().pts100ns - packets_.front().pts100ns;
            if (span > 0) s.durationSec = static_cast<double>(span) / 10'000'000.0;
        }
        return s;
    }

private:
    void PruneLocked() {
        if (packets_.size() < 2 || maxDuration100ns_ <= 0) return;

        // Keep an extra margin (5s) so audio/video boundary alignment around keyframes always succeeds.
        const int64_t keepMargin = gopAligned_ ? 40'000'000LL : 60'000'000LL;
        const int64_t cutoff = packets_.back().pts100ns - (maxDuration100ns_ + keepMargin);

        if (!gopAligned_) {
            while (!packets_.empty() && packets_.front().pts100ns < cutoff) {
                totalBytes_ -= packets_.front().data.size();
                packets_.pop_front();
            }
            return;
        }

        // GOP-aligned video pruning: find the latest keyframe <= cutoff and drop everything before it.
        size_t dropCount = 0;
        for (size_t i = 1; i < packets_.size(); ++i) {
            if (packets_[i].isKeyframe && packets_[i].pts100ns <= cutoff) {
                dropCount = i;
            } else if (packets_[i].pts100ns > cutoff) {
                break;
            }
        }
        for (size_t i = 0; i < dropCount; ++i) {
            totalBytes_ -= packets_.front().data.size();
            packets_.pop_front();
        }
    }

    bool gopAligned_ = false;
    int64_t maxDuration100ns_ = 300'000'000LL;
    mutable std::mutex mu_;
    std::deque<EncodedPacket> packets_;
    size_t totalBytes_ = 0;
};

} // namespace ir

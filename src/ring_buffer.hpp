#pragma once

#include <cstdint>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <vector>

namespace ir {

// Reference-counted byte buffer for encoded audio/video packets.
// Enables O(1) zero-copy snapshots (0 MB RAM spike when saving a 60s+ replay!)
// while preserving clean value-like accessors (.data(), .size(), .empty(), .assign(), .resize()).
class PacketBytes {
public:
    PacketBytes() = default;
    explicit PacketBytes(std::shared_ptr<std::vector<uint8_t>> storage) : buf_(std::move(storage)) {}

    const uint8_t* data() const { return buf_ ? buf_->data() : nullptr; }
    size_t size() const { return buf_ ? buf_->size() : 0; }
    bool empty() const { return !buf_ || buf_->empty(); }

    void assign(const uint8_t* first, const uint8_t* last) {
        const size_t n = (last >= first) ? static_cast<size_t>(last - first) : 0;
        EnsureUnique(n);
        buf_->resize(n);
        if (n > 0) {
            memcpy(buf_->data(), first, n);
        }
    }

    void resize(size_t n, uint8_t fillVal = 0) {
        EnsureUnique(n);
        buf_->resize(n, fillVal);
    }

    // Allows PacketRingBuffer to recycle uniquely-owned backing vectors on eviction.
    std::shared_ptr<std::vector<uint8_t>> DetachIfUnique() {
        if (buf_ && buf_.use_count() == 1) {
            return std::move(buf_);
        }
        buf_.reset();
        return nullptr;
    }

private:
    void EnsureUnique(size_t reserveHint) {
        if (!buf_ || buf_.use_count() > 1) {
            auto fresh = std::make_shared<std::vector<uint8_t>>();
            if (reserveHint > 0) fresh->reserve(reserveHint);
            buf_ = std::move(fresh);
        }
    }

    std::shared_ptr<std::vector<uint8_t>> buf_;
};

struct EncodedPacket {
    PacketBytes data;
    int64_t pts100ns = 0;      // Monotonic QPC timestamp in 100ns units
    int64_t duration100ns = 0; // Frame/packet duration in 100ns units
    bool isKeyframe = false;
};

struct RingBufferStats {
    size_t packetCount = 0;
    size_t totalBytes = 0;
    double durationSec = 0.0;
};

// Thread-safe compressed packet ring buffer with steady-state buffer recycling
// and O(1) zero-copy snapshots via PacketBytes.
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
        recyclePool_.clear();
        totalBytes_ = 0;
    }

    // Acquires a recycled backing vector (if available) to avoid heap alloc/free churn
    // in steady-state continuous recording.
    PacketBytes AcquireBuffer(const uint8_t* src, size_t len) {
        std::shared_ptr<std::vector<uint8_t>> vec;
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (!recyclePool_.empty()) {
                vec = std::move(recyclePool_.back());
                recyclePool_.pop_back();
            }
        }
        if (!vec) {
            vec = std::make_shared<std::vector<uint8_t>>();
        }
        vec->resize(len);
        if (len > 0 && src) {
            memcpy(vec->data(), src, len);
        }
        return PacketBytes(std::move(vec));
    }

    void Push(EncodedPacket&& pkt) {
        std::lock_guard<std::mutex> lock(mu_);
        totalBytes_ += pkt.data.size();
        packets_.push_back(std::move(pkt));
        PruneLocked();
    }

    // Zero-copy snapshot of video starting from the earliest keyframe covering [latest - durationSec, latest].
    std::vector<EncodedPacket> SnapshotVideo(int durationSec, int64_t& outStartPts, int64_t& outEndPts) const {
        std::lock_guard<std::mutex> lock(mu_);
        outStartPts = 0;
        outEndPts = 0;
        if (packets_.empty() || durationSec <= 0) return {};

        const int64_t latestPts = packets_.back().pts100ns;
        const int64_t targetStart = latestPts - static_cast<int64_t>(durationSec) * 10'000'000LL;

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
            out.push_back(packets_[i]); // O(1) shared_ptr refcount copy!
        }
        return out;
    }

    // Zero-copy snapshot of audio packets overlapping [startPts, endPts].
    std::vector<EncodedPacket> SnapshotRange(int64_t startPts, int64_t endPts) const {
        std::lock_guard<std::mutex> lock(mu_);
        std::vector<EncodedPacket> out;
        if (packets_.empty()) return out;

        for (const auto& p : packets_) {
            if (p.pts100ns + p.duration100ns < startPts) continue;
            if (p.pts100ns > endPts + 2'000'000LL) break;
            out.push_back(p); // O(1) shared_ptr refcount copy!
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
    void RecycleFrontLocked() {
        totalBytes_ -= packets_.front().data.size();
        if (recyclePool_.size() < kMaxRecycledBuffers) {
            auto recycled = packets_.front().data.DetachIfUnique();
            if (recycled && recycled->capacity() <= kMaxRecycledBytes) {
                recycled->clear();
                recyclePool_.push_back(std::move(recycled));
            }
        }
        packets_.pop_front();
    }

    void PruneLocked() {
        if (packets_.size() < 2 || maxDuration100ns_ <= 0) return;

        // Keep an extra margin so audio/video boundary alignment around keyframes always succeeds.
        const int64_t keepMargin = gopAligned_ ? 40'000'000LL : 60'000'000LL;
        const int64_t cutoff = packets_.back().pts100ns - (maxDuration100ns_ + keepMargin);

        // O(1) fast-path: nothing expired yet.
        if (packets_.front().pts100ns > cutoff) {
            return;
        }

        if (!gopAligned_) {
            while (!packets_.empty() && packets_.front().pts100ns < cutoff) {
                RecycleFrontLocked();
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
            RecycleFrontLocked();
        }
    }

    static constexpr size_t kMaxRecycledBuffers = 16;
    static constexpr size_t kMaxRecycledBytes = 2 * 1024 * 1024;

    bool gopAligned_ = false;
    int64_t maxDuration100ns_ = 300'000'000LL;
    mutable std::mutex mu_;
    std::deque<EncodedPacket> packets_;
    std::vector<std::shared_ptr<std::vector<uint8_t>>> recyclePool_;
    size_t totalBytes_ = 0;
};

} // namespace ir

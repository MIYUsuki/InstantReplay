#pragma once

#include "common.hpp"
#include "config.hpp"
#include "ring_buffer.hpp"

#include <mfidl.h>

namespace ir {

struct ReplaySaveRequest {
    std::wstring outputPath;
    std::wstring gameName;
    int requestedDurationSec = 0;
    ComPtr<IMFMediaType> videoMediaType;
    std::vector<EncodedPacket> videoPackets;
    int64_t basePts100ns = 0;

    AudioTrackMode audioTrackMode = AudioTrackMode::MixPlusDual;
    int audioBitrateKbps = 192;

    bool hasSystemAudio = false;
    ComPtr<IMFMediaType> systemAudioMediaType;
    std::vector<EncodedPacket> systemAudioPackets;

    bool hasMicAudio = false;
    ComPtr<IMFMediaType> micAudioMediaType;
    std::vector<EncodedPacket> micAudioPackets;
};

struct ReplaySaveResult {
    bool success = false;
    std::wstring outputPath;
    std::wstring gameName;
    int requestedDurationSec = 0;
    std::wstring errorMessage;
    uint64_t fileSizeBytes = 0;
    double videoDurationSec = 0.0;
    double saveElapsedMs = 0.0;
    int audioTrackCount = 0;
};

// Muxes pre-compressed video + up to 2 independent AAC audio tracks into an MP4 file
// with zero re-encoding using Windows Media Foundation IMFSinkWriter.
ReplaySaveResult SaveReplayToMp4(const ReplaySaveRequest& req);

} // namespace ir

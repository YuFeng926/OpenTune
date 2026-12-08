#pragma once

#include "../Utils/Note.h"

#include <juce_core/juce_core.h>

#include <cstdint>
#include <vector>

namespace OpenTune {

enum class ReferenceFeatureStatus : uint8_t {
    NotRequested = 0,
    Extracting = 1,
    Ready = 2,
    Failed = 3
};

enum class ReferenceFeatureProducer : uint8_t {
    Unknown = 0,
    StandardAuto = 1
};

/// 当前词汇内已知的 producer 值。退役/未知取值一律不在词汇内。
inline bool isKnownReferenceFeatureProducer(int value) noexcept {
    return value == static_cast<int>(ReferenceFeatureProducer::Unknown)
        || value == static_cast<int>(ReferenceFeatureProducer::StandardAuto);
}

enum class ReferenceTimingAnchorKind : uint8_t {
    Onset = 0,
    PitchTransition = 1
};

struct ReferencePitchFeatures {
    std::vector<Note> notes;

    void clear()
    {
        notes.clear();
    }
};

struct ReferenceTimingAnchor {
    uint64_t anchorId{0};
    double sourceSeconds{0.0};
    float strength{0.0f};
    ReferenceTimingAnchorKind kind{ReferenceTimingAnchorKind::Onset};
    float confidence{0.0f};
};

struct ReferenceTimingFeatures {
    std::vector<ReferenceTimingAnchor> anchors;

    void clear()
    {
        anchors.clear();
    }
};

struct ReferenceFeatureSet {
    int analysisRevision{0};
    ReferenceFeatureStatus status{ReferenceFeatureStatus::NotRequested};
    ReferenceFeatureProducer producer{ReferenceFeatureProducer::Unknown};
    ReferencePitchFeatures pitch;
    ReferenceTimingFeatures timing;
    int64_t inputFingerprint{0};
    double sourceDurationSeconds{0.0};
    juce::String errorMessage;

    void reset()
    {
        analysisRevision = 0;
        status = ReferenceFeatureStatus::NotRequested;
        producer = ReferenceFeatureProducer::Unknown;
        pitch.clear();
        timing.clear();
        inputFingerprint = 0;
        sourceDurationSeconds = 0.0;
        errorMessage.clear();
    }

    bool isReady() const noexcept
    {
        return status == ReferenceFeatureStatus::Ready;
    }

    bool hasTimingAnchors(size_t minimumCount = 1) const noexcept
    {
        return timing.anchors.size() >= minimumCount;
    }
};

} // namespace OpenTune

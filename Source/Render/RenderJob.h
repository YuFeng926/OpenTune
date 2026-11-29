#pragma once

#include "../Content/ContentKey.h"
#include "../Content/EditableContentSnapshot.h"
#include "../Inference/RenderCache.h"
#include <juce_audio_basics/juce_audio_basics.h>
#include <memory>
#include <vector>
#include <cstdint>

namespace OpenTune {

struct RenderJob
{
    enum class Kind : uint8_t {
        Stage1Render,
        Stage2Rebuild
    };

    Kind kind{Kind::Stage1Render};
    ContentKey contentKey;

    // 渲染输入的不可变 owner 快照：notes/timeGrid/volumeEnvelope/revision 的唯一来源。
    std::shared_ptr<const EditableContentSnapshot> contentSnapshot;

    std::shared_ptr<RenderCache> renderCache;
    std::shared_ptr<const juce::AudioBuffer<float>> audioBuffer;
    double audioSampleRate{0.0};

    int64_t startSample{0};
    int64_t endSampleExclusive{0};

    // Stage1 queue identity. The RenderCache owns the current revision; this
    // field only identifies which pending chunk the worker is allowed to claim.
    int64_t queuedChunkStartSample{-1};

    // Snapshot-wide identity for application failure deduplication.
    uint64_t contentRevision{0};
    uint64_t targetRevision{0};

    // 领取瞬间的 lane 代际：撤租后到达的旧 job 不能用撤租后的新代际冒充合法发布。
    uint64_t leaseEpochAtClaim{0};

};

} // namespace OpenTune

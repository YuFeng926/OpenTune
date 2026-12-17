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

    // Stage1 queue identity: startSample 唯一标识 job 对应的 pending chunk，
    // revision 由 RenderCache 拥有。
    int64_t startSample{0};
    int64_t endSampleExclusive{0};

    // Snapshot-wide identity for application failure deduplication.
    uint64_t contentRevision{0};
    uint64_t targetRevision{0};

    // 入队瞬间的渲染参数快照。路由只能读这里：worker 线程不持有偏好对象，
    // 也不得在渲染中回读全局开关，否则同一批 job 会按后到的偏好改路由。
    bool lightPitchEnabled{true};

    // 领取瞬间的 lane 代际：撤租后到达的旧 job 不能用撤租后的新代际冒充合法发布。
    uint64_t leaseEpochAtClaim{0};

    // 同一 Stage1 内容快照的多个块共享。仅该队列的单个 worker 在首次
    // Vocoder 渲染时填入完整结果，之后只读，随最后一个 job 一起释放。
    struct VocoderF0
    {
        std::vector<float> preFill;
        std::vector<float> filled;
    };
    std::shared_ptr<VocoderF0> vocoderF0;
};

} // namespace OpenTune

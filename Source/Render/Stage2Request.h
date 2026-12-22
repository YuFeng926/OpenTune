#pragma once

#include "../Content/ContentKey.h"
#include "../Content/EditableContentSnapshot.h"
#include "PlaybackReadSource.h"
#include <juce_audio_basics/juce_audio_basics.h>
#include <cstdint>
#include <memory>
#include <optional>

namespace OpenTune {

/**
 * Immutable inputs carried by one Stage2 time-stretch rebuild request.
 */
struct Stage2Request
{
    ContentKey contentKey;
    std::shared_ptr<const EditableContentSnapshot> contentSnapshot;
    std::shared_ptr<const juce::AudioBuffer<float>> audioBuffer;
    double audioSampleRate{0.0};
};

/**
 * Freshness identity of a Stage2 request. Version fields come only from
 * contentSnapshot; RenderJob::contentRevision never participates.
 */
struct Stage2RequestIdentity
{
    ContentKey contentKey;
    uint64_t contentRevision{0};
    uint64_t timeGridRevision{0};
    uint64_t audioRevision{0};
    const juce::AudioBuffer<float>* canonicalBuffer{nullptr};
    double audioSampleRate{0.0};

    bool operator==(const Stage2RequestIdentity& other) const noexcept
    {
        return contentKey == other.contentKey
            && contentRevision == other.contentRevision
            && timeGridRevision == other.timeGridRevision
            && audioRevision == other.audioRevision
            && canonicalBuffer == other.canonicalBuffer
            && audioSampleRate == other.audioSampleRate;
    }
};

namespace Stage2RequestDetail
{
inline std::optional<Stage2Request> validateAndMake(
    ContentKey key,
    std::shared_ptr<const EditableContentSnapshot> contentSnapshot,
    std::shared_ptr<const juce::AudioBuffer<float>> audioBuffer,
    double audioSampleRate)
{
    if (!key.isValid()
        || contentSnapshot == nullptr
        || contentSnapshot->timeGrid == nullptr
        || contentSnapshot->timeGrid->empty()
        || audioBuffer == nullptr
        || audioBuffer->getNumChannels() <= 0
        || audioBuffer->getNumSamples() <= 0
        || !(audioSampleRate > 0.0))
        return std::nullopt;
    Stage2Request request;
    request.contentKey = key;
    request.contentSnapshot = std::move(contentSnapshot);
    request.audioBuffer = std::move(audioBuffer);
    request.audioSampleRate = audioSampleRate;
    return request;
}
} // namespace Stage2RequestDetail

// 唯一 Stage2 输入校验与组装入口；source 可以是已发布播放源或待复核请求。
inline std::optional<Stage2Request> makeStage2Request(ContentKey key,
                                                      const PlaybackReadSource& source)
{
    return Stage2RequestDetail::validateAndMake(
        key, source.contentSnapshot, source.canonicalBuffer, source.canonicalSampleRate);
}

inline std::optional<Stage2Request> makeStage2Request(ContentKey key,
                                                      const Stage2Request& source)
{
    return Stage2RequestDetail::validateAndMake(
        key, source.contentSnapshot, source.audioBuffer, source.audioSampleRate);
}

inline Stage2RequestIdentity stage2RequestIdentity(const Stage2Request& request)
{
    Stage2RequestIdentity identity;
    identity.contentKey = request.contentKey;
    if (request.contentSnapshot != nullptr)
    {
        identity.contentRevision = request.contentSnapshot->contentRevision;
        identity.timeGridRevision = request.contentSnapshot->timeGridRevision;
        identity.audioRevision = request.contentSnapshot->audioRevision;
    }
    identity.canonicalBuffer = request.audioBuffer.get();
    identity.audioSampleRate = request.audioSampleRate;
    return identity;
}

inline bool sameStage2Request(const Stage2Request& a, const Stage2Request& b)
{
    return stage2RequestIdentity(a) == stage2RequestIdentity(b);
}

} // namespace OpenTune

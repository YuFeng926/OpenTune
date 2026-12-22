#include "OpenTuneEditorRenderer.h"

namespace OpenTune {

OpenTuneEditorRenderer::OpenTuneEditorRenderer(
    ARA::PlugIn::DocumentController* araDc,
    OpenTuneDocumentController& document,
    NotePitchAudition& audition)
    : juce::ARAEditorRenderer(araDc), document_(document), audition_(audition)
{
}

OpenTuneEditorRenderer::~OpenTuneEditorRenderer()
{
    releaseResources();
}

void OpenTuneEditorRenderer::prepareToPlay(double sampleRate, int, int,
                                          juce::AudioProcessor::ProcessingPrecision,
                                          AlwaysNonRealtime)
{
    audition_.updatePreparedSampleRate(auditionGrant_, preparedSampleRate_, sampleRate);
}

void OpenTuneEditorRenderer::releaseResources()
{
    audition_.updatePreparedSampleRate(auditionGrant_, preparedSampleRate_, 0.0);
}

bool OpenTuneEditorRenderer::processBlock(juce::AudioBuffer<float>& buffer,
                                          juce::AudioProcessor::Realtime realtime,
                                          const juce::AudioPlayHead::PositionInfo& positionInfo) noexcept
{
    if (realtime == juce::AudioProcessor::Realtime::yes)
    {
        const double rate = preparedSampleRate_.load(std::memory_order_acquire);
        if (rate > 0.0)
        {
            const auto grant = auditionGrant_.load(std::memory_order_acquire);
            audition_.mixForGrant(grant, buffer, buffer.getNumSamples(), rate, positionInfo.getIsPlaying());
        }
    }
    return true;
}

void OpenTuneEditorRenderer::didRemovePlaybackRegion(ARA::PlugIn::PlaybackRegion* playbackRegion) noexcept
{
    // 该 region 已从本 renderer 摘除：只有它自身是活动试听目标时才需要核验。
    // ARA 回调给 SDK 基类指针；本插件创建的所有 PlaybackRegion 都是 JUCE wrapper。
    document_.revokeAuditionIfOwnerLostTarget(static_cast<juce::ARAPlaybackRegion*>(playbackRegion));
}

void OpenTuneEditorRenderer::didRemoveRegionSequence(ARA::PlugIn::RegionSequence*) noexcept
{
    // 整条 sequence 摘除，事件无法限定 region：核验活动目标是否仍有归属。
    document_.revokeAuditionIfOwnerLostTarget(nullptr);
}

} // namespace OpenTune

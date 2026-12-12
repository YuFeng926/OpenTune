#include "OpenTuneEditorRenderer.h"

namespace OpenTune {

OpenTuneEditorRenderer::OpenTuneEditorRenderer(
    ARA::PlugIn::DocumentController* araDc,
    OpenTuneDocumentController& document,
    OpenTuneDocumentController::AuditionSuppressionSlot& suppressionSlot)
    : juce::ARAEditorRenderer(araDc), document_(document), suppressionSlot_(suppressionSlot),
      notePitchAudition_(&suppressionSlot_.regions)
{
}

OpenTuneEditorRenderer::~OpenTuneEditorRenderer()
{
    releaseResources();
    document_.editorRendererDestroyed(*this);
}

void OpenTuneEditorRenderer::prepareToPlay(double sampleRate, int, int,
                                          juce::AudioProcessor::ProcessingPrecision,
                                          AlwaysNonRealtime)
{
    preparedSampleRate_.store(sampleRate, std::memory_order_release);
}

void OpenTuneEditorRenderer::releaseResources()
{
    preparedSampleRate_.store(0.0, std::memory_order_release);
    notePitchAudition_.resetAudioState();
}

bool OpenTuneEditorRenderer::processBlock(juce::AudioBuffer<float>& buffer,
                                          juce::AudioProcessor::Realtime realtime,
                                          const juce::AudioPlayHead::PositionInfo&) noexcept
{
    const double rate = preparedSampleRate_.load(std::memory_order_acquire);
    if (realtime == juce::AudioProcessor::Realtime::yes && rate > 0.0)
        notePitchAudition_.mixIntoBuffer(buffer, buffer.getNumSamples(), rate);
    return true;
}

void OpenTuneEditorRenderer::removeAuditionRegion(juce::ARAPlaybackRegion* region) noexcept
{
    notePitchAudition_.cancelTargetRegion(region);
}

void OpenTuneEditorRenderer::didRemovePlaybackRegion(ARA::PlugIn::PlaybackRegion* region) noexcept
{
    removeAuditionRegion(static_cast<juce::ARAPlaybackRegion*>(region));
}

void OpenTuneEditorRenderer::didRemoveRegionSequence(ARA::PlugIn::RegionSequence* sequence) noexcept
{
    for (auto* region : sequence->getPlaybackRegions<juce::ARAPlaybackRegion>())
        removeAuditionRegion(region);
}

} // namespace OpenTune

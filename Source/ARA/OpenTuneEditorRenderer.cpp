#include "OpenTuneEditorRenderer.h"
#include "../Utils/NoteAudition.h"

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
            if (auto* keyboard = keyboardAudition_.load(std::memory_order_acquire))
                keyboard->mixIntoBuffer(buffer, buffer.getNumSamples(), rate);
        }
    }
    return true;
}

void OpenTuneEditorRenderer::didRemovePlaybackRegion(ARA::PlugIn::PlaybackRegion*) noexcept
{
    document_.verifyActiveAuditionOwnership();
}

void OpenTuneEditorRenderer::didRemoveRegionSequence(ARA::PlugIn::RegionSequence*) noexcept
{
    document_.verifyActiveAuditionOwnership();
}

} // namespace OpenTune

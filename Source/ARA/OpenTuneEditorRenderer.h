#pragma once

#include "OpenTuneDocumentController.h"

namespace OpenTune {

class OpenTuneEditorRenderer final : public juce::ARAEditorRenderer
{
public:
    OpenTuneEditorRenderer(ARA::PlugIn::DocumentController* araDc,
                           OpenTuneDocumentController& document,
                           OpenTuneDocumentController::AuditionSuppressionSlot& suppressionSlot);
    ~OpenTuneEditorRenderer() override;

    void prepareToPlay(double sampleRate, int, int, juce::AudioProcessor::ProcessingPrecision,
                       AlwaysNonRealtime) override;
    void releaseResources() override;
    bool processBlock(juce::AudioBuffer<float>& buffer, juce::AudioProcessor::Realtime realtime,
                      const juce::AudioPlayHead::PositionInfo&) noexcept override;

private:
    friend class OpenTuneDocumentController;
    friend struct AuditionRealtimeTestAccess;

    void didRemovePlaybackRegion(ARA::PlugIn::PlaybackRegion*) noexcept override;
    void didRemoveRegionSequence(ARA::PlugIn::RegionSequence*) noexcept override;
    void removeAuditionRegion(juce::ARAPlaybackRegion* region) noexcept;

    OpenTuneDocumentController& document_;
    OpenTuneDocumentController::AuditionSuppressionSlot& suppressionSlot_;
    std::atomic<double> preparedSampleRate_{0.0};
    NotePitchAudition notePitchAudition_;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(OpenTuneEditorRenderer)
};

} // namespace OpenTune

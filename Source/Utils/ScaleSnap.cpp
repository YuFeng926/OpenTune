#include "ScaleSnap.h"
#include "PitchUtils.h"

#include <cmath>

namespace OpenTune {

float ScaleSnapConfig::snapMidi(float midiNote) const noexcept
{
    if (mode == ScaleMode::Chromatic) return midiNote;

    int count = 0;
    const int* tones = semitones(mode, count);

    float pc = std::fmod(midiNote - static_cast<float>(root), 12.0f);
    if (pc < 0.0f) pc += 12.0f;

    float bestDiff = 999.0f;
    int   bestTone = 0;
    for (int i = 0; i < count; ++i) {
        float diff = pc - static_cast<float>(tones[i]);
        if (diff >  6.0f) diff -= 12.0f;
        if (diff < -6.0f) diff += 12.0f;
        if (std::abs(diff) < bestDiff) {
            bestDiff = std::abs(diff);
            bestTone = tones[i];
        }
    }

    float adj = static_cast<float>(bestTone) - pc;
    if (adj >  6.0f) adj -= 12.0f;
    if (adj < -6.0f) adj += 12.0f;

    return midiNote + adj;
}

float ScaleSnapConfig::quantizeMidiToActiveScale(float midiNote) const noexcept
{
    if (mode == ScaleMode::Chromatic) return std::round(midiNote);
    return std::round(snapMidi(midiNote));
}

void ScaleSnapConfig::applyToNotes(std::vector<Note>& notes, float tuningHz) const
{
    for (auto& note : notes) {
        const float midi = PitchUtils::freqToMidi(note.originalPitch, tuningHz);
        const float snapped = quantizeMidiToActiveScale(midi);
        note.pitch = PitchUtils::midiToFreq(snapped, tuningHz);
    }
}

} // namespace OpenTune

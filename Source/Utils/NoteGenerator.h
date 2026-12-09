#pragma once

/**
 * NoteGenerator - F0-based note segmentation generator.
 *
 * Generates a note sequence from an F0 curve via:
 * - Pitch-transition thresholding (cents) for segmentation
 * - Unvoiced-gap bridging
 *
 * Generated notes carry continuous detected F0 in both `originalPitch` and
 * `pitch`; scale quantization is handled separately by `ScaleSnapConfig`.
 */

#include <vector>

#include "Note.h"
#include "NoteGeneratorTypes.h"

namespace OpenTune {

class PitchCurveSnapshot;

struct NoteGeneratorInput {
    const float* f0 = nullptr;
    int f0Count = 0;
    int startFrame = 0;
    int endFrameExclusive = 0;
    int hopSize = 0;
    double f0SampleRate = 0.0;
    // F0 帧 0 的来源时间：切片保留的子帧相位，音符端点必须带原点。
    double originSeconds = 0.0;
};

NoteGeneratorInput makeNoteGeneratorInput(
    const PitchCurveSnapshot& curve,
    int startFrame,
    int endFrameExclusive);

class NoteGenerator {
public:
    static std::vector<Note> generate(
        const NoteGeneratorInput&  input,
        const NoteGeneratorParams& params = {});

private:
    static void commitNote(
        std::vector<Note>&  out,
        Note&               current,
        std::vector<float>& pitches,
        double              frameSpanSeconds,
        double              endTime,
        double              minNoteDuration,
        double              tailExtendDuration);

    static double tailExtendSeconds(double tailExtendMs);
};

} // namespace OpenTune

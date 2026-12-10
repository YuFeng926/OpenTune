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

class NoteGenerator {
public:
    static std::vector<Note> generate(
        const PitchCurveSnapshot&  curve,
        int                        startFrame,
        int                        endFrameExclusive,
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

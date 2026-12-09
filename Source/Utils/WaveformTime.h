#pragma once

#include <cmath>

#include "TimeCoordinate.h"

namespace OpenTune {

// Peaks are buckets of raw audio samples. Source time is seconds on that
// same sample clock. A fixed 44100 Hz clock walks away from notes whenever
// the file was recorded at another rate: both start together and the gap
// grows in proportion to time.
inline double waveformSecondsPerPeak(int samplesPerPeak, double sampleRate) noexcept
{
    const double rate = sampleRate > 0.0 ? sampleRate : TimeCoordinate::kRenderSampleRate;
    if (samplesPerPeak <= 0 || !std::isfinite(rate))
        return 0.0;
    return TimeCoordinate::secondsPerFrameFor(samplesPerPeak, rate);
}

} // namespace OpenTune

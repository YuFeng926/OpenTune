#include "PhaseVocoderPitchShifter.h"

#include <juce_dsp/juce_dsp.h>

#include "../Utils/TimeCoordinate.h"

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cmath>
#include <complex>
#include <cstdint>
#include <vector>

namespace OpenTune {

// A signed Lanczos tap scales the complex phasor: a negative tap subtracts
// its contribution from the synthesis bin.
namespace PhaseVocoderDetail {

std::complex<float> scaledBinPhasor(float magnitude, double weight, double phase)
{
    return std::polar(magnitude, (float) phase) * (float) weight;
}

} // namespace PhaseVocoderDetail

namespace {

constexpr double kTwoPi = 6.283185307179586476925286766559;

double wrapPhase(double phase)
{
    return std::remainder(phase, kTwoPi);
}

int64_t floorDiv(int64_t value, int64_t divisor)
{
    int64_t quotient = value / divisor;
    if (value % divisor < 0)
        --quotient;
    return quotient;
}

int64_t ceilDiv(int64_t value, int64_t divisor)
{
    return -floorDiv(-value, divisor);
}

struct PeakState
{
    int bin = 0;
    double synthesisPhase = 0.0;
};

} // namespace

PhaseVocoderPitchShifter::PhaseVocoderPitchShifter(double sampleRate)
    : sampleRate_(sampleRate)
{
    assert(sampleRate_ > 0.0);
}

std::vector<float> PhaseVocoderPitchShifter::render(
    const float* source, int sourceSampleCount,
    int outputStartSample, int outputSampleCount,
    const float* originalF0, const float* correctedF0,
    int numF0Frames, double f0SecondsPerFrame, double f0OriginSeconds,
    const std::atomic<bool>* stopRequested) const
{
    assert(sampleRate_ > 0.0);
    assert(sourceSampleCount >= 0);
    assert(source != nullptr || sourceSampleCount == 0);
    assert(outputStartSample >= 0);
    assert(outputSampleCount >= 0);
    assert(static_cast<int64_t>(outputStartSample) + outputSampleCount
           <= static_cast<int64_t>(sourceSampleCount));
    assert(numF0Frames >= 0);
    assert(numF0Frames == 0 || (originalF0 != nullptr && correctedF0 != nullptr));
    assert(f0SecondsPerFrame > 0.0);
    assert(std::isfinite(f0OriginSeconds));

    const auto cancelled = [stopRequested]() {
        return stopRequested != nullptr
            && stopRequested->load(std::memory_order_relaxed);
    };

    if (outputSampleCount == 0 || cancelled())
        return {};

    const int64_t outputStart = outputStartSample;
    const int64_t outputEnd = outputStart + outputSampleCount;

    std::vector<double> logRatios(static_cast<size_t>(numF0Frames), 0.0);
    bool allNeutral = true;
    for (int i = 0; i < numF0Frames; ++i)
    {
        if ((i & 0xFFF) == 0 && cancelled())
            return {};
        if (originalF0[i] > 0.0f && correctedF0[i] > 0.0f)
        {
            const double logRatio = std::log(
                static_cast<double>(correctedF0[i])
                / static_cast<double>(originalF0[i]));
            logRatios[(size_t) i] = logRatio;
            if (logRatio != 0.0)
                allNeutral = false;
        }
    }

    // Whole-control identity bypasses the STFT and is sample-exact.
    if (allNeutral)
    {
        std::vector<float> identity(static_cast<size_t>(outputSampleCount));
        for (int i = 0; i < outputSampleCount; ++i)
        {
            if ((i & 0xFFF) == 0 && cancelled())
                return {};
            identity[static_cast<size_t>(i)] = source[static_cast<size_t>(outputStart + i)];
        }
        return identity;
    }

    if (cancelled())
        return {};

    assert(numF0Frames > 0);

    // The F0 frame grid is f0OriginSeconds + k * f0SecondsPerFrame. The frame
    // index is the grid predicate shared with F0Timeline, and the residual over
    // the representable gap between the two neighbouring grid points gives the
    // interpolation weight: a sample time that lands on a grid point takes that
    // frame's value unchanged, so a neutral frame stays exactly 1.0 after exp().
    // Reading the lattice without its phase moves the ratio curve by
    // f0OriginSeconds / f0SecondsPerFrame frames.
    const auto logRatioAtSample = [&](int64_t samplePosition)
    {
        const double seconds =
            TimeCoordinate::samplesToSeconds(samplePosition, sampleRate_);
        if (seconds <= f0OriginSeconds)
            return logRatios.front();
        const int64_t index = TimeCoordinate::stepIndexAtOrBefore(
            seconds, f0SecondsPerFrame, f0OriginSeconds);
        if (index >= numF0Frames - 1)
            return logRatios.back();
        const double lower = TimeCoordinate::stepsToSeconds(
            index, f0SecondsPerFrame, f0OriginSeconds);
        const double upper = TimeCoordinate::stepsToSeconds(
            index + 1, f0SecondsPerFrame, f0OriginSeconds);
        const double fraction = (seconds - lower) / (upper - lower);
        return logRatios[(size_t) index]
             + (logRatios[(size_t) index + 1] - logRatios[(size_t) index]) * fraction;
    };

    constexpr int fftSize = kFftSize;
    constexpr int hopSize = kHopSize;
    constexpr int halfFft = kFftSize / 2;
    constexpr int numBins = kFftSize / 2 + 1;

    thread_local const juce::dsp::FFT fft(kFftOrder);

    std::vector<float> window((size_t) fftSize);
    constexpr float twoPi = 6.2831853071795864769f;
    for (int n = 0; n < fftSize; ++n)
        window[(size_t) n] = 0.5f * (1.0f - std::cos(
            twoPi * (float) n / (float) fftSize));

    std::vector<std::complex<float>> fftInput((size_t) fftSize);
    std::vector<std::complex<float>> fftOutput((size_t) fftSize);
    std::vector<std::complex<float>> synthesisSpectrum((size_t) fftSize);
    std::vector<std::complex<float>> synthesisTime((size_t) fftSize);

    std::vector<float> magnitude((size_t) numBins);
    std::vector<float> analysisPhase((size_t) numBins);
    std::vector<float> previousAnalysisPhase((size_t) numBins);
    std::vector<double> deviation((size_t) numBins);
    std::vector<double> highEnergy((size_t) fftSize);
    std::vector<double> energyPrefix((size_t) fftSize + 1);

    std::vector<PeakState> peaks;
    std::vector<PeakState> previousPeaks;
    peaks.reserve((size_t) numBins);
    previousPeaks.reserve((size_t) numBins);

    std::vector<float> accumulated((size_t) outputSampleCount, 0.0f);
    std::vector<float> normalization((size_t) outputSampleCount, 0.0f);

    // A frame with centre k * hop covers samples
    // [k * hop - N / 2, k * hop + N / 2). Negative centres read zero padding.
    const int64_t firstOutputFrame = ceilDiv(outputStart - halfFft + 1, hopSize);
    const int64_t lastOutputFrame = floorDiv(outputEnd - 1 + halfFft, hopSize);
    const int64_t firstContentFrame = -static_cast<int64_t>(halfFft / hopSize) + 1;
    assert(firstOutputFrame >= firstContentFrame);
    assert(firstOutputFrame <= lastOutputFrame);

    // The nearest neutral analysis frame at or before the range supplies the
    // explicit phase reset point. Without one, replay starts at the fixed first
    // frame whose window overlaps the content origin.
    int64_t anchorFrame = firstContentFrame;
    for (int64_t frame = firstOutputFrame; frame >= firstContentFrame; --frame)
    {
        if ((frame - firstOutputFrame) % 4096 == 0 && cancelled())
            return {};
        if (std::exp(logRatioAtSample(frame * hopSize)) == 1.0)
        {
            anchorFrame = frame;
            break;
        }
    }

    double frameHighEnergy = 0.0;
    const auto analyzeFrame = [&](int64_t frame)
    {
        const int64_t firstSample = frame * hopSize - halfFft;
        frameHighEnergy = 0.0;
        for (int n = 0; n < fftSize; ++n)
        {
            const int64_t sampleIndex = firstSample + n;
            const bool inRange =
                sampleIndex >= 0 && sampleIndex < (int64_t) sourceSampleCount;
            const float sample = inRange ? source[(size_t) sampleIndex] : 0.0f;
            const int64_t previousIndex = sampleIndex - 1;
            const float previous =
                (previousIndex >= 0 && previousIndex < (int64_t) sourceSampleCount)
                    ? source[(size_t) previousIndex]
                    : 0.0f;
            const double difference = (double) sample - (double) previous;
            highEnergy[(size_t) n] = difference * difference;
            frameHighEnergy += difference * difference;
            fftInput[(size_t) n] = std::complex<float>(
                sample * window[(size_t) n], 0.0f);
        }
        fft.perform(fftInput.data(), fftOutput.data(), false);
        for (int b = 0; b < numBins; ++b)
        {
            magnitude[(size_t) b] = std::abs(fftOutput[(size_t) b]);
            analysisPhase[(size_t) b] = std::arg(fftOutput[(size_t) b]);
        }
    };

    const auto computeDeviations = [&]()
    {
        for (int b = 0; b < numBins; ++b)
        {
            if (b == 0 || b == numBins - 1)
            {
                deviation[(size_t) b] = 0.0;
                continue;
            }
            const double expected = kTwoPi * (double) b * hopSize / fftSize;
            const double delta = wrapPhase(
                (double) analysisPhase[(size_t) b]
                - (double) previousAnalysisPhase[(size_t) b]
                - expected);
            deviation[(size_t) b] =
                delta * (double) fftSize / (kTwoPi * hopSize);
        }
    };

    const auto detectPeaks = [&]()
    {
        peaks.clear();
        for (int b = 1; b + 1 < numBins; ++b)
        {
            if (magnitude[(size_t) b] > magnitude[(size_t) b - 1]
                && magnitude[(size_t) b] >= magnitude[(size_t) b + 1])
            {
                peaks.push_back({b, 0.0});
            }
        }

        // A region partition must cover every bin. Flat spectra have no local
        // maximum, so the largest interior bin becomes the single region centre.
        if (peaks.empty())
        {
            int centre = 1;
            for (int b = 2; b + 1 < numBins; ++b)
                if (magnitude[(size_t) b] > magnitude[(size_t) centre])
                    centre = b;
            peaks.push_back({centre, 0.0});
        }
    };

    const auto advancePeakPhases = [&](double ratio, bool reset, int64_t frame,
                                       bool transient, int64_t transientSample)
    {
        // A detected event anchors every peak at its source sample: the phase
        // advance from the window centre to the event is applied once here.
        if (transient)
        {
            const double centre = (double) frame * hopSize;
            for (auto& peak : peaks)
            {
                const double peakFrequency =
                    (double) peak.bin + deviation[(size_t) peak.bin];
                peak.synthesisPhase = wrapPhase(
                    (double) analysisPhase[(size_t) peak.bin]
                    + kTwoPi * (ratio - 1.0) * peakFrequency
                        * (centre - (double) transientSample) / (double) fftSize);
            }
            return;
        }

        if (reset)
        {
            for (auto& peak : peaks)
                peak.synthesisPhase = analysisPhase[(size_t) peak.bin];
            return;
        }

        assert(!previousPeaks.empty());
        for (auto& peak : peaks)
        {
            const auto found = std::lower_bound(
                previousPeaks.begin(), previousPeaks.end(), peak.bin,
                [](const PeakState& candidate, int bin)
                {
                    return candidate.bin < bin;
                });

            auto inherited = found;
            if (found == previousPeaks.end())
            {
                inherited = found - 1;
            }
            else if (found != previousPeaks.begin())
            {
                const auto lower = found - 1;
                if (peak.bin - lower->bin <= found->bin - peak.bin)
                    inherited = lower;
            }

            const double peakFrequency =
                (double) peak.bin + deviation[(size_t) peak.bin];
            const double advance =
                kTwoPi * peakFrequency * ratio * hopSize / fftSize;
            const double phaseHandoff =
                (double) previousAnalysisPhase[(size_t) peak.bin]
                - (double) previousAnalysisPhase[(size_t) inherited->bin];
            peak.synthesisPhase = wrapPhase(
                inherited->synthesisPhase + phaseHandoff + advance);
        }
    };

    const auto synthesizeFrame = [&](int64_t frame, double ratio)
    {
        std::fill(synthesisSpectrum.begin(), synthesisSpectrum.end(),
                  std::complex<float>(0.0f, 0.0f));

        int regionStart = 0;
        for (size_t peakIndex = 0; peakIndex < peaks.size(); ++peakIndex)
        {
            const PeakState& peak = peaks[peakIndex];
            const int regionEnd =
                peakIndex + 1 < peaks.size()
                    ? (peak.bin + peaks[peakIndex + 1].bin) / 2
                    : numBins - 1;

            // The block around the peak is translated by the peak's fractional
            // pitch shift. Its relative analysis phase pattern is retained.
            const double peakFrequency =
                (double) peak.bin + deviation[(size_t) peak.bin];
            const double shift = (ratio - 1.0) * peakFrequency;

            for (int b = regionStart; b <= regionEnd; ++b)
            {
                const double target = (double) b + shift;
                if (target < 0.0 || target > (double) (numBins - 1))
                    continue;

                const double synthesisPhase = wrapPhase(
                    peak.synthesisPhase
                    + ((double) analysisPhase[(size_t) b]
                       - (double) analysisPhase[(size_t) peak.bin]));
                const float binMagnitude = magnitude[(size_t) b];

                constexpr double kPi = kTwoPi * 0.5;
                constexpr int kInterpolationRadius = 2;
                const int firstTarget =
                    std::max(0, (int) std::floor(target) - kInterpolationRadius);
                const int lastTarget = std::min(
                    numBins - 1, (int) std::ceil(target) + kInterpolationRadius);
                for (int t = firstTarget; t <= lastTarget; ++t)
                {
                    const double x = target - (double) t;
                    if (std::abs(x) >= (double) kInterpolationRadius)
                        continue;
                    const double sinc = (x == 0.0)
                        ? 1.0
                        : std::sin(kPi * x) / (kPi * x);
                    const double lanczosWindow = (x == 0.0)
                        ? 1.0
                        : std::sin(kPi * x / (double) kInterpolationRadius)
                            / (kPi * x / (double) kInterpolationRadius);
                    const double weight = sinc * lanczosWindow;
                    const double targetPhase =
                        synthesisPhase + kPi * (double) (b - t);
                    synthesisSpectrum[(size_t) t] +=
                        PhaseVocoderDetail::scaledBinPhasor(
                            binMagnitude, weight, targetPhase);
                }
            }

            regionStart = regionEnd + 1;
        }

        // The real-signal spectrum requires real DC and Nyquist bins and a
        // complete conjugate mirror.
        synthesisSpectrum[0] =
            std::complex<float>(synthesisSpectrum[0].real(), 0.0f);
        synthesisSpectrum[(size_t) numBins - 1] = std::complex<float>(
            synthesisSpectrum[(size_t) numBins - 1].real(), 0.0f);
        for (int b = 1; b < numBins - 1; ++b)
        {
            synthesisSpectrum[(size_t) (fftSize - b)] =
                std::conj(synthesisSpectrum[(size_t) b]);
        }

        fft.perform(synthesisSpectrum.data(), synthesisTime.data(), true);

        const int64_t firstSample = frame * hopSize - halfFft;
        for (int n = 0; n < fftSize; ++n)
        {
            const int64_t sampleIndex = firstSample + n;
            if (sampleIndex < outputStart || sampleIndex >= outputEnd)
                continue;

            const size_t outputIndex = (size_t) (sampleIndex - outputStart);
            const float synthesisWindow = window[(size_t) n];
            accumulated[outputIndex] +=
                synthesisTime[(size_t) n].real() * synthesisWindow;
            normalization[outputIndex] += synthesisWindow * synthesisWindow;
        }
    };

    constexpr int kTransientWindow = hopSize / 4;
    double previousFrameHighEnergy = 0.0;

    // A first-order difference high-pass emphasises the attack against the
    // voiced body. A recent block rising over its prior block marks one event,
    // located by the high-energy centroid inside the recent block.
    const auto detectTransientSample = [&](int64_t firstSample) -> int64_t
    {
        if (frameHighEnergy <= 1.5 * previousFrameHighEnergy)
            return -1;

        energyPrefix[0] = 0.0;
        for (int n = 0; n < fftSize; ++n)
            energyPrefix[(size_t) n + 1] =
                energyPrefix[(size_t) n] + highEnergy[(size_t) n];

        double bestRise = 0.0;
        int bestEnd = -1;
        for (int n = 2 * kTransientWindow - 1; n < fftSize; ++n)
        {
            const int firstRecent = n - kTransientWindow + 1;
            const int firstPrior = firstRecent - kTransientWindow;
            const double recent = energyPrefix[(size_t) n + 1]
                                - energyPrefix[(size_t) firstRecent];
            const double prior = energyPrefix[(size_t) firstRecent]
                               - energyPrefix[(size_t) firstPrior];
            const double rise = recent - prior;
            if (rise > bestRise)
            {
                bestRise = rise;
                bestEnd = n;
            }
        }
        if (bestEnd < 0)
            return -1;

        const int firstRecent = bestEnd - kTransientWindow + 1;
        const double recentSum = energyPrefix[(size_t) bestEnd + 1]
                               - energyPrefix[(size_t) firstRecent];
        const double priorSum = energyPrefix[(size_t) firstRecent]
                              - energyPrefix[(size_t) (firstRecent - kTransientWindow)];
        if (bestRise <= 0.5 * (recentSum + priorSum))
            return -1;

        double weighted = 0.0;
        double total = 0.0;
        for (int n = firstRecent; n <= bestEnd; ++n)
        {
            weighted += (double) n * highEnergy[(size_t) n];
            total += highEnergy[(size_t) n];
        }
        const int64_t event =
            firstSample + (int64_t) std::llround(weighted / total);
        return std::clamp(event, firstSample, firstSample + fftSize - 1);
    };

    const bool initializeFromContentStart = (anchorFrame == firstContentFrame);
    int64_t activeTransientSample = -1;

    if (initializeFromContentStart)
    {
        analyzeFrame(anchorFrame - 1);
        previousFrameHighEnergy = frameHighEnergy;
    }
    else
    {
        // A neutral frame resets phase, but a transient event detected before
        // it can still cover the neutral frame's analysis window. Replay the
        // detector over the preceding frames so an independent request starts
        // with the same event label as the full render.
        const int64_t lookbackFrames = (fftSize + hopSize - 1) / hopSize;
        const int64_t primingFrame = anchorFrame - lookbackFrames - 1;
        analyzeFrame(primingFrame);
        previousFrameHighEnergy = frameHighEnergy;

        for (int64_t frame = primingFrame + 1; frame < anchorFrame; ++frame)
        {
            if (cancelled())
                return {};
            analyzeFrame(frame);
            const int64_t firstSample = frame * hopSize - halfFft;
            if (activeTransientSample >= 0
                && (activeTransientSample < firstSample
                    || activeTransientSample >= firstSample + fftSize))
            {
                activeTransientSample = -1;
            }
            if (activeTransientSample < 0)
                activeTransientSample = detectTransientSample(firstSample);
            previousFrameHighEnergy = frameHighEnergy;
        }
    }
    previousAnalysisPhase = analysisPhase;

    for (int64_t frame = anchorFrame; frame <= lastOutputFrame; ++frame)
    {
        if (cancelled())
            return {};
        analyzeFrame(frame);
        computeDeviations();

        // The frame before the content start is zero padding. The first frame
        // of the replay therefore starts from bin-centre frequency estimates.
        if (initializeFromContentStart && frame == anchorFrame)
            std::fill(deviation.begin(), deviation.end(), 0.0);

        const double ratio = std::exp(logRatioAtSample(frame * hopSize));
        const bool neutral = (ratio == 1.0);
        const bool reset = neutral || frame == anchorFrame;

        // One event keeps one sample label while it stays inside the analysis
        // window, so every overlapping frame resets to the same source time.
        const int64_t firstSample = frame * hopSize - halfFft;
        if (activeTransientSample >= 0
            && (activeTransientSample < firstSample
                || activeTransientSample >= firstSample + fftSize))
        {
            activeTransientSample = -1;
        }
        if (activeTransientSample < 0)
            activeTransientSample = detectTransientSample(firstSample);
        const bool transient = activeTransientSample >= 0;

        detectPeaks();
        advancePeakPhases(ratio, reset, frame, transient, activeTransientSample);

        if (frame >= firstOutputFrame)
            synthesizeFrame(frame, ratio);

        previousAnalysisPhase = analysisPhase;
        previousPeaks = peaks;
        previousFrameHighEnergy = frameHighEnergy;
    }

    for (size_t i = 0; i < accumulated.size(); ++i)
    {
        if ((i & 0xFFF) == 0 && cancelled())
            return {};
        assert(normalization[i] > 0.0f);
        accumulated[i] /= normalization[i];
    }

    return accumulated;
}

} // namespace OpenTune

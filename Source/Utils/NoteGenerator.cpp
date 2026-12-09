#include "NoteGenerator.h"
#include "PitchCurve.h"
#include "TimeCoordinate.h"

#include <algorithm>
#include <cmath>

namespace OpenTune {

NoteGeneratorInput makeNoteGeneratorInput(
    const PitchCurveSnapshot& curve,
    int startFrame,
    int endFrameExclusive)
{
    NoteGeneratorInput input;
    const auto& f0 = curve.getOriginalF0();
    input.f0 = f0.data();
    input.f0Count = static_cast<int>(f0.size());
    input.startFrame = startFrame;
    input.endFrameExclusive = endFrameExclusive;
    input.hopSize = curve.getHopSize();
    input.f0SampleRate = curve.getSampleRate();
    input.originSeconds = curve.getOriginSeconds();
    return input;
}

void NoteGenerator::commitNote(
    std::vector<Note>&  out,
    Note&               current,
    std::vector<float>& pitches,
    double              frameSpanSeconds,
    double              endTime,
    double              minNoteDuration,
    double              tailExtendDuration)
{
    if (pitches.empty()) return;

    current.endTime = endTime + tailExtendDuration;

    // 绝对端点携带原点相位，平移后相减可能落到阈值下一 ULP，丢掉临界音符。
    // 最短时长按整数帧跨度 × 步长 + 尾延判定。
    if (frameSpanSeconds + tailExtendDuration >= minNoteDuration) {
        std::sort(pitches.begin(), pitches.end());
        const float rep = pitches[pitches.size() / 2];

        current.originalPitch = rep;
        current.pitch         = rep;
        out.push_back(current);
    }

    pitches.clear();
    current = Note{};
}

double NoteGenerator::tailExtendSeconds(double tailExtendMs)
{
    return std::max(0.0, TimeCoordinate::millisecondsToSeconds(tailExtendMs));
}

std::vector<Note> NoteGenerator::generate(
    const NoteGeneratorInput&  input,
    const NoteGeneratorParams& params)
{
    std::vector<Note> out;

    if (input.f0 == nullptr || input.f0Count <= 0 || input.hopSize <= 0 || input.f0SampleRate <= 0.0)
        return out;

    const int startFrame        = std::max(0, input.startFrame);
    const int endFrameExclusive = std::min(input.endFrameExclusive, input.f0Count);
    if (startFrame >= endFrameExclusive) return out;

    const double secondsPerFrame = TimeCoordinate::secondsPerFrameFor(input.hopSize, input.f0SampleRate);
    // 音符端点是绝对时间点：帧 → 秒统一带原点相位。
    const auto secondsAtFrame = [&input](int frame) {
        return TimeCoordinate::framesToSeconds(frame, input.hopSize, input.f0SampleRate,
                                               input.originSeconds);
    };

    const float effectiveMinDurationMs = std::max(0.0f, params.policy.minDurationMs);
    const double minNoteDuration =
        std::max(secondsPerFrame, TimeCoordinate::millisecondsToSeconds(effectiveMinDurationMs));

    const double tailExtendDuration = tailExtendSeconds(params.policy.tailExtendMs);

    const int gapBridgeFrames = std::max<int>(
        0,
        static_cast<int>(std::ceil(
            TimeCoordinate::millisecondsToSeconds(params.policy.gapBridgeMs) / secondsPerFrame)));

    Note               current;
    bool               inNote            = false;
    int                trailingUnvoiced  = 0;
    int                lastVoicedFrame   = -1;
    int                noteStartFrame    = 0;
    double             segmentPitchSum   = 0.0;
    int                segmentPitchCount = 0;
    std::vector<float> pitches;
    pitches.reserve(512);

    for (int i = startFrame; i < endFrameExclusive; ++i) {
        const float f0val  = input.f0[i];
        const bool  voiced = (f0val > 0.0f);

        if (voiced) {
            if (!inNote) {
                current                 = Note{};
                noteStartFrame          = i;
                current.startTime       = secondsAtFrame(i);
                current.isVoiced        = true;
                current.retuneSpeed     = params.retuneSpeed;
                current.vibratoDepth    = params.vibratoDepth;
                current.vibratoRate     = params.vibratoRate;
                current.pitchDriftScale = params.pitchDriftScale;
                pitches.clear();
                inNote            = true;
                trailingUnvoiced  = 0;
                segmentPitchSum   = 0.0;
                segmentPitchCount = 0;
            } else {
                trailingUnvoiced = 0;
            }

            if (segmentPitchCount > 0) {
                const float avgPitch = static_cast<float>(segmentPitchSum / static_cast<double>(segmentPitchCount));
                const float diffFromAvg = (avgPitch > 0.0f)
                    ? std::abs(1200.0f * std::log2(f0val / avgPitch)) : 0.0f;

                if (diffFromAvg >= params.policy.transitionThresholdCents) {
                    commitNote(out, current, pitches,
                               (i - noteStartFrame) * secondsPerFrame,
                               secondsAtFrame(i),
                               minNoteDuration, tailExtendDuration);

                    current                 = Note{};
                    noteStartFrame          = i;
                    current.startTime       = secondsAtFrame(i);
                    current.isVoiced        = true;
                    current.retuneSpeed     = params.retuneSpeed;
                    current.vibratoDepth    = params.vibratoDepth;
                    current.vibratoRate     = params.vibratoRate;
                    current.pitchDriftScale = params.pitchDriftScale;
                    segmentPitchSum         = 0.0;
                    segmentPitchCount       = 0;
                }
            }

            pitches.push_back(f0val);
            segmentPitchSum += static_cast<double>(f0val);
            ++segmentPitchCount;
            lastVoicedFrame = i;
        } else {
            if (inNote) {
                ++trailingUnvoiced;
                if (trailingUnvoiced > gapBridgeFrames) {
                    commitNote(out, current, pitches,
                               (lastVoicedFrame + 1 - noteStartFrame) * secondsPerFrame,
                               secondsAtFrame(lastVoicedFrame + 1),
                               minNoteDuration, tailExtendDuration);
                    inNote            = false;
                    trailingUnvoiced  = 0;
                    lastVoicedFrame   = -1;
                    segmentPitchSum   = 0.0;
                    segmentPitchCount = 0;
                }
            }
        }
    }

    if (inNote && !pitches.empty() && lastVoicedFrame >= 0) {
        commitNote(out, current, pitches,
                   (lastVoicedFrame + 1 - noteStartFrame) * secondsPerFrame,
                   secondsAtFrame(lastVoicedFrame + 1),
                   minNoteDuration, tailExtendDuration);
    }

    std::sort(out.begin(), out.end(),
              [](const Note& a, const Note& b) {
                  return a.startTime < b.startTime;
              });

    for (size_t k = 1; k < out.size(); ++k) {
        if (out[k - 1].endTime > out[k].startTime)
            out[k - 1].endTime = out[k].startTime;
    }

    out.erase(
        std::remove_if(out.begin(), out.end(),
                       [](const Note& n) {
                           return n.endTime <= n.startTime;
                       }),
        out.end());

    return out;
}

} // namespace OpenTune

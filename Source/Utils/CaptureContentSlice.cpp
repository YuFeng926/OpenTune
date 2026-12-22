#include "CaptureContentSlice.h"
#include "Content/ContentPatchGeometry.h"
#include "F0Timeline.h"
#include "PlaybackSampleGeometry.h"
#include "TimeCoordinate.h"

#include <algorithm>
#include <cstdint>

namespace OpenTune {

std::vector<Note> sliceNotesToLocalRange(const std::vector<Note>& notes,
                                         double startSeconds,
                                         double endSeconds)
{
    std::vector<Note> slicedNotes;
    if (endSeconds <= startSeconds) {
        return slicedNotes;
    }

    for (const auto& note : notes) {
        const double overlapStart = std::max(note.startTime, startSeconds);
        const double overlapEnd = std::min(note.endTime, endSeconds);
        if (overlapEnd <= overlapStart) {
            continue;
        }

        Note slicedNote = note;
        slicedNote.startTime = overlapStart - startSeconds;
        slicedNote.endTime = overlapEnd - startSeconds;
        slicedNotes.push_back(slicedNote);
    }

    return normalizeStoredNotes(slicedNotes);
}

std::shared_ptr<PitchCurve> slicePitchCurveToFrameRange(
    const std::shared_ptr<const PitchCurveSnapshot>& pitchCurve,
    int startFrame,
    int endFrameExclusive,
    double originSeconds)
{
    if (pitchCurve == nullptr || endFrameExclusive <= startFrame) {
        return nullptr;
    }

    const auto& snapshot = *pitchCurve;
    const int hopSize = snapshot.getHopSize();
    const double sampleRate = snapshot.getSampleRate();
    if (hopSize <= 0 || sampleRate <= 0.0) {
        return nullptr;
    }

    const auto& originalF0 = snapshot.getOriginalF0();
    if (startFrame < 0 || endFrameExclusive > static_cast<int>(originalF0.size())) {
        return nullptr;
    }

    auto slicedCurve = std::make_shared<PitchCurve>();
    slicedCurve->setHopSize(hopSize);
    slicedCurve->setSampleRate(sampleRate);
    slicedCurve->setOriginSeconds(originSeconds);

    slicedCurve->setOriginalF0(std::vector<float>(originalF0.begin() + startFrame, originalF0.begin() + endFrameExclusive));

    std::vector<F0FrameRange> slicedErasedRanges;
    for (const auto& range : snapshot.getErasedRanges()) {
        const int overlapStart = std::max(range.startFrame, startFrame);
        const int overlapEnd = std::min(range.endFrameExclusive, endFrameExclusive);
        if (overlapStart < overlapEnd)
            slicedErasedRanges.push_back({overlapStart - startFrame, overlapEnd - startFrame});
    }
    if (!slicedErasedRanges.empty())
        slicedCurve->replaceErasedRangesInRange(0, endFrameExclusive - startFrame, slicedErasedRanges);

    const auto& originalEnergy = snapshot.getOriginalEnergy();
    if (originalEnergy.size() >= static_cast<size_t>(endFrameExclusive)) {
        slicedCurve->setOriginalEnergy(std::vector<float>(originalEnergy.begin() + startFrame, originalEnergy.begin() + endFrameExclusive));
    }

    std::vector<PitchCorrectionSegment> slicedSegments;
    for (const auto& segment : snapshot.getCorrectionSegments()) {
        const int overlapStart = std::max(segment.startFrame, startFrame);
        const int overlapEnd = std::min(segment.endFrame, endFrameExclusive);
        if (overlapEnd <= overlapStart) {
            continue;
        }

        // 统一走共享切片原语（f0Data 按重叠区间裁切），本地仅做帧坐标重定基。
        PitchCorrectionSegment slicedSegment = sliceCorrectionSegment(segment, overlapStart, overlapEnd);
        slicedSegment.startFrame = overlapStart - startFrame;
        slicedSegment.endFrame = overlapEnd - startFrame;
        slicedSegments.push_back(std::move(slicedSegment));
    }
    slicedCurve->replaceCorrectionSegments(slicedSegments);
    return slicedCurve;
}

std::shared_ptr<PitchCurve> slicePitchCurveToLocalRange(
    const std::shared_ptr<const PitchCurveSnapshot>& pitchCurve,
    double startSeconds,
    double endSeconds,
    double parentOriginSeconds)
{
    if (pitchCurve == nullptr || endSeconds <= startSeconds) {
        return nullptr;
    }

    const auto frameRange = f0FrameRangeForSeconds(
        pitchCurve->getHopSize(), pitchCurve->getSampleRate(),
        static_cast<int>(pitchCurve->getOriginalF0().size()),
        startSeconds, endSeconds, parentOriginSeconds);
    if (!frameRange.has_value()) {
        return nullptr;
    }

    // 子曲线帧 0 落在切片起点之前的最近帧边界，残差记作原点，帧时间不再重排。
    const double frameTime = TimeCoordinate::framesToSeconds(frameRange->startFrame,
                                                             pitchCurve->getHopSize(),
                                                             pitchCurve->getSampleRate(),
                                                             parentOriginSeconds);
    return slicePitchCurveToFrameRange(pitchCurve, frameRange->startFrame,
                                       frameRange->endFrameExclusive,
                                       frameTime - startSeconds);
}

ContentState sliceContentState(const ContentState& source,
                               int64_t offsetSamples,
                               int64_t count,
                               double sampleRate,
                               int64_t parentWindowStartSample)
{
    ContentState sliced;

    const int64_t totalSamples = source.audioBuffer != nullptr
        ? static_cast<int64_t>(source.audioBuffer->getNumSamples())
        : 0;
    const int64_t clampedStart = std::clamp<int64_t>(offsetSamples, 0, totalSamples);
    const int64_t clampedEnd = std::clamp<int64_t>(offsetSamples + count, clampedStart, totalSamples);
    if (source.audioBuffer != nullptr && clampedEnd > clampedStart) {
        auto bufferCopy = std::make_shared<juce::AudioBuffer<float>>(
            source.audioBuffer->getNumChannels(),
            static_cast<int>(clampedEnd - clampedStart));
        for (int channel = 0; channel < bufferCopy->getNumChannels(); ++channel) {
            bufferCopy->copyFrom(channel,
                                 0,
                                 *source.audioBuffer,
                                 channel,
                                 static_cast<int>(clampedStart),
                                 bufferCopy->getNumSamples());
        }
        sliced.audioBuffer = std::move(bufferCopy);
    }

    const double offsetSeconds = TimeCoordinate::samplesToSeconds(clampedStart, sampleRate);
    const double endSeconds = TimeCoordinate::samplesToSeconds(clampedEnd, sampleRate);

    sliced.notes = sliceNotesToLocalRange(source.notes, offsetSeconds, endSeconds);
    sliced.analysis.silentGaps.clear();
    for (const auto& gap : source.analysis.silentGaps) {
        const int64_t overlapStart = std::max<int64_t>(gap.startSample, clampedStart);
        const int64_t overlapEnd = std::min<int64_t>(gap.endSampleExclusive, clampedEnd);
        if (overlapEnd <= overlapStart)
            continue;
        SilentGap slicedGap;
        slicedGap.startSample = overlapStart - clampedStart;
        slicedGap.endSampleExclusive = overlapEnd - clampedStart;
        slicedGap.minLevel_dB = gap.minLevel_dB;
        sliced.analysis.silentGaps.push_back(slicedGap);
    }
    // 切片继承父内容的分析完成真值：父已分析时，切片结果同样是一次完整分析。
    sliced.analysis.silentGapsAnalyzed = source.analysis.silentGapsAnalyzed;

    std::shared_ptr<const PitchCurveSnapshot> sourceCurve = source.analysis.pitchCurve
        ? source.analysis.pitchCurve->getSnapshot()
        : nullptr;
    sliced.analysis.pitchCurve = slicePitchCurveToLocalRange(
        sourceCurve, offsetSeconds, endSeconds,
        source.analysis.pitchCurve != nullptr ? source.analysis.pitchCurve->getOriginSeconds() : 0.0);
    sliced.analysis.originalF0State = sliced.analysis.pitchCurve != nullptr
        ? OriginalF0State::Ready
        : OriginalF0State::NotRequested;
    sliced.analysis.originalF0FailureReason.clear();

    sliced.volumeEnvelope = AutomationLane::sliceToLocalRange(source.volumeEnvelope, offsetSeconds, endSeconds);

    sliced.analysis.detectedKey = source.analysis.detectedKey;
    sliced.pitchShiftSettings = source.pitchShiftSettings;
    sliced.noteTopologyInitialized = source.noteTopologyInitialized;
    // 保留原始 native 共享描述；来源窗口两端由父窗口的精确样本地址加整数偏移
    // 各自投影一次，不再累加已经投影过的秒值。
    sliced.sourceWindow = source.sourceWindow;
    const double slicedStartSeconds = TimeCoordinate::samplesToSeconds(
        parentWindowStartSample + clampedStart, sampleRate);
    sliced.sourceWindow.sourceStartSeconds = slicedStartSeconds;
    sliced.sourceWindow.sourceEndSeconds = TimeCoordinate::samplesToSeconds(
        parentWindowStartSample + clampedEnd, sampleRate);
    sliced.nativeSource = source.nativeSource;
    sliced.firstCanonicalSample = TimeCoordinate::secondsToSamplesNearest(
        slicedStartSeconds, TimeCoordinate::kRenderSampleRate);
    sliced.sampleRate = sampleRate;

    // 按父网格在窗口两端的输出跨度统一归一化内锚输出，保持局部变速的相对形状和切片总时长。
    sliced.timeGrid = source.timeGrid != nullptr
        ? source.timeGrid->sliceToLocalRange(offsetSeconds, endSeconds)
        : TimeGridSnapshot::makeIdentity(
              TimeCoordinate::samplesToSeconds(std::max<int64_t>(0, clampedEnd - clampedStart), sampleRate));

    return sliced;
}

} // namespace OpenTune

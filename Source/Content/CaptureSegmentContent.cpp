#include "CaptureSegmentContent.h"
#include "Utils/TimeCoordinate.h"
#include "ContentSnapshotProjection.h"
#include "../Utils/PlaybackSampleGeometry.h"
#include <cmath>
#include <utility>

namespace OpenTune {

CaptureSegmentContent::CaptureSegmentContent(uint64_t id)
    : id_(id)
{
}

ContentKey CaptureSegmentContent::contentKey() const
{
    ContentKey key;
    key.domainKind = DomainKind::RegularVST3Capture;
    key.objectId = id_;
    return key;
}

std::shared_ptr<const EditableContentSnapshot> CaptureSegmentContent::snapshotContent() const
{
    auto snapshot = std::make_shared<EditableContentSnapshot>(makeContentSnapshot(content_));
    snapshot->noteIndex = noteIndexCache_.indexFor(content_.notesRevision, content_.notes);
    return snapshot;
}

void CaptureSegmentContent::applyContentState(ContentState state)
{
    noteIndexCache_.reset();
    content_ = std::move(state);
    content_.contentRevision = 1;
    content_.audioRevision = content_.audioBuffer ? 1 : 0;
    content_.notesRevision = 1;
    content_.pitchRevision = content_.analysis.pitchCurve ? 1 : 0;
    content_.timeGridRevision = 1;
    content_.analysis.analysisRevision = content_.analysis.pitchCurve ? 1 : 0;
    content_.keyRevision = 0;
    content_.pitchShiftRevision = 0;

    // 内容状态携带原率描述时保留；仅有 local PCM 时以该 PCM 建立 native 描述。
    if (content_.nativeSource.buffer == nullptr && content_.audioBuffer != nullptr) {
        const int64_t firstSourceSample =
            TimeCoordinate::secondsToSamplesNearest(content_.sourceWindow.sourceStartSeconds,
                                                    content_.sampleRate);
        content_.nativeSource = NativePcmSource{
            content_.audioBuffer, content_.sampleRate, firstSourceSample, content_.audioRevision};
    }
    // 来源窗口是切片与播放几何的权威时间契约；owner 初始化按媒体帧数/实际率
    // 建立一次，已有窗口（切片产物）原样保留。
    if (!(content_.sourceWindow.sourceEndSeconds > content_.sourceWindow.sourceStartSeconds)) {
        content_.sourceWindow.sourceStartSeconds = 0.0;
        content_.sourceWindow.sourceEndSeconds =
            content_.sampleRate > 0.0 && content_.audioBuffer != nullptr
                ? TimeCoordinate::samplesToSeconds(content_.audioBuffer->getNumSamples(),
                                                   content_.sampleRate)
                : 0.0;
    }
    if (content_.timeGrid == nullptr || content_.timeGrid->empty()) {
        const double durationSeconds = content_.sampleRate > 0.0 && content_.audioBuffer != nullptr
            ? TimeCoordinate::samplesToSeconds(content_.audioBuffer->getNumSamples(),
                                               content_.sampleRate)
            : 0.0;
        if (auto grid = TimeGridSnapshot::makeIdentity(durationSeconds))
            content_.timeGrid = std::move(grid);
    }
}

void CaptureSegmentContent::applyAudioBuffer(const juce::AudioBuffer<float>& buffer, double sampleRate)
{
    auto bufferCopy = std::make_shared<juce::AudioBuffer<float>>();
    bufferCopy->makeCopyOf(buffer);
    applyAudioBuffer(std::shared_ptr<const juce::AudioBuffer<float>>(std::move(bufferCopy)), sampleRate);
}

void CaptureSegmentContent::applyAudioBuffer(std::shared_ptr<const juce::AudioBuffer<float>> buffer,
                                             double sampleRate)
{
    const double durationSeconds = TimeCoordinate::samplesToSeconds(buffer->getNumSamples(), sampleRate);

    content_.audioBuffer = std::move(buffer);
    content_.sampleRate = sampleRate;
    ++content_.audioRevision;

    // 采集内容保留采集时原率 PCM 作为 native 描述；canonical 在发布时派生。
    content_.nativeSource = NativePcmSource{
        content_.audioBuffer, sampleRate, 0, content_.audioRevision};
    content_.firstCanonicalSample = 0;

    // 媒体帧数/实际率是初始来源窗口的唯一权威入口；已有窗口留给切片路径。
    if (!(content_.sourceWindow.sourceEndSeconds > content_.sourceWindow.sourceStartSeconds)) {
        content_.sourceWindow.sourceStartSeconds = 0.0;
        content_.sourceWindow.sourceEndSeconds = durationSeconds;
    }

    // 非正/非有限 duration 生成 identity 失败时保留已有 bootstrap identity，不写 nullptr。
    if (auto realGrid = TimeGridSnapshot::makeIdentity(durationSeconds))
    {
        content_.timeGrid = std::move(realGrid);
        ++content_.timeGridRevision;
    }

    ++content_.contentRevision;
}

void CaptureSegmentContent::applyOriginalF0State(OriginalF0State state)
{
    const bool reasonCleared = state != OriginalF0State::Failed
        && !content_.analysis.originalF0FailureReason.empty();
    if (!content_.analysis.setOriginalF0State(state) && !reasonCleared)
        return;
    ++content_.analysis.analysisRevision;
}

void CaptureSegmentContent::applyOriginalF0FailureReason(std::string reason)
{
    if (content_.analysis.originalF0FailureReason == reason)
        return;
    content_.analysis.originalF0FailureReason = std::move(reason);
    ++content_.analysis.analysisRevision;
}

void CaptureSegmentContent::applyDetectedKey(const DetectedKey& key)
{
    if (sameDetectedKey(content_.analysis.detectedKey, key))
        return;
    content_.analysis.detectedKey = key;
    ++content_.keyRevision;
}

void CaptureSegmentContent::applySilentGaps(std::vector<SilentGap> silentGaps)
{
    // Capture 侧唯一提交者是对 canonical 音频完成检测的 publish 路径，结果即分析完成。
    if (content_.analysis.silentGaps == silentGaps && content_.analysis.silentGapsAnalyzed)
        return;
    content_.analysis.silentGaps = std::move(silentGaps);
    content_.analysis.silentGapsAnalyzed = true;
    ++content_.analysis.analysisRevision;
}

void CaptureSegmentContent::applyContent(std::optional<std::vector<Note>> notes,
                                         std::shared_ptr<PitchCurve> curve)
{
    bool changed = false;
    if (notes.has_value()) {
        content_.notes = std::move(*notes);
        for (auto& note : content_.notes)
            note.outputGainDb = content_.volumeEnvelope.evalAt(note.startTime);
        content_.noteTopologyInitialized = true;
        ++content_.notesRevision;
        changed = true;
    }
    if (curve != nullptr) {
        content_.analysis.pitchCurve = curve->deriveCopy();
        ++content_.pitchRevision;
        changed = true;
    }
    if (changed)
        ++content_.contentRevision;
}

void CaptureSegmentContent::applyNotes(std::vector<Note> notes)
{
    content_.notes = std::move(notes);
    for (auto& note : content_.notes)
        note.outputGainDb = content_.volumeEnvelope.evalAt(note.startTime);
    content_.noteTopologyInitialized = true;
    ++content_.notesRevision;
    ++content_.contentRevision;
}

void CaptureSegmentContent::applyVolumeEnvelope(AutomationLane envelope)
{
    content_.volumeEnvelope = std::move(envelope);
    for (auto& note : content_.notes)
        note.outputGainDb = content_.volumeEnvelope.evalAt(note.startTime);
    ++content_.notesRevision;
}

void CaptureSegmentContent::applyPitchCurve(std::shared_ptr<PitchCurve> curve)
{
    // 发布边界转交独立对象：提交后经调用方保留句柄改写不影响 owner 内容。
    content_.analysis.pitchCurve = curve ? curve->deriveCopy() : nullptr;
    ++content_.pitchRevision;
    ++content_.contentRevision;
}

void CaptureSegmentContent::applyOriginalF0(std::shared_ptr<PitchCurve> curve)
{
    // 一次性提交：curve + Ready 状态 + 单次 analysis/content revision。
    // 不调用 applyOriginalF0State，避免同一次提交双 bump。
    // 发布边界转交独立对象：提交后经调用方保留句柄改写不影响 owner 内容。
    content_.analysis.pitchCurve = curve ? curve->deriveCopy() : nullptr;
    content_.analysis.setOriginalF0State(OriginalF0State::Ready);
    ++content_.analysis.analysisRevision;
    ++content_.pitchRevision;
    ++content_.contentRevision;
}

void CaptureSegmentContent::applyTimeGrid(std::shared_ptr<const TimeGridSnapshot> snapshot)
{
    if (snapshot == nullptr)
        return;
    content_.timeGrid = std::move(snapshot);
    ++content_.timeGridRevision;
}

bool CaptureSegmentContent::applyPitchShiftState(const PitchShiftEditState& state)
{
    if (content_.analysis.pitchCurve == nullptr)
        return false;

    // 曲线不可变别名：修正段写入以新曲线对象整体提交（写时复制）。
    auto next = content_.analysis.pitchCurve->deriveCopy();
    next->replaceCorrectionSegments(state.segments);
    content_.notes = state.notes;
    content_.analysis.pitchCurve = std::move(next);
    if (content_.pitchShiftSettings != state.settings)
        ++content_.pitchShiftRevision;
    content_.pitchShiftSettings = state.settings;
    ++content_.notesRevision;
    ++content_.pitchRevision;
    ++content_.contentRevision;
    return true;
}

} // namespace OpenTune

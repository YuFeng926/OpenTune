#include "ContentEditCommands.h"
#include "ContentPatchGeometry.h"
#include "EditableContentSnapshot.h"
#include "../Utils/LegacyNoteGenerator.h"
#include "../Utils/PitchUtils.h"
#include "../Utils/TuningConfig.h"
#include <algorithm>
#include <cmath>
#include <optional>

namespace OpenTune {

namespace {

// 裁到 [0, frameCount)：F0 帧域裁剪只属于本文件的两处调用点。
std::vector<F0FrameRange> clipFrameRanges(const std::vector<F0FrameRange>& ranges, int frameCount)
{
    std::vector<F0FrameRange> clipped;
    clipped.reserve(ranges.size());
    for (const auto& range : ranges) {
        const F0FrameRange bounded{std::clamp(range.startFrame, 0, frameCount),
                                   std::clamp(range.endFrameExclusive, 0, frameCount)};
        if (!bounded.isEmpty())
            clipped.push_back(bounded);
    }
    return clipped;
}

} // namespace

bool ContentEditCommands::canGenerateNotesOnly(const EditableContentSnapshot& snapshot)
{
    return snapshot.originalF0State == OriginalF0State::Ready && snapshot.hasUsableOriginalF0();
}

std::optional<ContentNoteRangePatch> ContentEditCommands::planGenerateNotesOnly(
    const EditableContentSnapshot& snapshot, const NoteGeneratorParams& params)
{
    if (!canGenerateNotesOnly(snapshot))
        return std::nullopt;

    const auto& curve = *snapshot.pitchCurve;
    const auto& f0 = curve.getOriginalF0();
    const int count = static_cast<int>(f0.size());
    auto generated = LegacyNoteGenerator::generate(
        f0.data(), count, nullptr, 0, count, curve.getHopSize(), curve.getSampleRate(), params);
    if (!LegacyNoteGenerator::validate(generated))
        return std::nullopt;
    for (auto& note : generated)
        if (note.originalPitch > 0.0f)
            note.pitch = note.originalPitch;

    const F0Timeline timeline{curve.getHopSize(), curve.getSampleRate(), count};
    ContentNoteRangePatch patch;
    patch.affectedRange = {0.0, timeline.timeAtFrame(count)};
    for (const auto& note : generated) {
        patch.affectedRange.startSeconds = std::min(patch.affectedRange.startSeconds, note.startTime);
        patch.affectedRange.endSeconds = std::max(patch.affectedRange.endSeconds, note.endTime);
    }
    patch.afterNotesInRange = std::move(generated);
    return patch;
}

std::optional<ContentNoteRangePatch> ContentEditCommands::planInitialNotesOnly(
    const EditableContentSnapshot& snapshot, const NoteGeneratorParams& params)
{
    if (snapshot.noteTopologyInitialized)
        return std::nullopt;
    return planGenerateNotesOnly(snapshot, params);
}

ContentNoteValueEditPlan ContentEditCommands::planNoteValueEdit(
    const std::vector<Note>& notes,
    const ContentNoteValueEditRequest& request) const
{
    ContentNoteValueEditPlan plan;
    plan.notes = notes;
    const float tuningHz = TuningConfig::currentTuningHz();

    // 存储字段一律写入精确目标值。epsilon 只决定本次是否值得建立事务（material），
    // 以及是否标记该音符需要重算（stored，按存储值是否真的改变判断）。
    const auto setParameter = [](float& field, const std::optional<double>& value, bool& stored) {
        if (!value)
            return false;
        const float target = static_cast<float>(*value);
        const bool material = std::abs(static_cast<double>(field) - target) > 1.0e-6;
        stored = stored || field != target;
        field = target;
        return material;
    };

    for (const auto& edit : request.edits) {
        const auto position = edit.position;
        if (position >= plan.notes.size())
            continue;
        auto& note = plan.notes[position];
        bool changed = false;
        bool stored = false;
        switch (edit.kind) {
            case ContentNoteValueEdit::Kind::TargetPitch: {
                const float pitch = PitchUtils::midiToFreq(static_cast<float>(edit.targetMidi), tuningHz);
                const double currentMidi = PitchUtils::freqToMidi(note.getAdjustedPitch(), tuningHz);
                const double targetMidi = PitchUtils::freqToMidi(pitch, tuningHz);
                changed = note.pitchOffset != 0.0f || std::abs(currentMidi - targetMidi) >= 1.0e-4;
                stored = note.pitch != pitch || note.pitchOffset != 0.0f;
                note.pitch = pitch;
                note.pitchOffset = 0.0f;
                break;
            }
            case ContentNoteValueEdit::Kind::ShiftCents:
                if (std::abs(edit.deltaCents) > 1.0e-6) {
                    note.pitchOffset += static_cast<float>(edit.deltaCents / 100.0);
                    changed = true;
                    stored = true;
                }
                break;
            case ContentNoteValueEdit::Kind::SetPitchOffset: {
                const float target = static_cast<float>(edit.pitchOffset);
                changed = std::abs(note.pitchOffset - target) > 1.0e-3;
                stored = note.pitchOffset != target;
                note.pitchOffset = target;
                break;
            }
            case ContentNoteValueEdit::Kind::Parameters: {
                const auto retune = edit.retuneSpeed
                    ? std::optional<double>(std::clamp(*edit.retuneSpeed, 0.0, 1.0))
                    : std::nullopt;
                const auto depth = edit.vibratoDepth
                    ? std::optional<double>(std::clamp(*edit.vibratoDepth, 0.0, 100.0))
                    : std::nullopt;
                const auto rate = edit.vibratoRate
                    ? std::optional<double>(std::clamp(*edit.vibratoRate, 3.0, 12.0))
                    : std::nullopt;
                changed = setParameter(note.retuneSpeed, retune, stored) || changed;
                changed = setParameter(note.vibratoDepth, depth, stored) || changed;
                changed = setParameter(note.vibratoRate, rate, stored) || changed;
                changed = setParameter(note.pitchDriftScale, edit.pitchDriftScale, stored) || changed;
                break;
            }
        }
        if (stored)
            note.dirty = true;
        if (changed)
            plan.changedPositions.push_back(position);
    }
    return plan;
}

std::vector<F0FrameRange> ContentEditCommands::noteFrameRanges(
    const PitchCurveSnapshot& curve,
    const std::vector<Note>& notes,
    const std::vector<std::size_t>& positions)
{
    const int count = static_cast<int>(curve.size());
    if (count <= 0)
        return {};
    const F0Timeline timeline{curve.getHopSize(), curve.getSampleRate(), count};
    std::vector<F0FrameRange> ranges;
    ranges.reserve(positions.size());
    for (const auto position : positions) {
        if (position >= notes.size())
            continue;
        const auto range = timeline.rangeForTimes(notes[position].startTime, notes[position].endTime);
        if (!range.isEmpty())
            ranges.push_back(range);
    }
    return mergeFrameRanges(clipFrameRanges(ranges, count));
}

std::optional<ContentCorrectionRangesPlan> ContentEditCommands::planNoteCorrectionInRanges(
    const EditableContentSnapshot& before,
    const std::vector<Note>& notes,
    const std::vector<F0FrameRange>& ranges,
    const NoteGeneratorParams& params)
{
    if (before.pitchCurve == nullptr)
        return std::nullopt;
    const auto& curve = *before.pitchCurve;
    const int count = static_cast<int>(curve.size());
    if (count <= 0)
        return std::nullopt;
    const auto mergeable = mergeFrameRanges(clipFrameRanges(ranges, count));
    if (mergeable.empty())
        return std::nullopt;

    auto scratch = PitchCurve::fromSnapshot(before.pitchCurve);
    const float pitchRatio = static_cast<float>(before.pitchShiftSettings.getPitchRatio());
    ContentCorrectionRangesPlan plan;
    for (const auto& range : mergeable) {
        scratch->applyCorrectionToRange(notes, range.startFrame, range.endFrameExclusive, pitchRatio,
                                        params.retuneSpeed, params.vibratoDepth, params.vibratoRate);
        const auto affected = expandRangeToCoverWholeManualSegments(
            curve.getCorrectionSegments(),
            PitchCurve::expandNoteBasedCorrectionRange(range.startFrame, range.endFrameExclusive, count));
        if (!affected.isEmpty())
            plan.affectedRanges.push_back(affected);
    }
    if (plan.affectedRanges.empty())
        return std::nullopt;

    plan.curve = scratch->getSnapshot();
    for (const auto& segment : scratch->copyCorrectionSegments())
        if (std::any_of(plan.affectedRanges.begin(), plan.affectedRanges.end(),
                        [&segment](const F0FrameRange& range) {
                            return halfOpenRangesOverlap(segment.startFrame, segment.endFrame,
                                                         range.startFrame, range.endFrameExclusive);
                        }))
            plan.segments.push_back(segment);
    return plan;
}

ContentFrameParameterBakeResult ContentEditCommands::commitFrameParameterBake(
    ContentEditCommands* commands,
    ContentKey key,
    std::shared_ptr<const PitchCurveSnapshot> displayedCurve,
    const std::vector<Note>& displayedNotes,
    const std::vector<F0FrameRange>& ranges,
    const EditableContentSnapshot& presentedSnapshot,
    float retuneSpeed,
    float vibratoDepth,
    float vibratoRate,
    const juce::String& description)
{
    ContentFrameParameterBakeResult result;

    // 多段按选择顺序作用于同一个 scratch；是否烘焙按原 displayedCurve 判定。
    auto scratchCurve = PitchCurve::fromSnapshot(displayedCurve);
    auto snap = displayedCurve;
    bool anyBaked = false;
    for (const auto& range : ranges) {
        if (range.endFrameExclusive <= range.startFrame)
            continue;
        if (!displayedCurve->hasCorrectionInRange(range.startFrame, range.endFrameExclusive))
            continue;
        snap = scratchCurve->applyCorrectionToRange(
            displayedNotes,
            range.startFrame,
            range.endFrameExclusive,
            static_cast<float>(presentedSnapshot.pitchShiftSettings.getPitchRatio()),
            retuneSpeed,
            vibratoDepth,
            vibratoRate);
        anyBaked = true;
    }
    if (!anyBaked)
        return result;

    const auto& allSegments = snap->getCorrectionSegments();
    int unionStart = ranges.front().startFrame;
    int unionEnd = ranges.front().endFrameExclusive;
    for (const auto& range : ranges) {
        unionStart = std::min(unionStart, range.startFrame);
        unionEnd = std::max(unionEnd, range.endFrameExclusive);
    }
    // 范围先扩展到完整覆盖相交的手工段：手工段整体穿过提交/撤销机器，
    // 不被范围边界切分成多段。上下文扩张用原曲线的帧域。
    const auto affectedRange = expandRangeToCoverWholeManualSegments(
        displayedCurve->getCorrectionSegments(),
        PitchCurve::expandNoteBasedCorrectionRange(
            unionStart, unionEnd, static_cast<int>(displayedCurve->size())));

    // 无实际变化短路（如纯手工段选区重算后逐值相同）：不产生空撤销条目与 dirty。
    // notes 在本操作不变，段内容逐值相等即整次提交无变化。
    const auto& currentSegments = displayedCurve->getCorrectionSegments();
    const bool segmentsChanged = allSegments.size() != currentSegments.size()
        || !std::equal(allSegments.begin(), allSegments.end(), currentSegments.begin(),
            [](const PitchCorrectionSegment& left, const PitchCorrectionSegment& right) {
                return left.startFrame == right.startFrame
                    && left.endFrame == right.endFrame
                    && left.source == right.source
                    && left.f0Data == right.f0Data
                    && left.baseF0Data == right.baseF0Data
                    && left.parameterSnapshot.retuneSpeed == right.parameterSnapshot.retuneSpeed
                    && left.parameterSnapshot.vibratoDepth == right.parameterSnapshot.vibratoDepth
                    && left.parameterSnapshot.vibratoRate == right.parameterSnapshot.vibratoRate
                    && left.parameterSnapshot.pitchDriftScale == right.parameterSnapshot.pitchDriftScale;
            });
    if (!segmentsChanged) {
        result.status = ContentFrameParameterBakeResult::Status::NoChange;
        return result;
    }

    result.status = ContentFrameParameterBakeResult::Status::CommitFailed;
    if (commands == nullptr || !key.isValid() || presentedSnapshot.pitchCurve == nullptr)
        return result;

    result.commit = commands->commitNotesAndSegmentsUndoableInRanges(
        key, displayedNotes, allSegments,
        std::vector<ContentEditRangeFrames>{{affectedRange.startFrame,
                                            affectedRange.endFrameExclusive}},
        description);
    if (result.commit.snapshot != nullptr)
        result.status = ContentFrameParameterBakeResult::Status::Committed;
    return result;
}

std::optional<ContentAutoTuneRangesPlan> ContentEditCommands::planAutoTuneRanges(
    const EditableContentSnapshot& snapshot,
    const std::vector<F0FrameRange>& ranges,
    const NoteGeneratorParams& params,
    const std::optional<ScaleSnapConfig>& scaleSnap)
{
    if (snapshot.pitchCurve == nullptr)
        return std::nullopt;
    const auto& curve = *snapshot.pitchCurve;
    const auto& f0 = curve.getOriginalF0();
    const int count = static_cast<int>(f0.size());
    if (count <= 0)
        return std::nullopt;

    const F0Timeline timeline{curve.getHopSize(), curve.getSampleRate(), count};
    auto notes = snapshot.notes;
    ContentAutoTuneRangesPlan plan;

    // 逐区生成：按请求顺序处理每个区间，相邻或重叠请求不合并，
    // 生成结果与逐次执行单区请求一致。
    for (const auto& requested : ranges) {
        const F0FrameRange range{std::max(0, requested.startFrame),
                                 std::min(count, requested.endFrameExclusive)};
        if (range.isEmpty())
            continue;
        auto generated = LegacyNoteGenerator::generate(
            f0.data(), count, nullptr, range.startFrame, range.endFrameExclusive,
            curve.getHopSize(), curve.getSampleRate(), params);
        if (!LegacyNoteGenerator::validate(generated))
            continue;
        if (scaleSnap)
            scaleSnap->applyToNotes(generated);
        auto normalized = normalizeStoredNotes(std::move(generated));
        if (normalized.empty())
            continue;

        // 生成器末音 tailExtend 会越过段尾：裁到段尾后丢弃零长。
        const double rangeStartSeconds = timeline.timeAtFrame(range.startFrame);
        const double rangeEndSeconds = timeline.timeAtFrame(range.endFrameExclusive);
        std::vector<Note> bounded;
        bounded.reserve(normalized.size());
        for (auto& note : normalized) {
            note.endTime = std::min(note.endTime, rangeEndSeconds);
            if (note.endTime > note.startTime)
                bounded.push_back(std::move(note));
        }
        if (bounded.empty())
            continue;

        // 完全位于段外的旧音符原样保留，段内由生成结果替换，按 startTime 排序后归一化。
        std::vector<Note> merged;
        merged.reserve(notes.size() + bounded.size());
        for (const auto& note : notes)
            if (note.endTime <= rangeStartSeconds || note.startTime >= rangeEndSeconds)
                merged.push_back(note);
        merged.insert(merged.end(), bounded.begin(), bounded.end());
        std::sort(merged.begin(), merged.end(),
                  [](const Note& a, const Note& b) { return a.startTime < b.startTime; });
        // 段外记录逐字段保留：这里只排序，不删除也不截短范围外的既有记录。
        notes = sortStoredNotes(std::move(merged));
        plan.generatedRanges.push_back(range);
    }
    if (plan.generatedRanges.empty())
        return std::nullopt;

    const auto correction = planNoteCorrectionInRanges(snapshot, notes, plan.generatedRanges, params);
    if (!correction)
        return std::nullopt;
    plan.notes = std::move(notes);
    plan.segments = correction->segments;
    plan.affectedRanges = correction->affectedRanges;
    return plan;
}

} // namespace OpenTune

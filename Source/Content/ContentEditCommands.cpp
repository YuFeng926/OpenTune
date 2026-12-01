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

// N 的规范化：按起点排序并合并重叠/相接的秒区，取并集。
std::vector<NoteRangeSeconds> mergeNoteSecondRanges(std::vector<NoteRangeSeconds> ranges)
{
    std::sort(ranges.begin(), ranges.end(), [](const NoteRangeSeconds& a, const NoteRangeSeconds& b) {
        return a.startSeconds < b.startSeconds;
    });
    std::vector<NoteRangeSeconds> merged;
    merged.reserve(ranges.size());
    for (const auto& range : ranges) {
        if (range.endSeconds <= range.startSeconds)
            continue;
        if (!merged.empty() && range.startSeconds <= merged.back().endSeconds)
            merged.back().endSeconds = std::max(merged.back().endSeconds, range.endSeconds);
        else
            merged.push_back(range);
    }
    return merged;
}

// 写区相交的音符：帧体半开区间非空（帧空短音永不命中）且与某个写区相交。
bool noteBodyIntersectsWrites(const Note& note, const F0Timeline& timeline,
                              const std::vector<F0FrameRange>& writes)
{
    const auto body = noteFrameBody(note, timeline);
    if (body.isEmpty())
        return false;
    return std::any_of(writes.begin(), writes.end(), [&body](const F0FrameRange& write) {
        return halfOpenRangesOverlap(body.startFrame, body.endFrameExclusive,
                                     write.startFrame, write.endFrameExclusive);
    });
}

// 把与写区相交的音符秒区并进 N。
void appendNotesInWrites(const std::vector<Note>& notes, const F0Timeline& timeline,
                         const std::vector<F0FrameRange>& writes,
                         std::vector<NoteRangeSeconds>& noteRanges)
{
    for (const auto& note : notes)
        if (noteBodyIntersectsWrites(note, timeline, writes))
            noteRanges.push_back({note.startTime, note.endTime});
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
        const auto body = noteFrameBody(notes[position], timeline);
        if (!body.isEmpty())
            ranges.push_back(body);
    }
    return mergeFrameRanges(std::move(ranges));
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
    const F0Timeline timeline{curve.getHopSize(), curve.getSampleRate(), count};

    auto scratch = PitchCurve::fromSnapshot(before.pitchCurve);
    const float pitchRatio = static_cast<float>(before.pitchShiftSettings.getPitchRatio());
    ContentCorrectionRangesPlan plan;
    for (const auto& range : mergeable) {
        // scratch 计算走上下文扩区（applyCorrectionToRange 内部再扩 ±context），
        // 写区 W 只覆盖请求段与相交手工段。
        const auto context = expandRangeToCoverWholeManualSegments(
            curve.getCorrectionSegments(),
            PitchCurve::expandNoteBasedCorrectionRange(range.startFrame, range.endFrameExclusive, count));
        const auto write = expandRangeToCoverWholeManualSegments(curve.getCorrectionSegments(), range);
        if (context.isEmpty() || write.isEmpty())
            continue;
        scratch->applyCorrectionToRange(notes, context.startFrame, context.endFrameExclusive, pitchRatio,
                                        params.retuneSpeed, params.vibratoDepth, params.vibratoRate);
        plan.writes.push_back(write);
        for (auto piece : clipSegmentsToFrameRange(scratch->copyCorrectionSegments(),
                                                   write.startFrame, write.endFrameExclusive))
            plan.segments.push_back(std::move(piece));
        // 被 W 端点切断的手工段边界：写回后需要重接。
        for (const int boundary : collectManualJoinBoundaries(
                 curve.getCorrectionSegments(), std::vector<F0FrameRange>{write}))
            plan.joinAt.push_back(boundary);
    }
    if (plan.writes.empty())
        return std::nullopt;

    // N = 本段写区内被替换音符的旧秒区 ∪ 写区内新音符秒区。
    const auto& beforeNoteSource = before.notes;
    appendNotesInWrites(beforeNoteSource, timeline, plan.writes, plan.noteRanges);
    appendNotesInWrites(notes, timeline, plan.writes, plan.noteRanges);
    plan.noteRanges = mergeNoteSecondRanges(std::move(plan.noteRanges));
    std::sort(plan.joinAt.begin(), plan.joinAt.end());
    plan.joinAt.erase(std::unique(plan.joinAt.begin(), plan.joinAt.end()), plan.joinAt.end());
    plan.curve = scratch->getSnapshot();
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
    // 写区 = 选区并集扩展到完整覆盖相交手工段：手工段整体穿过提交/撤销机器，
    // 不被范围边界切分成多段；选区之外一帧不写。
    std::vector<F0FrameRange> writes;
    for (const auto& range : mergeFrameRanges(clipFrameRanges(ranges, static_cast<int>(displayedCurve->size())))) {
        const auto write = expandRangeToCoverWholeManualSegments(
            displayedCurve->getCorrectionSegments(), range);
        if (!write.isEmpty())
            writes.push_back(write);
    }
    if (writes.empty())
        return result;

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

    // 纯曲线提交：N 为空，不传音符；撤销动作按同一批曲线段重放，音符域原样保留。
    std::vector<ContentEditRangeFrames> writeRanges;
    writeRanges.reserve(writes.size());
    for (const auto& write : writes)
        writeRanges.push_back({write.startFrame, write.endFrameExclusive});
    result.commit = commands->commitNotesAndSegmentsUndoableInRanges(
        key, {}, allSegments, writeRanges, {}, description,
        collectManualJoinBoundaries(displayedCurve->getCorrectionSegments(), writes));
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
        const F0FrameRange write{std::max(0, requested.startFrame),
                                 std::min(count, requested.endFrameExclusive)};
        if (write.isEmpty())
            continue;
        auto generated = LegacyNoteGenerator::generate(
            f0.data(), count, nullptr, write.startFrame, write.endFrameExclusive,
            curve.getHopSize(), curve.getSampleRate(), params);
        if (!LegacyNoteGenerator::validate(generated))
            continue;

        // 生成音端点裁到写区秒区：生成器末音 tailExtend 会越过段尾。
        const double writeStartSeconds = timeline.timeAtFrame(write.startFrame);
        const double writeEndSeconds = timeline.timeAtFrame(write.endFrameExclusive);
        std::vector<Note> bounded;
        bounded.reserve(generated.size());
        for (auto& note : generated) {
            note.endTime = std::min(note.endTime, writeEndSeconds);
            if (note.endTime > note.startTime)
                bounded.push_back(std::move(note));
        }
        if (bounded.empty())
            continue;
        if (scaleSnap)
            scaleSnap->applyToNotes(bounded);
        auto normalized = normalizeStoredNotes(std::move(bounded));
        if (normalized.empty())
            continue;

        // 替换判定用帧体半开：帧体非空且与写区相交的旧音符被替换，否则整条保留。
        // 帧空短音没有帧体，永不替换，也不扩大写区。
        std::vector<Note> kept;
        std::vector<Note> replaced;
        kept.reserve(notes.size());
        for (const auto& note : notes) {
            if (noteBodyIntersectsWrites(note, timeline, std::vector<F0FrameRange>{write}))
                replaced.push_back(note);
            else
                kept.push_back(note);
        }

        // 邻音钳制只作用于生成音：起点落在保留音内部则推到该音之后，
        // 保留音起点落在生成音内部则把生成音末端收到该音之前。
        for (auto& note : normalized) {
            for (const auto& neighbor : kept)
                if (neighbor.startTime < note.startTime && note.startTime < neighbor.endTime)
                    note.startTime = std::max(note.startTime, neighbor.endTime);
            for (const auto& neighbor : kept)
                if (neighbor.startTime >= note.startTime && note.endTime > neighbor.startTime)
                    note.endTime = std::min(note.endTime, neighbor.startTime);
        }
        normalized.erase(
            std::remove_if(normalized.begin(), normalized.end(),
                           [](const Note& note) { return note.endTime <= note.startTime; }),
            normalized.end());
        if (normalized.empty())
            continue;

        // 合并 = 保留音 + 钳制后生成音：只排序，不归一化、不改写区外记录、不去重。
        std::vector<Note> merged;
        merged.reserve(kept.size() + normalized.size());
        merged.insert(merged.end(), kept.begin(), kept.end());
        merged.insert(merged.end(), normalized.begin(), normalized.end());
        notes = sortStoredNotes(std::move(merged));

        for (const auto& note : replaced)
            plan.noteRanges.push_back({note.startTime, note.endTime});
        for (const auto& note : normalized)
            plan.noteRanges.push_back({note.startTime, note.endTime});
        plan.generatedRanges.push_back(write);
    }
    if (plan.generatedRanges.empty())
        return std::nullopt;

    const auto correction = planNoteCorrectionInRanges(snapshot, notes, plan.generatedRanges, params);
    if (!correction)
        return std::nullopt;
    plan.notes = std::move(notes);
    plan.segments = correction->segments;
    plan.writes = correction->writes;
    plan.joinAt = correction->joinAt;
    plan.noteRanges = mergeNoteSecondRanges(std::move(plan.noteRanges));
    return plan;
}

} // namespace OpenTune

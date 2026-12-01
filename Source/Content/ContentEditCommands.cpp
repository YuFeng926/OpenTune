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
    std::vector<NoteRangeSeconds> noteRanges,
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
    plan.noteRanges = std::move(noteRanges);
    std::vector<F0FrameRange> writes;
    for (const auto& range : mergeable) {
        // 计算区由 applyCorrectionToRange 内部扩 ±context 帧；写区 W 只覆盖请求段
        // 与相交手工段，两者都在这里各自只做一层，不再叠加扩区。
        const auto write = expandRangeToCoverWholeManualSegments(curve.getCorrectionSegments(), range);
        if (write.isEmpty())
            continue;
        scratch->applyCorrectionToRange(notes, range.startFrame, range.endFrameExclusive, pitchRatio,
                                        params.retuneSpeed, params.vibratoDepth, params.vibratoRate);
        writes.push_back(write);
    }
    if (writes.empty())
        return std::nullopt;
    plan.writes = mergeFrameRanges(std::move(writes));
    // 段与重接边界按合并后的写区各取一次，同一段不会被重复写入。
    for (const auto& write : plan.writes)
        for (auto piece : clipSegmentsToFrameRange(scratch->copyCorrectionSegments(),
                                                   write.startFrame, write.endFrameExclusive))
            plan.segments.push_back(std::move(piece));
    plan.joinAt = collectManualJoinBoundaries(curve.getCorrectionSegments(), plan.writes);

    // 发布视图 = 提交后曲线：以提交前曲线为基底，对每个写区替换为 scratch 落在这里的
    // 新段，再按登记边界重接。scratch 的 ±context 计算扩区只用于取段，不进入快照。
    auto committed = PitchCurve::fromSnapshot(before.pitchCurve);
    auto committedSegments = curve.getCorrectionSegments();
    for (const auto& write : plan.writes) {
        committedSegments = replaceSegmentsInFrameRange(
            committedSegments,
            clipSegmentsToFrameRange(plan.segments, write.startFrame, write.endFrameExclusive),
            write.startFrame,
            write.endFrameExclusive);
    }
    committed->replaceCorrectionSegments(
        joinCorrectionSegmentsAtBoundaries(std::move(committedSegments), plan.joinAt));
    plan.curve = committed->getSnapshot();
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
    const auto& displayedSegments = displayedCurve->getCorrectionSegments();
    // 写区 = 选区并集逐段扩展到完整覆盖相交手工段，再取并集：手工段整体穿过提交/撤销
    // 机器，不被范围边界切分成多段；重叠的扩展只产生一个写区，选区之外一帧不写。
    std::vector<F0FrameRange> expandedWrites;
    for (const auto& range : mergeFrameRanges(clipFrameRanges(ranges, static_cast<int>(displayedCurve->size()))))
        expandedWrites.push_back(expandRangeToCoverWholeManualSegments(displayedSegments, range));
    const auto writes = mergeFrameRanges(std::move(expandedWrites));
    if (writes.empty())
        return result;

    // 对并集各切一次段、各采一次重接边界：同一帧不会再被第二个写区重复插入。
    std::vector<PitchCorrectionSegment> writeSegments;
    for (const auto& write : writes)
        for (auto piece : clipSegmentsToFrameRange(allSegments, write.startFrame, write.endFrameExclusive))
            writeSegments.push_back(std::move(piece));
    const auto joinAt = collectManualJoinBoundaries(displayedSegments, writes);

    // 无实际变化短路（如纯手工段选区重算后逐值相同）：不产生空撤销条目与 dirty。
    // notes 在本操作不变，段内容逐值相等即整次提交无变化。
    const bool segmentsChanged = allSegments.size() != displayedSegments.size()
        || !std::equal(allSegments.begin(), allSegments.end(), displayedSegments.begin(),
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

    // 纯曲线提交：N 为空，不传音符；提交与撤销动作共用同一写区并集，音符域原样保留。
    std::vector<ContentEditRangeFrames> writeRanges;
    writeRanges.reserve(writes.size());
    for (const auto& write : writes)
        writeRanges.push_back({write.startFrame, write.endFrameExclusive});
    result.commit = commands->commitNotesAndSegmentsUndoableInRanges(
        key, {}, std::move(writeSegments), writeRanges, {}, description, joinAt);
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
        const F0FrameRange request{std::max(0, requested.startFrame),
                                   std::min(count, requested.endFrameExclusive)};
        if (request.isEmpty())
            continue;
        // 生成器请求段用请求帧界。
        auto generated = LegacyNoteGenerator::generate(
            f0.data(), count, nullptr, request.startFrame, request.endFrameExclusive,
            curve.getHopSize(), curve.getSampleRate(), params);
        if (!LegacyNoteGenerator::validate(generated))
            continue;

        // 生成音端点裁到请求段秒区：生成器末音 tailExtend 会越过段尾。
        const double requestEndSeconds = timeline.timeAtFrame(request.endFrameExclusive);
        std::vector<Note> bounded;
        bounded.reserve(generated.size());
        for (auto& note : generated) {
            note.endTime = std::min(note.endTime, requestEndSeconds);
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

        // 替换判定与 N 用最终写区（请求段扩到完整手绘段后的 W），与提交用的 W 是同一批；
        // 判定用帧体半开：帧体非空且与写区相交的旧音符被替换，帧空短音永不替换。
        const auto write = expandRangeToCoverWholeManualSegments(curve.getCorrectionSegments(), request);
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
        // 提交请求用请求帧界：planner 内部按同一规则扩成最终写区。
        plan.generatedRanges.push_back(request);
    }
    if (plan.generatedRanges.empty())
        return std::nullopt;

    // N = 自己算出的被替换旧音符秒区 ∪ 生成音秒区，显式交给 planner（不再按 W 反推）。
    const auto correction = planNoteCorrectionInRanges(
        snapshot, notes, plan.generatedRanges, plan.noteRanges, params);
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

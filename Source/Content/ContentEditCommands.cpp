#include "ContentEditCommands.h"
#include "ContentPatchGeometry.h"
#include "EditableContentSnapshot.h"
#include "../Utils/NoteGenerator.h"
#include "../Utils/ScaleSnap.h"
#include "../Utils/PitchUtils.h"
#include "../Utils/TuningConfig.h"
#include <algorithm>
#include <cmath>
#include <limits>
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
    auto generated = NoteGenerator::generate(curve, 0, count, params);

    const F0Timeline timeline = F0Timeline::forCurve(curve);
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

void ContentEditCommands::applyNoteValueEditsInPlace(
    std::vector<Note>& notes,
    const ContentNoteValueEditRequest& request,
    std::vector<std::size_t>& changedPositions)
{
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
        if (position >= notes.size())
            continue;
        auto& note = notes[position];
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
            changedPositions.push_back(position);
    }
}

ContentNoteValueEditPlan ContentEditCommands::planNoteValueEdit(
    std::vector<Note> notes,
    const ContentNoteValueEditRequest& request) const
{
    ContentNoteValueEditPlan plan;
    plan.notes = std::move(notes);
    applyNoteValueEditsInPlace(plan.notes, request, plan.changedPositions);
    return plan;
}

std::vector<ContentNoteChange> ContentEditCommands::contentNoteChanges(
    const std::vector<Note>& before,
    const std::vector<Note>& after,
    const std::vector<NoteRangeSeconds>& noteRanges)
{
    std::vector<ContentNoteChange> changes;
    if (noteRanges.empty())
        return changes;
    // 与提交 owner 同一判定：音符与提交区间按秒严格相交才算被替换。
    const auto overlaps = [&noteRanges](const Note& note) {
        return std::any_of(noteRanges.begin(), noteRanges.end(), [&note](const NoteRangeSeconds& range) {
            return note.endTime > range.startSeconds && note.startTime < range.endSeconds;
        });
    };
    std::vector<std::size_t> removed;
    std::vector<std::size_t> created;
    for (std::size_t i = 0; i < before.size(); ++i)
        if (overlaps(before[i]))
            removed.push_back(i);
    for (std::size_t i = 0; i < after.size(); ++i)
        if (overlaps(after[i]))
            created.push_back(i);
    if (removed.empty() && created.empty())
        return changes;

    const auto byStartTime = [](const std::vector<Note>& notes, std::vector<std::size_t> positions) {
        std::stable_sort(positions.begin(), positions.end(), [&notes](std::size_t a, std::size_t b) {
            return notes[a].startTime < notes[b].startTime
                || (notes[a].startTime == notes[b].startTime && notes[a].endTime < notes[b].endTime);
        });
        return positions;
    };
    if (removed.size() == created.size()) {
        // 同数量替换（逐值编辑）：两侧按起止时间排序后一一配对。
        const auto was = byStartTime(before, std::move(removed));
        const auto now = byStartTime(after, std::move(created));
        for (std::size_t i = 0; i < was.size(); ++i)
            changes.push_back({was[i], now[i]});
        return changes;
    }
    // 不同数量（整段重新生成）：被替换与被新建各自成条。
    for (const auto position : removed)
        changes.push_back({position, std::nullopt});
    for (const auto position : created)
        changes.push_back({std::nullopt, position});
    return changes;
}

std::vector<F0FrameRange> ContentEditCommands::noteFrameRanges(
    const PitchCurveSnapshot& curve,
    const std::vector<Note>& notes,
    const std::vector<std::size_t>& positions)
{
    const int count = static_cast<int>(curve.size());
    if (count <= 0)
        return {};
    const F0Timeline timeline = F0Timeline::forCurve(curve);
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

std::vector<std::size_t> ContentEditCommands::candidateNoteStorageIndicesForCorrection(
    const NoteIndex& notesIndex,
    const PitchCurveSnapshot& curve,
    int startFrame,
    int endFrameExclusive)
{
    const auto calc = PitchCurve::correctionCalculationRange(
        startFrame, endFrameExclusive, static_cast<int>(curve.size()));
    if (calc.isEmpty())
        return {};
    const F0Timeline timeline = F0Timeline::forCurve(curve);
    const double start = timeline.timeAtFrame(calc.startFrame);
    // 尾端 clamp：计算区开到曲线末尾时用 max double 覆盖其后所有音符的起点。
    const double end = calc.endFrameExclusive >= static_cast<int>(curve.size())
        ? std::numeric_limits<double>::max()
        : timeline.timeAtFrame(calc.endFrameExclusive);
    std::vector<std::size_t> positions;
    notesIndex.queryRange(start, end, positions);
    std::vector<std::size_t> storageIndices;
    storageIndices.reserve(positions.size());
    for (const auto position : positions)
        storageIndices.push_back(notesIndex.storageAt(position));
    return storageIndices;
}

std::optional<ContentCorrectionRangesPlan> ContentEditCommands::planNoteCorrectionInRanges(
    const EditableContentSnapshot& before,
    const std::vector<Note>& notes,
    const NoteIndex& notesIndex,
    const std::vector<F0FrameRange>& ranges,
    std::vector<NoteRangeSeconds> noteRanges,
    float followGlobalRetuneSpeed,
    const std::vector<std::size_t>& snapTargets)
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
    NoteCorrectionParams params;
    params.sourcePitchRatio = pitchRatio;
    params.followGlobalRetuneSpeed = followGlobalRetuneSpeed;
    if (!snapTargets.empty()) {
        // 按存储索引升序去重，snapshotForNote 用二分判定授权。
        params.snapTargets = snapTargets;
        std::sort(params.snapTargets.begin(), params.snapTargets.end());
        params.snapTargets.erase(
            std::unique(params.snapTargets.begin(), params.snapTargets.end()),
            params.snapTargets.end());
    }
    ContentCorrectionRangesPlan plan;
    plan.noteRanges = std::move(noteRanges);
    for (const auto& range : mergeable) {
        // 候选按每个 merged range 各自查询；计算区由 applyCorrectionToRange 内部
        // 扩 ±context 帧；写区仍是请求段。
        const auto candidates = candidateNoteStorageIndicesForCorrection(
            notesIndex, curve, range.startFrame, range.endFrameExclusive);
        scratch->applyCorrectionToRange(
            notes, candidates, range.startFrame, range.endFrameExclusive, params);
    }
    // 手工段整体穿过提交/撤销边界，不被写区切分。
    std::vector<F0FrameRange> expandedWrites;
    for (const auto& range : mergeable)
        expandedWrites.push_back(expandRangeToCoverWholeManualSegments(
            curve.getCorrectionSegments(), range));
    plan.writes = mergeFrameRanges(std::move(expandedWrites));
    // 段按写区各取一次，同一段不会被重复写入。
    const auto& scratchSegments = scratch->getSnapshot()->getCorrectionSegments();
    for (const auto& write : plan.writes)
        for (auto piece : clipSegmentsToFrameRange(scratchSegments,
                                                   write.startFrame, write.endFrameExclusive))
            plan.segments.push_back(std::move(piece));

    // 发布视图 = 提交后曲线：以提交前曲线为基底，对写区集合一次归并替换。
    // scratch 的 ±context 计算扩区只用于取段，不进入快照。
    auto committed = PitchCurve::fromSnapshot(before.pitchCurve);
    committed->replaceCorrectionSegments(replaceSegmentsInFrameRanges(
        curve.getCorrectionSegments(), plan.segments, plan.writes));
    plan.curve = committed->getSnapshot();
    return plan;
}

namespace {

bool sameSegmentContent(const PitchCorrectionSegment& left, const PitchCorrectionSegment& right)
{
    return left.startFrame == right.startFrame
        && left.endFrame == right.endFrame
        && left.source == right.source
        && left.f0Data == right.f0Data
        && left.baseF0Data == right.baseF0Data
        && left.parameterSnapshot.retuneSpeed == right.parameterSnapshot.retuneSpeed
        && left.parameterSnapshot.vibratoDepth == right.parameterSnapshot.vibratoDepth
        && left.parameterSnapshot.vibratoRate == right.parameterSnapshot.vibratoRate
        && left.parameterSnapshot.pitchDriftScale == right.parameterSnapshot.pitchDriftScale
        && left.parameterSnapshot.parametersAuthored == right.parameterSnapshot.parametersAuthored;
}

void setSegmentParameter(PitchCorrectionSegment::ParameterSnapshot& snapshot,
                         AudioEditingScheme::ParameterId id,
                         float value)
{
    switch (id) {
        case AudioEditingScheme::ParameterId::RetuneSpeed:
            snapshot.retuneSpeed = value;
            break;
        case AudioEditingScheme::ParameterId::VibratoDepth:
            snapshot.vibratoDepth = value;
            break;
        case AudioEditingScheme::ParameterId::VibratoRate:
            snapshot.vibratoRate = value;
            break;
        case AudioEditingScheme::ParameterId::NoteSplit:
            break;
    }
}

std::vector<float> recomputeManualSegmentData(const PitchCorrectionSegment& segment,
                                              const F0Timeline& timeline)
{
    const auto& base = segment.baseF0Data.size() == segment.f0Data.size()
        ? segment.baseF0Data
        : segment.f0Data;
    auto data = base;
    const float depth = segment.parameterSnapshot.vibratoDepth;
    const float rate = segment.parameterSnapshot.vibratoRate;
    if (depth <= 0.0f || rate <= 0.0f)
        return data;

    const double startSeconds = timeline.timeAtFrame(segment.startFrame);
    for (size_t i = 0; i < data.size(); ++i) {
        if (data[i] <= 0.0f)
            continue;
        const double timeSeconds = timeline.timeAtFrame(segment.startFrame + static_cast<int>(i));
        const float offset = (depth / 100.0f) * std::sin(
            2.0f * juce::MathConstants<float>::pi * rate
            * static_cast<float>(timeSeconds - startSeconds));
        data[i] = PitchUtils::midiToFreq(PitchUtils::freqToMidi(data[i]) + offset);
    }
    return data;
}

} // namespace

ContentFrameParameterBakeResult ContentEditCommands::commitSegmentParameterEdit(
    ContentEditCommands* commands,
    ContentKey key,
    std::shared_ptr<const PitchCurveSnapshot> displayedCurve,
    const std::vector<Note>& displayedNotes,
    const NoteIndex& displayedNotesIndex,
    const std::vector<F0FrameRange>& ranges,
    AudioEditingScheme::ParameterId parameterId,
    float value,
    float pitchRatio,
    const juce::String& description)
{
    ContentFrameParameterBakeResult result;
    if (displayedCurve == nullptr || parameterId == AudioEditingScheme::ParameterId::NoteSplit)
        return result;

    const int frameCount = static_cast<int>(displayedCurve->size());
    const auto selectedRanges = mergeFrameRanges(clipFrameRanges(ranges, frameCount));
    if (selectedRanges.empty())
        return result;

    std::vector<F0FrameRange> changedRanges;
    std::vector<PitchCorrectionSegment> writeSegments;
    const F0Timeline timeline = F0Timeline::forCurve(*displayedCurve);
    for (const auto& target : displayedCurve->getCorrectionSegments()) {
        if (std::none_of(selectedRanges.begin(), selectedRanges.end(),
                         [&target](const F0FrameRange& range) {
                             return halfOpenRangesOverlap(target.startFrame, target.endFrame,
                                                          range.startFrame, range.endFrameExclusive);
                         }))
            continue;

        result.status = ContentFrameParameterBakeResult::Status::NoChange;
        const bool manual = isManualCorrectionSource(target.source);
        if (manual && parameterId == AudioEditingScheme::ParameterId::RetuneSpeed)
            continue;
        if (!manual && target.source != PitchCorrectionSegment::Source::NoteBased)
            continue;

        auto updated = target;
        setSegmentParameter(updated.parameterSnapshot, parameterId, value);
        if (!manual)
            updated.parameterSnapshot.parametersAuthored = true;
        if (sameSegmentContent(updated, target))
            continue;

        if (manual) {
            updated.parameterSnapshot.parametersAuthored = false;
            updated.f0Data = recomputeManualSegmentData(updated, timeline);
            if (updated.baseF0Data.empty())
                updated.baseF0Data = target.f0Data;
            writeSegments.push_back(std::move(updated));
        } else {
            // 每段从同一展示快照独立复算，显式覆盖本段的整组参数。
            NoteCorrectionParams params;
            params.sourcePitchRatio = pitchRatio;
            params.explicitParameters = updated.parameterSnapshot;
            auto scratch = PitchCurve::fromSnapshot(displayedCurve);
            const auto candidates = candidateNoteStorageIndicesForCorrection(
                displayedNotesIndex, *displayedCurve, target.startFrame, target.endFrame);
            scratch->applyCorrectionToRange(displayedNotes, candidates, target.startFrame, target.endFrame, params);
            auto replacements = clipSegmentsToFrameRange(
                scratch->copyCorrectionSegments(), target.startFrame, target.endFrame);
            replacements.erase(
                std::remove_if(replacements.begin(), replacements.end(),
                               [](const PitchCorrectionSegment& segment) {
                                   return segment.source != PitchCorrectionSegment::Source::NoteBased;
                               }),
                replacements.end());
            if (replacements.empty()
                || (replacements.size() == 1 && sameSegmentContent(replacements.front(), target)))
                continue;
            for (auto& piece : replacements)
                writeSegments.push_back(std::move(piece));
        }
        changedRanges.push_back({target.startFrame, target.endFrame});
    }

    if (changedRanges.empty())
        return result;

    const auto writes = mergeFrameRanges(std::move(changedRanges));
    result.status = ContentFrameParameterBakeResult::Status::CommitFailed;
    if (commands == nullptr || !key.isValid())
        return result;

    result.commit = commands->commitNotesAndSegmentsUndoableInRanges(
        key, {}, std::move(writeSegments), writes, {}, description);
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

    const F0Timeline timeline = F0Timeline::forCurve(curve);
    const float tuningHz = TuningConfig::currentTuningHz();
    auto notes = snapshot.notes;
    ContentAutoTuneRangesPlan plan;

    // 逐区生成：按请求顺序处理每个区间，相邻或重叠请求不合并，
    // 生成结果与逐次执行单区请求一致。没有生成音符就没有参数载体，
    // 不写任何 F0。
    for (const auto& requested : ranges) {
        const F0FrameRange request{std::max(0, requested.startFrame),
                                   std::min(count, requested.endFrameExclusive)};
        if (request.isEmpty())
            continue;
        // 生成器请求段用请求帧界。
        auto generated = NoteGenerator::generate(
            curve, request.startFrame, request.endFrameExclusive, params);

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
        auto quantize = scaleSnap.value_or(ScaleSnapConfig{});
        quantize.applyToNotes(bounded, tuningHz);
        auto normalized = normalizeStoredNotes(std::move(bounded));
        if (normalized.empty())
            continue;

        // 替换判定用请求段本身作为写区，与提交用的 W 是同一批；判定用帧体半开：
        // 帧体非空且与写区相交的旧音符被替换，帧空短音永不替换。
        std::vector<Note> kept;
        std::vector<Note> replaced;
        kept.reserve(notes.size());
        for (const auto& note : notes) {
            if (noteBodyIntersectsWrites(note, timeline, std::vector<F0FrameRange>{request}))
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
        // 提交请求用请求帧界：写区就是请求段本身。
        plan.generatedRanges.push_back(request);
    }
    if (plan.generatedRanges.empty())
        return std::nullopt;

    plan.notes = std::move(notes);
    // N = 自己算出的被替换旧音符秒区 ∪ 生成音秒区，显式交给 planner（不再按 W 反推）。
    // plan.notes 已按存储顺序排好，本地构建与之一致的读索引供候选查询。
    const auto noteIndex = NoteIndex::build(plan.notes);
    const auto correction = planNoteCorrectionInRanges(
        snapshot, plan.notes, noteIndex, plan.generatedRanges, plan.noteRanges, params.retuneSpeed);
    if (correction) {
        plan.segments = correction->segments;
        plan.writes = correction->writes;
    }
    plan.writes = mergeFrameRanges(std::move(plan.writes));
    plan.noteRanges = mergeNoteSecondRanges(std::move(plan.noteRanges));
    if (plan.segments.empty())
        return std::nullopt;
    return plan;
}

} // namespace OpenTune

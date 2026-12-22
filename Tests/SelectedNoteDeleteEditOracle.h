#pragma once

// AP-05 旧实现参考（来自 HEAD f8b8dd4d 的 SelectedNoteDeleteEdit.cpp 全文与逐写区差分循环）。
// 仅供 Tests/ 对拍使用，生产代码不可达。旧控制流（if/continue/顺序与
// mergeFrameRanges(writes) 步骤）原样保留，不用新实现拼接。

#include "Content/ContentPatchGeometry.h"
#include "Content/EditableContentSnapshot.h"
#include "Utils/F0Timeline.h"
#include "Utils/PitchCurve.h"
#include "Utils/SelectedNoteDeleteEdit.h"

#include <algorithm>
#include <utility>
#include <vector>

namespace OpenTune::TestSupport {

namespace SelectedNoteDeleteOracleDetail {

// HEAD SelectedNoteDeleteEdit.cpp 匿名命名空间辅助函数的原文。
inline SelectedNoteTopologyDelete makeTopologyDelete(
    const std::vector<Note>& afterNotes,
    double startSeconds,
    double endSeconds)
{
    SelectedNoteTopologyDelete edit;
    const NoteRangeSeconds affectedRange{ startSeconds, endSeconds };
    edit.afterPatch.affectedRange = affectedRange;
    edit.afterPatch.afterNotesInRange = filterNotesToRange(afterNotes, startSeconds, endSeconds);
    return edit;
}

inline bool hasSupportAtFrame(int frame,
                              const std::vector<Note>& remainingNotes,
                              const std::vector<PitchCorrectionSegment>& manualSegments,
                              const F0Timeline& timeline,
                              int contextFrames,
                              bool notesPrimary)
{
    for (const auto& segment : manualSegments) {
        if (frame >= segment.startFrame && frame < segment.endFrame)
            return true;
    }
    for (const auto& note : remainingNotes) {
        const auto body = noteFrameBody(note, timeline);
        if (body.isEmpty())
            continue;
        // OpenDyne 的 F0 是音符 blob 的一部分：只保留剩余音符帧体内的曲线。
        // OpenTune 额外保留音符周围的连接带，供跨音符过渡使用。
        const int supportStart = notesPrimary ? body.startFrame : body.startFrame - contextFrames;
        const int supportEnd = notesPrimary ? body.endFrameExclusive : body.endFrameExclusive + contextFrames;
        if (frame >= supportStart && frame < supportEnd)
            return true;
    }
    return false;
}

inline std::vector<PitchCorrectionSegment> keepSupportedPieces(
    const std::vector<PitchCorrectionSegment>& segments,
    const std::vector<Note>& remainingNotes,
    const std::vector<PitchCorrectionSegment>& manualSegments,
    const F0Timeline& timeline,
    int writeStart,
    int writeEnd,
    bool notesPrimary)
{
    std::vector<PitchCorrectionSegment> kept;
    const int contextFrames = PitchCurve::getCorrectedF0BoundaryContextFrames() * 2;
    for (const auto& piece : clipSegmentsToFrameRange(segments, writeStart, writeEnd)) {
        if (isManualCorrectionSource(piece.source)) {
            kept.push_back(piece);
            continue;
        }

        int runStart = -1;
        auto flush = [&](int endFrame) {
            if (runStart >= 0 && endFrame > runStart)
                kept.push_back(sliceCorrectionSegment(piece, runStart, endFrame));
            runStart = -1;
        };
        for (int frame = piece.startFrame; frame < piece.endFrame; ++frame) {
            if (hasSupportAtFrame(frame, remainingNotes, manualSegments, timeline,
                                  contextFrames, notesPrimary)) {
                if (runStart < 0)
                    runStart = frame;
            } else {
                flush(frame);
            }
        }
        flush(piece.endFrame);
    }
    return kept;
}

} // namespace SelectedNoteDeleteOracleDetail

// HEAD SelectedNoteDeleteEdit.cpp 的旧 sameSegment：逐字段比较（含 baseF0Data、参数快照与授权位）。
inline bool oracleSameSegment(const PitchCorrectionSegment& left, const PitchCorrectionSegment& right)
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

// HEAD SelectedNoteDeleteEdit.cpp 的旧逐写区差分循环（先裁切 before/after，再按大小与
// sameSegment 逐值比较；保留写区的 after 切片与写区分别收集，最后 mergeFrameRanges(writes)）。
// 不合并控制流、不使用新的 changedSegmentWrites。
inline SegmentWriteDiff oracleChangedSegmentWrites(
    const std::vector<PitchCorrectionSegment>& beforeSegments,
    const std::vector<PitchCorrectionSegment>& afterSegments,
    const std::vector<F0FrameRange>& writes)
{
    SegmentWriteDiff diff;
    for (const auto& write : writes) {
        auto beforePieces = clipSegmentsToFrameRange(
            beforeSegments, write.startFrame, write.endFrameExclusive);
        auto afterPieces = clipSegmentsToFrameRange(
            afterSegments, write.startFrame, write.endFrameExclusive);
        if (beforePieces.size() != afterPieces.size()
            || !std::equal(beforePieces.begin(), beforePieces.end(), afterPieces.begin(),
                           oracleSameSegment)) {
            diff.segments.insert(diff.segments.end(),
                                 std::make_move_iterator(afterPieces.begin()),
                                 std::make_move_iterator(afterPieces.end()));
            diff.writes.push_back(write);
        }
    }
    diff.writes = mergeFrameRanges(std::move(diff.writes));
    return diff;
}

// HEAD SelectedNoteDeleteEdit.cpp 的 planSelectedNoteDelete 全文（仅将旧 sameSegment
// 调用点命名为 oracleSameSegment，其余控制流原样保留）。
inline SelectedNoteDeletePlan oraclePlanSelectedNoteDelete(
    const EditableContentSnapshot& snapshot,
    const std::vector<int>& selectedNoteIndices,
    uint64_t expectedNotesRevision,
    bool notesPrimary)
{
    using namespace SelectedNoteDeleteOracleDetail;

    SelectedNoteDeletePlan plan;
    if (snapshot.notesRevision != expectedNotesRevision) {
        plan.status = SelectedNoteDeleteStatus::StaleRevision;
        return plan;
    }
    if (selectedNoteIndices.empty())
        return plan;

    for (const int index : selectedNoteIndices) {
        if (index < 0 || static_cast<size_t>(index) >= snapshot.notes.size()) {
            plan.status = SelectedNoteDeleteStatus::InvalidSelection;
            return plan;
        }
    }

    std::vector<char> deleteMask(snapshot.notes.size(), 0);
    double startSeconds = snapshot.notes[static_cast<size_t>(selectedNoteIndices.front())].startTime;
    double endSeconds = snapshot.notes[static_cast<size_t>(selectedNoteIndices.front())].endTime;
    for (const int index : selectedNoteIndices) {
        deleteMask[static_cast<size_t>(index)] = 1;
        const auto& note = snapshot.notes[static_cast<size_t>(index)];
        startSeconds = std::min(startSeconds, note.startTime);
        endSeconds = std::max(endSeconds, note.endTime);
    }

    std::vector<Note> afterNotes;
    for (size_t index = 0; index < snapshot.notes.size(); ++index) {
        if (!deleteMask[index])
            afterNotes.push_back(snapshot.notes[index]);
    }

    plan.edit = makeTopologyDelete(afterNotes, startSeconds, endSeconds);
    plan.status = SelectedNoteDeleteStatus::Ready;

    if (snapshot.pitchCurve == nullptr
        || snapshot.pitchCurve->getCorrectionSegments().empty())
        return plan;

    const F0Timeline timeline = F0Timeline::forCurve(*snapshot.pitchCurve);
    if (timeline.isEmpty())
        return plan;

    const auto& displayedSegments = snapshot.pitchCurve->getCorrectionSegments();
    std::vector<F0FrameRange> affectedRanges;
    const int nearContext = PitchCurve::getCorrectedF0BoundaryContextFrames() * 2;
    for (const int index : selectedNoteIndices) {
        const auto body = noteFrameBody(snapshot.notes[static_cast<size_t>(index)], timeline);
        if (body.isEmpty())
            continue;
        affectedRanges.push_back({
            std::max(0, body.startFrame - nearContext),
            std::min(static_cast<int>(snapshot.pitchCurve->size()),
                     body.endFrameExclusive + nearContext)
        });
    }
    if (affectedRanges.empty())
        return plan;

    // 手工段整体穿过清理边界：写区扩到整段，避免把一笔手绘切成两段。
    std::vector<F0FrameRange> expandedRanges;
    for (const auto& range : affectedRanges)
        expandedRanges.push_back(expandRangeToCoverWholeManualSegments(displayedSegments, range));
    affectedRanges = mergeFrameRanges(std::move(expandedRanges));

    std::vector<PitchCorrectionSegment> manualSegments;
    for (const auto& segment : displayedSegments)
        if (isManualCorrectionSource(segment.source))
            manualSegments.push_back(segment);

    std::vector<PitchCorrectionSegment> replacements;
    for (const auto& write : affectedRanges) {
        auto replacement = keepSupportedPieces(
            displayedSegments, afterNotes, manualSegments, timeline,
            write.startFrame, write.endFrameExclusive, notesPrimary);
        for (auto& piece : replacement)
            replacements.push_back(std::move(piece));
    }
    std::vector<PitchCorrectionSegment> afterSegments =
        replaceSegmentsInFrameRanges(displayedSegments, replacements, affectedRanges);

    for (const auto& write : affectedRanges) {
        auto beforePieces = clipSegmentsToFrameRange(
            displayedSegments, write.startFrame, write.endFrameExclusive);
        auto afterPieces = clipSegmentsToFrameRange(
            afterSegments, write.startFrame, write.endFrameExclusive);
        if (beforePieces.size() != afterPieces.size()
            || !std::equal(beforePieces.begin(), beforePieces.end(), afterPieces.begin(),
                           oracleSameSegment)) {
            plan.afterSegments.insert(plan.afterSegments.end(),
                                      std::make_move_iterator(afterPieces.begin()),
                                      std::make_move_iterator(afterPieces.end()));
            plan.writes.push_back(write);
        }
    }

    plan.writes = mergeFrameRanges(std::move(plan.writes));
    plan.pitchCurveEdited = !plan.writes.empty();
    return plan;
}

} // namespace OpenTune::TestSupport

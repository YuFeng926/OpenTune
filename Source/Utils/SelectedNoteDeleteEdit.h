#pragma once

#include "Content/ContentEditCommands.h"
#include "F0Timeline.h"
#include <cstdint>
#include <memory>
#include <variant>
#include <vector>

namespace OpenTune {

struct EditableContentSnapshot;

enum class SelectedNoteDeleteStatus
{
    Ready,
    Applied,
    NoTarget,
    StaleRevision,
    InvalidSelection,
    Failed
};

struct SelectedNoteTopologyDelete
{
    ContentNoteRangePatch beforePatch;
    ContentNoteRangePatch afterPatch;
};

struct SelectedNotePitchCurveDelete
{
    // 写区列表：每个被删音符各自的帧体（已归并），不取首尾包络。
    std::vector<F0FrameRange> writes;
    std::vector<Note> beforeNotes;
    std::vector<Note> afterNotes;
    std::vector<PitchCorrectionSegment> beforeSegments;
    std::vector<PitchCorrectionSegment> afterSegments;
    std::vector<NoteRangeSeconds> noteRanges;
};

struct SelectedNoteDeletePlan
{
    SelectedNoteDeleteStatus status = SelectedNoteDeleteStatus::NoTarget;
    std::variant<std::monostate, SelectedNoteTopologyDelete, SelectedNotePitchCurveDelete> edit;
};

struct SelectedNoteDeleteResult
{
    SelectedNoteDeleteStatus status = SelectedNoteDeleteStatus::Failed;
    ContentCommitSnapshot contentSnapshot;
    std::vector<Note> beforeNotes;
    F0FrameRange affectedRange;
    bool pitchCurveEdited = false;
};

SelectedNoteDeletePlan planSelectedNoteDelete(
    const EditableContentSnapshot& snapshot,
    const std::vector<int>& selectedNoteIndices,
    uint64_t expectedNotesRevision);

} // namespace OpenTune

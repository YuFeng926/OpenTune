#pragma once

#include "Content/ContentEditCommands.h"
#include <cstdint>
#include <memory>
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

struct SelectedNoteDeletePlan
{
    SelectedNoteDeleteStatus status = SelectedNoteDeleteStatus::NoTarget;
    SelectedNoteTopologyDelete edit;
};

struct SelectedNoteDeleteResult
{
    SelectedNoteDeleteStatus status = SelectedNoteDeleteStatus::Failed;
    ContentCommitSnapshot contentSnapshot;
    std::vector<Note> beforeNotes;
};

SelectedNoteDeletePlan planSelectedNoteDelete(
    const EditableContentSnapshot& snapshot,
    const std::vector<int>& selectedNoteIndices,
    uint64_t expectedNotesRevision);

} // namespace OpenTune

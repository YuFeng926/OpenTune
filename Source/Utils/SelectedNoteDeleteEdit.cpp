#include "SelectedNoteDeleteEdit.h"
#include "Content/ContentPatchGeometry.h"
#include "Content/EditableContentSnapshot.h"
#include <algorithm>

namespace OpenTune {
namespace {

SelectedNoteTopologyDelete makeTopologyDelete(
    const std::vector<Note>& beforeNotes,
    const std::vector<Note>& afterNotes,
    double startSeconds,
    double endSeconds)
{
    SelectedNoteTopologyDelete edit;
    edit.beforePatch.affectedRange = { startSeconds, endSeconds };
    edit.afterPatch.affectedRange = edit.beforePatch.affectedRange;
    edit.beforePatch.afterNotesInRange = filterNotesToRange(beforeNotes, startSeconds, endSeconds);
    edit.afterPatch.afterNotesInRange = filterNotesToRange(afterNotes, startSeconds, endSeconds);
    return edit;
}

} // namespace

SelectedNoteDeletePlan planSelectedNoteDelete(
    const EditableContentSnapshot& snapshot,
    const std::vector<int>& selectedNoteIndices,
    uint64_t expectedNotesRevision)
{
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

    // N = 被删音符秒区：删除永远由秒区标识，帧空短音也能被删除。
    plan.status = SelectedNoteDeleteStatus::Ready;
    plan.edit = makeTopologyDelete(snapshot.notes, afterNotes, startSeconds, endSeconds);
    return plan;
}

} // namespace OpenTune

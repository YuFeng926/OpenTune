#include "SelectedNoteDeleteEdit.h"
#include "Content/ContentPatchGeometry.h"
#include "Content/EditableContentSnapshot.h"
#include "PitchCurve.h"
#include <algorithm>
#include <utility>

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

    if (snapshot.pitchCurve != nullptr) {
        const auto& curveSnapshot = snapshot.pitchCurve;
        const F0Timeline timeline(curveSnapshot->getHopSize(), curveSnapshot->getSampleRate(),
                                  static_cast<int>(curveSnapshot->size()));
        std::vector<ContentEditRangeFrames> writes;
        std::vector<NoteRangeSeconds> noteRanges;
        if (!timeline.isEmpty()) {
            std::vector<std::size_t> positions;
            positions.reserve(selectedNoteIndices.size());
            for (const int index : selectedNoteIndices)
                positions.push_back(static_cast<std::size_t>(index));
            const auto scope = scopeForNotes(timeline, snapshot.notes, positions);
            writes = scope.writes;
            noteRanges.reserve(positions.size());
            for (const auto position : positions) {
                const auto& note = snapshot.notes[position];
                noteRanges.push_back({note.startTime, note.endTime});
            }
        }

        if (!writes.empty()) {
            F0FrameRange affectedRange{writes.front().startFrame, writes.front().endFrameExclusive};
            auto scratchCurve = PitchCurve::fromSnapshot(curveSnapshot);
            auto clearedSnapshot = curveSnapshot;
            for (const auto& write : writes) {
                affectedRange.startFrame = std::min(affectedRange.startFrame, write.startFrame);
                affectedRange.endFrameExclusive = std::max(affectedRange.endFrameExclusive,
                                                            write.endFrameExclusive);
                clearedSnapshot = scratchCurve->clearCorrectionRange(
                    write.startFrame, write.endFrameExclusive);
            }

            SelectedNotePitchCurveDelete edit;
            edit.affectedRange = affectedRange;
            edit.writes = std::move(writes);
            edit.noteRanges = std::move(noteRanges);
            edit.afterNotes = std::move(afterNotes);
            edit.afterSegments = clearedSnapshot->getCorrectionSegments();
            plan.status = SelectedNoteDeleteStatus::Ready;
            plan.edit = std::move(edit);
            return plan;
        }
    }

    plan.status = SelectedNoteDeleteStatus::Ready;
    plan.edit = makeTopologyDelete(snapshot.notes, afterNotes, startSeconds, endSeconds);
    return plan;
}

} // namespace OpenTune

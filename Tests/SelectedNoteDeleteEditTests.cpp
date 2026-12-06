#include "ContentEditCommandsStub.h"
#include "Content/EditableContentSnapshot.h"
#include "Utils/PianoRollEditAction.h"
#include "Utils/SelectedNoteDeleteEdit.h"
#include <iostream>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

namespace {

using namespace OpenTune;
using namespace OpenTune::TestSupport;

Note makeNote(const F0Timeline& timeline, int startFrame, int endFrameExclusive, float pitch)
{
    Note note;
    note.startTime = timeline.timeAtFrame(startFrame);
    note.endTime = timeline.timeAtFrame(endFrameExclusive);
    note.pitch = pitch;
    note.originalPitch = pitch;
    return note;
}

bool sameNote(const Note& left, const Note& right)
{
    return left.startTime == right.startTime
        && left.endTime == right.endTime
        && left.pitch == right.pitch
        && left.originalPitch == right.originalPitch
        && left.dirty == right.dirty
        && left.eq == right.eq;
}

bool sameNotes(const std::vector<Note>& left, const std::vector<Note>& right)
{
    if (left.size() != right.size())
        return false;
    for (size_t i = 0; i < left.size(); ++i) {
        if (!sameNote(left[i], right[i]))
            return false;
    }
    return true;
}

bool sameNoteRanges(const std::vector<NoteRangeSeconds>& left,
                    const std::vector<NoteRangeSeconds>& right)
{
    if (left.size() != right.size())
        return false;
    for (std::size_t i = 0; i < left.size(); ++i) {
        if (left[i].startSeconds != right[i].startSeconds
            || left[i].endSeconds != right[i].endSeconds)
            return false;
    }
    return true;
}

EditableContentSnapshot makeSnapshot(bool withCurve)
{
    EditableContentSnapshot snapshot;
    snapshot.notesRevision = 12;
    const F0Timeline timeline(10, 1000.0, 100);
    auto first = makeNote(timeline, 10, 20, 220.0f);
    first.dirty = true;
    auto middle = makeNote(timeline, 22, 30, 246.94f);
    middle.dirty = true;
    auto third = makeNote(timeline, 40, 50, 261.63f);
    third.dirty = true;
    auto last = makeNote(timeline, 52, 60, 293.66f);
    snapshot.notes = { first, middle, third, last };

    if (withCurve) {
        std::vector<float> originalF0(100, 220.0f);
        std::vector<float> originalEnergy(100, 1.0f);
        std::vector<float> correctedF0(70);
        for (size_t i = 0; i < correctedF0.size(); ++i)
            correctedF0[i] = 300.0f + static_cast<float>(i);
        PitchCorrectionSegment segment(
            0, 70, std::move(correctedF0), PitchCorrectionSegment::Source::HandDraw);
        snapshot.pitchCurve = std::make_shared<const PitchCurveSnapshot>(
            std::move(originalF0), std::move(originalEnergy),
            std::vector<PitchCorrectionSegment>{ std::move(segment) }, 10, 1000.0);
    }
    return snapshot;
}

// 删除只改音符拓扑：计划里没有曲线写区/段补丁，F0 曲线保持原样。
bool checkTopologyDelete()
{
    const auto snapshot = makeSnapshot(true);
    const auto plan = planSelectedNoteDelete(snapshot, { 0, 2 }, snapshot.notesRevision);
    const auto& edit = plan.edit;
    if (plan.status != SelectedNoteDeleteStatus::Ready
        || edit.beforePatch.affectedRange.startSeconds != snapshot.notes[0].startTime
        || edit.beforePatch.affectedRange.endSeconds != snapshot.notes[2].endTime
        || edit.beforePatch.afterNotesInRange.size() != 3
        || !sameNotes(edit.beforePatch.afterNotesInRange,
                      { snapshot.notes[0], snapshot.notes[1], snapshot.notes[2] })
        || edit.afterPatch.afterNotesInRange.size() != 1
        || !sameNote(edit.afterPatch.afterNotesInRange[0], snapshot.notes[1]))
        return false;

    const auto finalNotes = mergeNotesRange(
        snapshot.notes, edit.afterPatch.affectedRange, edit.afterPatch.afterNotesInRange);
    return sameNotes(finalNotes, { snapshot.notes[1], snapshot.notes[3] });
}

bool checkOrphanedCorrectionIsPruned()
{
    EditableContentSnapshot snapshot;
    snapshot.notesRevision = 3;
    const F0Timeline timeline(10, 1000.0, 100);
    auto keep = makeNote(timeline, 40, 50, 220.0f);
    auto remove = makeNote(timeline, 10, 20, 246.94f);
    snapshot.notes = { remove, keep };

    std::vector<float> originalF0(100, 220.0f);
    std::vector<float> originalEnergy(100, 1.0f);
    PitchCorrectionSegment segment(
        10, 20, std::vector<float>(10, 300.0f),
        PitchCorrectionSegment::Source::NoteBased);
    snapshot.pitchCurve = std::make_shared<const PitchCurveSnapshot>(
        std::move(originalF0), std::move(originalEnergy),
        std::vector<PitchCorrectionSegment>{segment}, 10, 1000.0);

    const auto plan = planSelectedNoteDelete(snapshot, {0}, snapshot.notesRevision);
    return plan.status == SelectedNoteDeleteStatus::Ready
        && plan.pitchCurveEdited
        && plan.writes.size() == 1
        && plan.writes[0].startFrame == 0
        && plan.writes[0].endFrameExclusive == 36
        && plan.afterSegments.empty();
}

bool checkNotesPrimaryDeleteClearsCorrection()
{
    EditableContentSnapshot snapshot;
    snapshot.notesRevision = 5;
    const F0Timeline timeline(10, 1000.0, 100);
    auto remove = makeNote(timeline, 10, 20, 220.0f);
    auto keep = makeNote(timeline, 40, 50, 246.94f);
    snapshot.notes = { remove, keep };

    std::vector<float> originalF0(100, 220.0f);
    std::vector<float> originalEnergy(100, 1.0f);
    PitchCorrectionSegment segment(
        10, 20, std::vector<float>(10, 300.0f),
        PitchCorrectionSegment::Source::NoteBased);
    snapshot.pitchCurve = std::make_shared<const PitchCurveSnapshot>(
        std::move(originalF0), std::move(originalEnergy),
        std::vector<PitchCorrectionSegment>{segment}, 10, 1000.0);

    const auto plan = planSelectedNoteDelete(snapshot, {0}, snapshot.notesRevision, true);
    return plan.status == SelectedNoteDeleteStatus::Ready
        && plan.pitchCurveEdited
        && plan.writes.size() == 1
        && plan.afterSegments.empty();
}

bool checkNotesPrimaryKeepsNeighbourBlobF0()
{
    EditableContentSnapshot snapshot;
    snapshot.notesRevision = 6;
    const F0Timeline timeline(10, 1000.0, 100);
    auto remove = makeNote(timeline, 10, 20, 220.0f);
    auto neighbour = makeNote(timeline, 22, 30, 246.94f);
    snapshot.notes = { remove, neighbour };

    std::vector<float> originalF0(100, 220.0f);
    std::vector<float> originalEnergy(100, 1.0f);
    PitchCorrectionSegment removedSegment(
        10, 20, std::vector<float>(10, 300.0f),
        PitchCorrectionSegment::Source::NoteBased);
    PitchCorrectionSegment neighbourSegment(
        22, 30, std::vector<float>(8, 320.0f),
        PitchCorrectionSegment::Source::NoteBased);
    snapshot.pitchCurve = std::make_shared<const PitchCurveSnapshot>(
        std::move(originalF0), std::move(originalEnergy),
        std::vector<PitchCorrectionSegment>{removedSegment, neighbourSegment}, 10, 1000.0);

    const auto plan = planSelectedNoteDelete(snapshot, {0}, snapshot.notesRevision, true);
    return plan.status == SelectedNoteDeleteStatus::Ready
        && plan.pitchCurveEdited
        && plan.writes.size() == 1
        && plan.writes[0].startFrame == 0
        && plan.writes[0].endFrameExclusive == 36
        && plan.afterSegments.size() == 1
        && plan.afterSegments[0].startFrame == 22
        && plan.afterSegments[0].endFrame == 30
        && plan.afterSegments[0].source == PitchCorrectionSegment::Source::NoteBased;
}

bool checkNearbyRemainingNoteKeepsConnection()
{
    EditableContentSnapshot snapshot;
    snapshot.notesRevision = 4;
    const F0Timeline timeline(10, 1000.0, 100);
    auto remove = makeNote(timeline, 10, 20, 220.0f);
    auto near = makeNote(timeline, 22, 30, 246.94f);
    snapshot.notes = { remove, near };

    std::vector<float> originalF0(100, 220.0f);
    std::vector<float> originalEnergy(100, 1.0f);
    PitchCorrectionSegment segment(
        10, 20, std::vector<float>(10, 300.0f),
        PitchCorrectionSegment::Source::NoteBased);
    snapshot.pitchCurve = std::make_shared<const PitchCurveSnapshot>(
        std::move(originalF0), std::move(originalEnergy),
        std::vector<PitchCorrectionSegment>{segment}, 10, 1000.0);

    const auto plan = planSelectedNoteDelete(snapshot, {0}, snapshot.notesRevision);
    return plan.status == SelectedNoteDeleteStatus::Ready
        && !plan.pitchCurveEdited
        && plan.writes.empty();
}

bool checkNoTargetAndInvalidInput()
{
    const auto snapshot = makeSnapshot(false);
    return planSelectedNoteDelete(snapshot, {}, snapshot.notesRevision).status
               == SelectedNoteDeleteStatus::NoTarget
        && planSelectedNoteDelete(snapshot, { 0 }, snapshot.notesRevision + 1).status
               == SelectedNoteDeleteStatus::StaleRevision
        && planSelectedNoteDelete(snapshot, { 0, 8 }, snapshot.notesRevision).status
               == SelectedNoteDeleteStatus::InvalidSelection
        && planSelectedNoteDelete(snapshot, { -1 }, snapshot.notesRevision).status
               == SelectedNoteDeleteStatus::InvalidSelection;
}

class RecordingCommands final : public ContentEditCommandsStub
{
public:
    struct NoteCommit
    {
        ContentKey key;
        std::vector<Note> notes;
        std::vector<PitchCorrectionSegment> segments;
        std::vector<ContentEditRangeFrames> writes;
        std::vector<NoteRangeSeconds> noteRanges;
    };

    ContentKey lastKey;
    std::vector<NoteCommit> noteCommits;

    ContentCommitSnapshot commitNotesAndSegmentsInRanges(
        ContentKey key, std::vector<Note> notes,
        std::vector<PitchCorrectionSegment> segments,
        const std::vector<ContentEditRangeFrames>& writes,
        std::vector<NoteRangeSeconds> noteRanges) override
    {
        lastKey = key;
        noteCommits.push_back({ key, std::move(notes), std::move(segments), writes,
                                std::move(noteRanges) });
        return {};
    }
};

// 删除的撤销补丁是纯音符重放：无曲线写区、无曲线段，撤销只恢复音符。
bool checkUndoActionsUseBoundKey()
{
    const ContentKey key{ DomainKind::StandaloneClip, 91, 4 };
    auto commands = std::make_shared<RecordingCommands>();
    const auto snapshot = makeSnapshot(true);
    const auto plan = planSelectedNoteDelete(snapshot, { 0, 2 }, snapshot.notesRevision);
    const auto& edit = plan.edit;
    const std::vector<NoteRangeSeconds> noteRanges{ edit.afterPatch.affectedRange };

    PianoRollEditAction noteAction(
        commands, key, "Delete note",
        edit.beforePatch.afterNotesInRange, edit.afterPatch.afterNotesInRange,
        std::vector<PitchCorrectionSegment>{}, std::vector<PitchCorrectionSegment>{},
        std::vector<ContentEditRangeFrames>{}, noteRanges, noteRanges);

    noteAction.undo();
    if (commands->lastKey != key || commands->noteCommits.size() != 1)
        return false;
    const auto& undoCommit = commands->noteCommits.back();
    if (!undoCommit.segments.empty() || !undoCommit.writes.empty()
        || !sameNotes(undoCommit.notes, edit.beforePatch.afterNotesInRange)
        || !sameNoteRanges(undoCommit.noteRanges, noteRanges))
        return false;

    noteAction.redo();
    if (commands->lastKey != key || commands->noteCommits.size() != 2)
        return false;
    const auto& redoCommit = commands->noteCommits.back();
    return redoCommit.segments.empty()
        && redoCommit.writes.empty()
        && sameNotes(redoCommit.notes, edit.afterPatch.afterNotesInRange)
        && sameNoteRanges(redoCommit.noteRanges, noteRanges);
}

} // namespace

int main()
{
    if (!checkTopologyDelete()) {
        std::cerr << "Selected-note topology delete failed\n";
        return 1;
    }
    if (!checkOrphanedCorrectionIsPruned()) {
        std::cerr << "Selected-note delete orphaned correction pruning failed\n";
        return 1;
    }
    if (!checkNotesPrimaryDeleteClearsCorrection()) {
        std::cerr << "Selected-note delete notes-primary correction clearing failed\n";
        return 1;
    }
    if (!checkNotesPrimaryKeepsNeighbourBlobF0()) {
        std::cerr << "Selected-note delete notes-primary neighbour blob lost F0\n";
        return 1;
    }
    if (!checkNearbyRemainingNoteKeepsConnection()) {
        std::cerr << "Selected-note delete nearby-note support failed\n";
        return 1;
    }
    if (!checkNoTargetAndInvalidInput()) {
        std::cerr << "Selected-note delete target validation failed\n";
        return 1;
    }
    if (!checkUndoActionsUseBoundKey()) {
        std::cerr << "Selected-note delete undo/redo failed\n";
        return 1;
    }
    return 0;
}

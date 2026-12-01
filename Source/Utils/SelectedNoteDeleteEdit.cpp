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

    // N = 被删音符秒区：删除永远由秒区标识，帧空短音也能被删除。
    std::vector<NoteRangeSeconds> noteRanges;
    noteRanges.reserve(selectedNoteIndices.size());
    for (const int index : selectedNoteIndices) {
        const auto& note = snapshot.notes[static_cast<size_t>(index)];
        noteRanges.push_back({note.startTime, note.endTime});
    }

    if (snapshot.pitchCurve != nullptr) {
        const auto& curveSnapshot = snapshot.pitchCurve;
        const F0Timeline timeline(curveSnapshot->getHopSize(), curveSnapshot->getSampleRate(),
                                  static_cast<int>(curveSnapshot->size()));
        std::vector<F0FrameRange> correctionClearRanges;
        if (!timeline.isEmpty()) {
            // 清除区用音符帧体（两端 exclusiveFrameAt）：帧空短音没有帧体，
            // 不产生清除区，也不扩到邻居帧。
            for (const int index : selectedNoteIndices) {
                const auto& note = snapshot.notes[static_cast<size_t>(index)];
                const auto body = noteFrameBody(note, timeline);
                if (!body.isEmpty())
                    correctionClearRanges.push_back(body);
            }
        }

        const auto mergedRanges = mergeFrameRanges(std::move(correctionClearRanges));

        if (!mergedRanges.empty()) {
            auto scratchCurve = PitchCurve::fromSnapshot(curveSnapshot);
            auto clearedSnapshot = curveSnapshot;
            for (const auto& range : mergedRanges)
                clearedSnapshot = scratchCurve->clearCorrectionRange(range.startFrame, range.endFrameExclusive);

            // before/after 音符按 N 取：提交核心按 N 替换音符，撤销重放同一 N。
            const auto inNoteRanges = [&noteRanges](const Note& note) {
                return std::any_of(noteRanges.begin(), noteRanges.end(),
                                   [&note](const NoteRangeSeconds& range) {
                                       return note.endTime > range.startSeconds
                                           && note.startTime < range.endSeconds;
                                   });
            };
            SelectedNotePitchCurveDelete edit;
            edit.writes = mergedRanges;
            for (const auto& note : snapshot.notes)
                if (inNoteRanges(note))
                    edit.beforeNotes.push_back(note);
            for (const auto& note : afterNotes)
                if (inNoteRanges(note))
                    edit.afterNotes.push_back(note);
            // before/after 段按写区各切一次：多写区删除时同一点只被一个写区取到。
            for (const auto& write : mergedRanges) {
                for (auto piece : clipSegmentsToFrameRange(curveSnapshot->getCorrectionSegments(),
                                                           write.startFrame, write.endFrameExclusive))
                    edit.beforeSegments.push_back(std::move(piece));
                for (auto piece : clipSegmentsToFrameRange(clearedSnapshot->getCorrectionSegments(),
                                                           write.startFrame, write.endFrameExclusive))
                    edit.afterSegments.push_back(std::move(piece));
            }
            edit.noteRanges = std::move(noteRanges);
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

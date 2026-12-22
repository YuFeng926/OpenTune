#include "NoteResizeEdit.h"

#include <algorithm>

namespace OpenTune {

NoteResizeEditResult applyNoteResizeEdit(std::vector<Note>& notes,
                                         int noteIndex,
                                         NoteResizeEdge edge,
                                         double clampedTime,
                                         double minDuration)
{
    NoteResizeEditResult result;
    if (noteIndex < 0 || noteIndex >= static_cast<int>(notes.size())
        || edge == NoteResizeEdge::None)
        return result;

    const auto index = static_cast<std::size_t>(noteIndex);
    const Note originalTarget = notes[index];
    const int neighborIndex = edge == NoteResizeEdge::Left ? noteIndex - 1 : noteIndex + 1;
    const bool hasNeighbor = neighborIndex >= 0 && neighborIndex < static_cast<int>(notes.size());
    const Note originalNeighbor = hasNeighbor ? notes[static_cast<std::size_t>(neighborIndex)] : Note{};
    auto& target = notes[index];
    result.targetIndex = noteIndex;
    result.dirtyStartTime = originalTarget.startTime;
    result.dirtyEndTime = originalTarget.endTime;

    if (edge == NoteResizeEdge::Left) {
        double newStart = std::min(clampedTime, target.endTime - minDuration);
        newStart = std::max(0.0, newStart);
        if (noteIndex > 0) {
            auto& prev = notes[index - 1];
            if (newStart < prev.endTime) {
                const double oldPrevEnd = prev.endTime;
                newStart = std::max(newStart, std::min(prev.endTime, prev.startTime + minDuration));
                if (newStart < prev.endTime) {
                    prev.endTime = newStart;
                    prev.dirty = true;
                    result.yieldedIndex = noteIndex - 1;
                    result.dirtyStartTime = std::min(result.dirtyStartTime, prev.startTime);
                    result.dirtyEndTime = std::max(result.dirtyEndTime, oldPrevEnd);
                }
            }
        }
        target.startTime = newStart;
        result.dirtyStartTime = std::min(result.dirtyStartTime, target.startTime);
    } else if (edge == NoteResizeEdge::Right) {
        double newEnd = std::max(clampedTime, target.startTime + minDuration);
        if (noteIndex + 1 < static_cast<int>(notes.size())) {
            auto& next = notes[index + 1];
            if (newEnd > next.startTime) {
                const double oldNextStart = next.startTime;
                newEnd = std::min(newEnd, std::max(next.startTime, next.endTime - minDuration));
                if (newEnd > next.startTime) {
                    next.startTime = newEnd;
                    next.dirty = true;
                    result.yieldedIndex = noteIndex + 1;
                    result.dirtyStartTime = std::min(result.dirtyStartTime, oldNextStart);
                    result.dirtyEndTime = std::max(result.dirtyEndTime, next.endTime);
                }
            }
        }
        target.endTime = newEnd;
        result.dirtyEndTime = std::max(result.dirtyEndTime, target.endTime);
    }

    target.dirty = true;
    const bool neighborGeometryChanged = hasNeighbor
        && (notes[static_cast<std::size_t>(neighborIndex)].startTime != originalNeighbor.startTime
            || notes[static_cast<std::size_t>(neighborIndex)].endTime != originalNeighbor.endTime);
    const bool neighborDirtyChanged = hasNeighbor
        && notes[static_cast<std::size_t>(neighborIndex)].dirty != originalNeighbor.dirty;
    result.geometryChanged = target.startTime != originalTarget.startTime
        || target.endTime != originalTarget.endTime
        || neighborGeometryChanged;
    result.changed = result.geometryChanged
        || target.dirty != originalTarget.dirty
        || neighborDirtyChanged;
    return result;
}

NoteResizeEditPlan planNoteResizeEdit(const std::vector<Note>& notes,
                                      int noteIndex,
                                      NoteResizeEdge edge,
                                      double clampedTime,
                                      double minDuration)
{
    NoteResizeEditPlan plan;
    plan.afterNotes = notes;
    const auto result = applyNoteResizeEdit(plan.afterNotes, noteIndex, edge, clampedTime, minDuration);
    plan.dirtyStartTime = result.dirtyStartTime;
    plan.dirtyEndTime = result.dirtyEndTime;
    return plan;
}

} // namespace OpenTune

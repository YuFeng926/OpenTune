#include "InteractionState.h"
#include "Utils/Note.h"
#include "../../../Content/EditableContentSnapshot.h"
#include <algorithm>

namespace OpenTune {

void NoteSelectionState::clear()
{
    selectedIndices.clear();
    anchorIndex = -1;
}

void NoteSelectionState::trimToNoteCount(int noteCount)
{
    if (noteCount <= 0) {
        clear();
        return;
    }

    selectedIndices.erase(
        std::remove_if(selectedIndices.begin(), selectedIndices.end(),
                       [noteCount](int index) { return index < 0 || index >= noteCount; }),
        selectedIndices.end());
    std::sort(selectedIndices.begin(), selectedIndices.end());
    selectedIndices.erase(std::unique(selectedIndices.begin(), selectedIndices.end()), selectedIndices.end());

    if (anchorIndex < 0 || anchorIndex >= noteCount) {
        anchorIndex = selectedIndices.empty() ? -1 : selectedIndices.back();
    }
}

bool NoteSelectionState::isSelected(int noteIndex) const
{
    return std::find(selectedIndices.begin(), selectedIndices.end(), noteIndex) != selectedIndices.end();
}

void NoteSelectionState::add(int noteIndex, int noteCount)
{
    if (noteIndex < 0 || noteIndex >= noteCount) {
        trimToNoteCount(noteCount);
        return;
    }

    if (!isSelected(noteIndex)) {
        selectedIndices.push_back(noteIndex);
        std::sort(selectedIndices.begin(), selectedIndices.end());
        selectedIndices.erase(std::unique(selectedIndices.begin(), selectedIndices.end()), selectedIndices.end());
    }
    anchorIndex = noteIndex;
    trimToNoteCount(noteCount);
}

void NoteSelectionState::setSingle(int noteIndex, int noteCount)
{
    if (noteIndex < 0 || noteIndex >= noteCount) {
        clear();
        return;
    }

    selectedIndices = { noteIndex };
    anchorIndex = noteIndex;
}

void NoteSelectionState::toggle(int noteIndex, int noteCount)
{
    if (noteIndex < 0 || noteIndex >= noteCount) {
        trimToNoteCount(noteCount);
        return;
    }

    auto it = std::find(selectedIndices.begin(), selectedIndices.end(), noteIndex);
    if (it != selectedIndices.end()) {
        selectedIndices.erase(it);
        if (anchorIndex == noteIndex) {
            anchorIndex = selectedIndices.empty() ? -1 : selectedIndices.back();
        }
    } else {
        selectedIndices.push_back(noteIndex);
        std::sort(selectedIndices.begin(), selectedIndices.end());
        selectedIndices.erase(std::unique(selectedIndices.begin(), selectedIndices.end()), selectedIndices.end());
        anchorIndex = noteIndex;
    }

    trimToNoteCount(noteCount);
}

bool NoteSelectionState::isAllSelected(int noteCount) const noexcept
{
    return noteCount > 0 && static_cast<int>(selectedIndices.size()) == noteCount;
}

void NoteSelectionState::selectAll(int noteCount)
{
    if (noteCount <= 0) {
        clear();
        return;
    }

    selectedIndices.resize(static_cast<size_t>(noteCount));
    for (int i = 0; i < noteCount; ++i) {
        selectedIndices[static_cast<size_t>(i)] = i;
    }
    anchorIndex = noteCount - 1;
}

void NoteSelectionState::selectRange(int startIndex, int endIndex, const std::vector<Note>& notes)
{
    const int noteCount = static_cast<int>(notes.size());
    if (startIndex < 0 || endIndex < 0 || startIndex >= noteCount || endIndex >= noteCount) {
        trimToNoteCount(noteCount);
        return;
    }

    const double minTime = std::min(notes[static_cast<size_t>(startIndex)].startTime,
                                    notes[static_cast<size_t>(endIndex)].startTime);
    const double maxTime = std::max(notes[static_cast<size_t>(startIndex)].startTime,
                                    notes[static_cast<size_t>(endIndex)].startTime);

    for (int i = 0; i < noteCount; ++i) {
        const auto& note = notes[static_cast<size_t>(i)];
        if (note.startTime >= minTime && note.startTime <= maxTime
            && !isSelected(i)) {
            selectedIndices.push_back(i);
        }
    }
    anchorIndex = endIndex;
    trimToNoteCount(noteCount);
}

void NoteSelectionState::setFromIndices(std::vector<int> indices, int noteCount)
{
    selectedIndices = std::move(indices);
    anchorIndex = selectedIndices.empty() ? -1 : selectedIndices.back();
    trimToNoteCount(noteCount);
}

void NoteDragState::clear()
{
    draggedNoteIndices.clear();
    anchorNoteIndex = -1;
    isDraggingNotes = false;
    lastAuditionTargetHz = 0.0f;
}

void NoteResizeState::clear()
{
    isResizing = false;
    isDirty = false;
    noteIndex = -1;
    edge = NoteResizeEdge::None;
    clampedTime = 0.0;
    expectedNotesRevision = 0;
}

// ============================================================================
// FrameSelection
// ============================================================================

void FrameSelection::addRange(int startFrame, int endFrameExclusive)
{
    if (endFrameExclusive <= startFrame) return;
    ranges.emplace_back(startFrame, endFrameExclusive);
    normalize();
}

void FrameSelection::normalize()
{
    std::sort(ranges.begin(), ranges.end());
    std::vector<std::pair<int, int>> merged;
    merged.reserve(ranges.size());
    for (const auto& r : ranges) {
        if (!merged.empty() && r.first <= merged.back().second)
            merged.back().second = std::max(merged.back().second, r.second);
        else
            merged.push_back(r);
    }
    ranges = std::move(merged);
}

void FrameSelection::merge(const FrameSelection& other)
{
    if (this == &other) return;
    for (const auto& r : other.ranges)
        addRange(r.first, r.second);
}

void NoteInteractionDraft::begin(std::shared_ptr<const EditableContentSnapshot> snapshot)
{
    if (!snapshot)
        return;
    // 生产快照发布时始终携带 NoteIndex；缺失即前提破坏，不激活也不在运行期建索引。
    jassert(snapshot->noteIndex != nullptr);
    if (snapshot->noteIndex == nullptr)
        return;
    active = true;
    baselineSnapshot = std::move(snapshot);
    expectedNotesRevision = baselineSnapshot->notesRevision;
    plannedContentRevision = baselineSnapshot->contentRevision;
    workingNotes = baselineSnapshot->notes;
    // 索引共享快照只读对象；首次改 start/end 时由 mutableNoteIndex 懒复制一次。
    noteIndex = baselineSnapshot->noteIndex;
    editableIndex_.reset();
    correctionPlan.reset();
    ++notesRevision;
}

NoteIndex& NoteInteractionDraft::mutableNoteIndex()
{
    if (!editableIndex_) {
        // begin 已保证快照索引非空：共享只读索引懒复制一次，此后原地增量更新。
        jassert(noteIndex != nullptr);
        editableIndex_ = std::make_shared<NoteIndex>(*noteIndex);
        noteIndex = editableIndex_;
    }
    return *editableIndex_;
}

NoteResizeDraftEdit NoteInteractionDraft::applyResizeEdit(const std::vector<Note>& baselineNotes,
                                                          int resizeIndex,
                                                          NoteResizeEdge edge,
                                                          double clampedTime,
                                                          double minDuration)
{
    NoteResizeDraftEdit result;
    if (!active || edge == NoteResizeEdge::None || resizeIndex < 0
        || resizeIndex >= static_cast<int>(workingNotes.size())
        || baselineNotes.size() != workingNotes.size())
        return result;

    // 每事件只重算目标与相邻音符：先复位到手势基线，再应用单条边界编辑；
    // 其余音符保持上一事件结果，与从基线整表规划的结果逐值一致。
    const int first = std::max(0, resizeIndex - 1);
    const int last = std::min(static_cast<int>(workingNotes.size()) - 1, resizeIndex + 1);
    std::vector<Note> before;
    before.reserve(static_cast<std::size_t>(last - first + 1));
    for (int i = first; i <= last; ++i) {
        const auto position = static_cast<std::size_t>(i);
        before.push_back(workingNotes[position]);
        workingNotes[position] = baselineNotes[position];
    }

    NoteIndex& index = mutableNoteIndex();
    const auto edit = applyNoteResizeEdit(workingNotes, resizeIndex, edge, clampedTime, minDuration);
    result.dirtyStartTime = edit.dirtyStartTime;
    result.dirtyEndTime = edit.dirtyEndTime;

    for (int i = first; i <= last; ++i) {
        const auto position = static_cast<std::size_t>(i);
        const Note& oldNote = before[static_cast<std::size_t>(i - first)];
        const Note& newNote = workingNotes[position];
        const bool geometryChanged = oldNote.startTime != newNote.startTime
            || oldNote.endTime != newNote.endTime;
        if (geometryChanged)
            index.updateNote(position, newNote.startTime, newNote.endTime);
        if (geometryChanged || oldNote.dirty != newNote.dirty) {
            result.changed = true;
            result.beforeNotes.push_back(oldNote);
            result.afterNotes.push_back(newNote);
        }
    }
    if (result.changed)
        ++notesRevision;
    return result;
}

void NoteInteractionDraft::clear()
{
    active = false;
    expectedNotesRevision = 0;
    plannedContentRevision = 0;
    baselineSnapshot.reset();
    workingNotes.clear();
    noteIndex.reset();
    editableIndex_.reset();
    correctionPlan.reset();
    ++notesRevision;
}

void EmptySpaceMouseIntent::clear()
{
    active = false;
    tool = ToolId::Select;
    mouseDownPos = {};
    mouseDownTime = 0.0;
}

void InteractionState::resetTransient() noexcept
{
    selection.isSelectingArea = false;
    selection.isSelectingF0 = false;
    selection.f0SelectionAnchorFrame = -1;
    selection.f0SelectionCurrentFrame = -1;
    selection.selectionStartTime = 0.0;
    selection.selectionEndTime = 0.0;
    selection.selectionStartMidi = 0.0f;
    selection.selectionEndMidi = 0.0f;
    noteDraft.clear();
    noteDrag.clear();
    noteResize.clear();
    drawing.isDrawingF0 = false;
    drawing.handDrawBuffer.clear();
    drawing.handDrawStartFrame = -1;
    drawing.handDrawEndFrameExclusive = -1;
    drawing.dirtyStartTime = -1.0;
    drawing.dirtyEndTime = -1.0;
    drawing.isDrawingNote = false;
    drawing.drawingNoteStartTime = 0.0;
    drawing.drawingNoteEndTime = 0.0;
    drawing.drawingNotePitch = 0.0f;
    drawing.currentMousePos = {};
    drawing.isPlacingAnchors = false;
    drawing.pendingAnchors.clear();
    eraser.clear();
    timeTool.clear();
    scissorsPreviewTime = -1.0;
    isVolumeDragging = false;
    volumePreviewEnvelope.clear();
    volumePreviewDeltaDb = 0.0f;
    isModDriftDragging = false;
    modDriftPreviewValue = 0.0f;
    modDriftTool = ToolId::PitchModulation;
    isPanning = false;
    dragStartPos = {};
    drawNoteToolPendingDrag = false;
    drawNoteToolMouseDownPos = {};
    handDrawPendingDrag = false;
    emptySpaceIntent.clear();
}

} // namespace OpenTune

#pragma once

#include "../Content/ContentEditCommands.h"

namespace OpenTune {

enum class NoteDraftEditStatus
{
    Ready,
    NoChange
};

struct NoteDraftEditPlan
{
    NoteDraftEditStatus status = NoteDraftEditStatus::NoChange;
    ContentNoteRangePatch beforePatch;
    ContentNoteRangePatch afterPatch;
    // 真正变动的记录（旧记录 ∪ 新记录）的各条秒区，按相交/相接合并：
    // 提交的音符秒区 N 由此给出，而不是首尾包络。
    std::vector<NoteRangeSeconds> changedNoteRanges;
};

// Inputs are sorted by startTime; startTime is the note match key.
NoteDraftEditPlan planNoteDraftEdit(const std::vector<Note>& baselineNotes,
                                    const std::vector<Note>& workingNotes);

} // namespace OpenTune

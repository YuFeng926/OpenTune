#pragma once

#include "Note.h"
#include <vector>

namespace OpenTune {

enum class NoteResizeEdge
{
    None,
    Left,
    Right
};

// 提交侧兼容计划（整表 copy）。单位置单音符编辑由 applyNoteResizeEdit 承担。
struct NoteResizeEditPlan
{
    std::vector<Note> afterNotes;
    double dirtyStartTime = 0.0;
    double dirtyEndTime = 0.0;
};

// 单音符边界编辑结果：只涉及目标音符与至多一个让位邻居。
struct NoteResizeEditResult
{
    bool changed = false;          // 目标/让位邻居的 startTime/endTime/dirty 发生变化
    bool geometryChanged = false;  // 目标/让位邻居的 startTime/endTime 发生变化
    int targetIndex = -1;
    int yieldedIndex = -1;         // 被让位的相邻音符；无 = -1
    double dirtyStartTime = 0.0;
    double dirtyEndTime = 0.0;
};

// 唯一单音符边界编辑原语：原位修改目标音符的一条边界，必要时让位相邻音符。
// 其余音符不动；dirtyStartTime/dirtyEndTime 为受影响秒区。
NoteResizeEditResult applyNoteResizeEdit(std::vector<Note>& notes,
                                         int noteIndex,
                                         NoteResizeEdge edge,
                                         double clampedTime,
                                         double minDuration);

// 提交侧适配（PluginProcessor::resizePianoRollNote）：复制后走同一 applyNoteResizeEdit。
NoteResizeEditPlan planNoteResizeEdit(const std::vector<Note>& notes,
                                      int noteIndex,
                                      NoteResizeEdge edge,
                                      double clampedTime,
                                      double minDuration);

} // namespace OpenTune

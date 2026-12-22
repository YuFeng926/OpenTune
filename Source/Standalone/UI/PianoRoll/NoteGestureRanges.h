#pragma once

#include "Utils/Note.h"
#include "Utils/F0Timeline.h"
#include "../../../Content/ContentPatchGeometry.h"

#include <algorithm>
#include <cstddef>
#include <optional>
#include <type_traits>
#include <vector>

namespace OpenTune {

// 手势变化索引 → 写区（W，帧体）与音符秒区（N，旧∪新）的唯一派生结果。
struct NoteGestureRanges
{
    std::vector<F0FrameRange> writes;
    std::vector<NoteRangeSeconds> noteRanges;
};

// 两套手势的空写区语义（AP-13 未批准，不得统一）：
// 键盘/双击要求有帧写区；鼠标拖动允许空 W 的纯音符提交。
enum class NoteGestureEmptyWriteRule
{
    RequireFrameWrite,
    AllowNoteOnly
};

// 唯一派生入口：遍历变化索引（越界跳过），writes += noteFrameBody(after)（空不入），
// noteRanges += {min(old.start,new.start), max(old.end,new.end)}；N 空 → nullopt；
// RequireFrameWrite 且 W 空 → nullopt。
template <typename NoteIndexValue>
inline std::optional<NoteGestureRanges> deriveNoteGestureRanges(
    const std::vector<Note>& afterNotes,
    const std::vector<Note>& baselineNotes,
    const std::vector<NoteIndexValue>& changedPositions,
    const F0Timeline& f0Timeline,
    NoteGestureEmptyWriteRule emptyWriteRule)
{
    NoteGestureRanges ranges;
    ranges.writes.reserve(changedPositions.size());
    ranges.noteRanges.reserve(changedPositions.size());
    for (const NoteIndexValue rawIndex : changedPositions) {
        if constexpr (std::is_signed_v<NoteIndexValue>) {
            if (rawIndex < 0)
                continue;
        }
        const auto index = static_cast<std::size_t>(rawIndex);
        if (index >= afterNotes.size() || index >= baselineNotes.size())
            continue;
        const auto& after = afterNotes[index];
        const auto& before = baselineNotes[index];
        // 音符派生的写区一律用帧体（两端 exclusiveFrameAt）。
        const auto range = noteFrameBody(after, f0Timeline);
        if (!range.isEmpty())
            ranges.writes.push_back(range);
        ranges.noteRanges.push_back({ std::min(before.startTime, after.startTime),
                                      std::max(before.endTime, after.endTime) });
    }
    if (ranges.noteRanges.empty())
        return std::nullopt;
    if (emptyWriteRule == NoteGestureEmptyWriteRule::RequireFrameWrite && ranges.writes.empty())
        return std::nullopt;
    return ranges;
}

} // namespace OpenTune

#pragma once

/**
 * Pure range-scoped geometry for content note/segment patches.
 *
 * Operates only on notes / PitchCorrectionSegment / frame or second ranges:
 * it knows nothing about ContentKey, DomainKind, owners, revisions, render or
 * Undo. The processor remains the orchestrator that reads the snapshot, calls
 * these helpers, dispatches to the owner by DomainKind and completes the local
 * mutation.
 */

#include "../Utils/Note.h"
#include "../Utils/PitchCurve.h"

#include <algorithm>
#include <cstddef>
#include <utility>
#include <vector>

namespace OpenTune {

// Notes overlapping the affected range in the seconds domain: a note is kept
// when [startTime, endTime) strictly intersects [rangeStartSeconds, rangeEndSeconds).
inline std::vector<Note> filterNotesToRange(const std::vector<Note>& notes,
                                            double rangeStartSeconds,
                                            double rangeEndSeconds)
{
    std::vector<Note> filtered;
    for (const auto& note : notes) {
        if (note.endTime > rangeStartSeconds && note.startTime < rangeEndSeconds)
            filtered.push_back(note);
    }
    return filtered;
}

// 唯一段切片原语：f0Data 恒按 [startFrame, endFrame) 裁切；baseF0Data 在覆盖到
// 切片末帧时按同偏移裁切，保证切片后两数组仍与帧区间对齐（调用方传入的帧区间
// 必须落在段自身的有效数据范围内）。
inline PitchCorrectionSegment sliceCorrectionSegment(const PitchCorrectionSegment& segment,
                                                     int startFrame, int endFrame)
{
    PitchCorrectionSegment piece;
    piece.startFrame = startFrame;
    piece.endFrame = endFrame;
    piece.parameterSnapshot = segment.parameterSnapshot;
    piece.source = segment.source;
    const int offset = startFrame - segment.startFrame;
    const int end = endFrame - segment.startFrame;
    piece.f0Data.assign(segment.f0Data.begin() + offset, segment.f0Data.begin() + end);
    if (static_cast<size_t>(end) <= segment.baseF0Data.size())
        piece.baseF0Data.assign(segment.baseF0Data.begin() + offset, segment.baseF0Data.begin() + end);
    return piece;
}

// Filters incoming segments to the affected frame range and clips boundary
// crossings through the shared slice primitive, so each clipped segment keeps
// the f0Data/baseF0Data samples that belong to its retained frame span.
// Segments fully outside the range or empty after clipping are dropped.
inline std::vector<PitchCorrectionSegment> clipSegmentsToFrameRange(
    const std::vector<PitchCorrectionSegment>& segments,
    int rangeStartFrame,
    int rangeEndFrameExclusive)
{
    std::vector<PitchCorrectionSegment> filtered;
    for (const auto& seg : segments) {
        if (seg.endFrame <= rangeStartFrame || seg.startFrame >= rangeEndFrameExclusive)
            continue;

        const int clipStart = std::max(seg.startFrame, rangeStartFrame);
        const int clipEnd = std::min(seg.endFrame, rangeEndFrameExclusive);
        if (clipEnd <= clipStart)
            continue;

        filtered.push_back(sliceCorrectionSegment(seg, clipStart, clipEnd));
    }
    return filtered;
}

// 扩展帧区间使其完整覆盖所有与之相交的手工段（手绘/线锚）：范围提交与撤销
// 重放以扩展后的范围替换段，手工段整体穿过提交/撤销机器，不被范围边界切分。
inline F0FrameRange expandRangeToCoverWholeManualSegments(
    const std::vector<PitchCorrectionSegment>& segments, F0FrameRange range)
{
    for (const auto& segment : segments) {
        if (segment.endFrame <= range.startFrame || segment.startFrame >= range.endFrameExclusive)
            continue;
        if (isManualCorrectionSource(segment.source)) {
            range.startFrame = std::min(range.startFrame, segment.startFrame);
            range.endFrameExclusive = std::max(range.endFrameExclusive, segment.endFrame);
        }
    }
    return range;
}

// 音符帧体半开区间：两端都用 exclusiveFrameAt。帧空短音（两端相等）没有帧体，
// 返回空区间；它既不会与写区相交，也不会扩大任何写区。
inline F0FrameRange noteFrameBody(const Note& note, const F0Timeline& timeline)
{
    if (timeline.isEmpty())
        return {};
    return {timeline.exclusiveFrameAt(note.startTime), timeline.exclusiveFrameAt(note.endTime)};
}

// 受影响音符（旧记录 ∪ 新记录）在秒区窗口内的帧体并集，已按帧归并。
// 秒区窗口只用于挑选受影响音符，写区一律来自音符帧体；帧空短音没有帧体，不扩任何帧。
inline std::vector<F0FrameRange> affectedNoteFrameBodies(
    const std::vector<Note>& beforeNotes,
    const std::vector<Note>& afterNotes,
    const F0Timeline& timeline,
    double startSeconds,
    double endSeconds)
{
    std::vector<F0FrameRange> bodies;
    const auto collect = [&](const std::vector<Note>& notes) {
        for (const auto& note : notes) {
            if (note.endTime <= startSeconds || note.startTime >= endSeconds)
                continue;
            const auto body = noteFrameBody(note, timeline);
            if (!body.isEmpty())
                bodies.push_back(body);
        }
    };
    collect(beforeNotes);
    collect(afterNotes);
    return mergeFrameRanges(std::move(bodies));
}

// 只接登记过的边界：对 joinAt 的每个边界，把左右相邻（左段 endFrame == b、
// 右段 startFrame == b）、source 相同、parameterSnapshot 相同、baseF0Data 存在性
// 一致的两段合并为一段：f0Data/baseF0Data 连续拼接，endFrame 取右段。未登记的
// 边界不做任何合并；段之间单纯相邻不构成合并理由。入参按值接收并原地处理。
inline std::vector<PitchCorrectionSegment> joinCorrectionSegmentsAtBoundaries(
    std::vector<PitchCorrectionSegment> segments,
    const std::vector<int>& joinAt)
{
    if (joinAt.empty())
        return segments;
    for (const int boundary : joinAt) {
        const auto rightIt = std::find_if(segments.begin(), segments.end(),
            [boundary](const PitchCorrectionSegment& seg) { return seg.startFrame == boundary; });
        if (rightIt == segments.end())
            continue;
        const auto leftIt = std::find_if(segments.begin(), segments.end(),
            [boundary](const PitchCorrectionSegment& seg) { return seg.endFrame == boundary; });
        if (leftIt == segments.end())
            continue;

        const bool basePresent = !leftIt->baseF0Data.empty();
        if (leftIt->source != rightIt->source
            || basePresent != !rightIt->baseF0Data.empty()
            || leftIt->parameterSnapshot.retuneSpeed != rightIt->parameterSnapshot.retuneSpeed
            || leftIt->parameterSnapshot.vibratoDepth != rightIt->parameterSnapshot.vibratoDepth
            || leftIt->parameterSnapshot.vibratoRate != rightIt->parameterSnapshot.vibratoRate
            || leftIt->parameterSnapshot.pitchDriftScale != rightIt->parameterSnapshot.pitchDriftScale)
            continue;

        const auto leftIndex = static_cast<std::size_t>(leftIt - segments.begin());
        const auto rightIndex = static_cast<std::size_t>(rightIt - segments.begin());
        auto& left = segments[leftIndex];
        const auto& right = segments[rightIndex];
        left.f0Data.insert(left.f0Data.end(), right.f0Data.begin(), right.f0Data.end());
        if (basePresent)
            left.baseF0Data.insert(left.baseF0Data.end(), right.baseF0Data.begin(), right.baseF0Data.end());
        left.endFrame = right.endFrame;
        segments.erase(segments.begin() + static_cast<std::ptrdiff_t>(rightIndex));
    }
    return segments;
}

// 登记重接边界：写区 W 的端点被某个手工段严格跨过（seg.startFrame < b < seg.endFrame）
// 时，写回会在该端点切断原本连续的笔画，必须登记该边界以便重接。返回升序去重。
inline std::vector<int> collectManualJoinBoundaries(
    const std::vector<PitchCorrectionSegment>& segments,
    const std::vector<F0FrameRange>& writes)
{
    std::vector<int> boundaries;
    for (const auto& write : writes) {
        for (const int boundary : {write.startFrame, write.endFrameExclusive}) {
            const bool crossed = std::any_of(segments.begin(), segments.end(),
                [boundary](const PitchCorrectionSegment& segment) {
                    return isManualCorrectionSource(segment.source)
                        && segment.startFrame < boundary && boundary < segment.endFrame;
                });
            if (crossed)
                boundaries.push_back(boundary);
        }
    }
    std::sort(boundaries.begin(), boundaries.end());
    boundaries.erase(std::unique(boundaries.begin(), boundaries.end()), boundaries.end());
    return boundaries;
}

// Replaces the segments inside the affected frame range with newSegments:
// segments entirely outside the range are kept as-is, boundary-crossing old
// segments are split through the shared slice primitive so their outside parts
// are preserved (f0Data/baseF0Data offsets maintained), then newSegments are
// inserted and the result is sorted by startFrame.
inline std::vector<PitchCorrectionSegment> replaceSegmentsInFrameRange(
    const std::vector<PitchCorrectionSegment>& existingSegments,
    const std::vector<PitchCorrectionSegment>& newSegments,
    int rangeStartFrame,
    int rangeEndFrameExclusive)
{
    std::vector<PitchCorrectionSegment> mergedSegments;
    mergedSegments.reserve(existingSegments.size() + newSegments.size());

    for (const auto& seg : existingSegments) {
        // Segment entirely outside range -> keep as-is
        if (seg.endFrame <= rangeStartFrame || seg.startFrame >= rangeEndFrameExclusive) {
            mergedSegments.push_back(seg);
            continue;
        }

        // Segment crosses range boundary -> split and preserve outside parts
        // Left part: segment starts before range
        if (seg.startFrame < rangeStartFrame)
            mergedSegments.push_back(sliceCorrectionSegment(seg, seg.startFrame, rangeStartFrame));

        // Right part: segment ends after range
        if (seg.endFrame > rangeEndFrameExclusive)
            mergedSegments.push_back(sliceCorrectionSegment(seg, rangeEndFrameExclusive, seg.endFrame));
    }

    // Callers already filtered the new segments to range-overlapping only.
    mergedSegments.insert(mergedSegments.end(), newSegments.begin(), newSegments.end());

    std::sort(mergedSegments.begin(), mergedSegments.end(),
              [](const PitchCorrectionSegment& a, const PitchCorrectionSegment& b) {
                  return a.startFrame < b.startFrame;
              });
    return mergedSegments;
}

} // namespace OpenTune

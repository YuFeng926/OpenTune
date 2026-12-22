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
#include <iterator>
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
// 切片末帧时按同偏移裁切，参数快照随段复制。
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

// 唯一段裁剪规则：把 [first, last) 中与 range 相交的段裁到交集，越过边界的段
// 经共享切片原语保留落在交集内的 f0Data/baseF0Data。完全在 range 外或裁剪后为空的段丢弃。
template <typename Iterator>
inline void appendClippedSegments(Iterator first, Iterator last,
                                  const F0FrameRange& range,
                                  std::vector<PitchCorrectionSegment>& out)
{
    for (auto it = first; it != last; ++it) {
        const auto& seg = *it;
        if (seg.endFrame <= range.startFrame || seg.startFrame >= range.endFrameExclusive)
            continue;

        const int clipStart = std::max(seg.startFrame, range.startFrame);
        const int clipEnd = std::min(seg.endFrame, range.endFrameExclusive);
        if (clipEnd <= clipStart)
            continue;

        out.push_back(sliceCorrectionSegment(seg, clipStart, clipEnd));
    }
}

// Filters incoming segments to the affected frame range and clips boundary
// crossings through the shared slice primitive, so each clipped segment keeps
// the f0Data samples that belong to its retained frame span.
// Segments fully outside the range or empty after clipping are dropped.
inline std::vector<PitchCorrectionSegment> clipSegmentsToFrameRange(
    const std::vector<PitchCorrectionSegment>& segments,
    int rangeStartFrame,
    int rangeEndFrameExclusive)
{
    std::vector<PitchCorrectionSegment> filtered;
    appendClippedSegments(segments.begin(), segments.end(),
                          F0FrameRange{rangeStartFrame, rangeEndFrameExclusive}, filtered);
    return filtered;
}

// 写区的实际差分：候选写区里只有段内容真正变化的那些才成立。
// 前提：beforeSegments/afterSegments 均按 startFrame 升序且互不重叠；writes 已归并、
// 有序且互不重叠（mergeFrameRanges 输出）。不做运行期排序兜底。
// 有序游标只前进到每个写区的重叠窗口，每个写区只裁剪一次（appendClippedSegments 是
// 唯一裁剪规则），不整层扫描、不做 epsilon 容差。diff.writes 是 writes 的有序子集，
// diff.segments 是保留写区内 after 切片的按序拼接，形状与 replaceSegmentsInFrameRanges
// 的输入一致。
struct SegmentWriteDiff
{
    std::vector<F0FrameRange> writes;
    std::vector<PitchCorrectionSegment> segments;
};

inline SegmentWriteDiff changedSegmentWrites(
    const std::vector<PitchCorrectionSegment>& beforeSegments,
    const std::vector<PitchCorrectionSegment>& afterSegments,
    const std::vector<F0FrameRange>& writes)
{
    SegmentWriteDiff diff;
    std::size_t beforeCursor = 0;
    std::size_t afterCursor = 0;
    for (const auto& write : writes) {
        while (beforeCursor < beforeSegments.size()
               && beforeSegments[beforeCursor].endFrame <= write.startFrame)
            ++beforeCursor;
        std::size_t beforeEnd = beforeCursor;
        while (beforeEnd < beforeSegments.size()
               && beforeSegments[beforeEnd].startFrame < write.endFrameExclusive)
            ++beforeEnd;

        while (afterCursor < afterSegments.size()
               && afterSegments[afterCursor].endFrame <= write.startFrame)
            ++afterCursor;
        std::size_t afterEnd = afterCursor;
        while (afterEnd < afterSegments.size()
               && afterSegments[afterEnd].startFrame < write.endFrameExclusive)
            ++afterEnd;

        std::vector<PitchCorrectionSegment> beforePieces;
        appendClippedSegments(beforeSegments.begin() + beforeCursor,
                              beforeSegments.begin() + beforeEnd, write, beforePieces);
        std::vector<PitchCorrectionSegment> afterPieces;
        appendClippedSegments(afterSegments.begin() + afterCursor,
                              afterSegments.begin() + afterEnd, write, afterPieces);
        if (std::equal(beforePieces.begin(), beforePieces.end(),
                       afterPieces.begin(), afterPieces.end(), sameSegmentContent))
            continue;
        diff.writes.push_back(write);
        diff.segments.insert(diff.segments.end(),
                             std::make_move_iterator(afterPieces.begin()),
                             std::make_move_iterator(afterPieces.end()));
    }
    return diff;
}

// 扩展帧区间使其完整覆盖相交的手工段：范围提交和撤销以整段替换，
// 手工段不被写区边界切分。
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

// Replaces the segments inside every write range with the new segments clipped
// to that range: segments outside all writes are kept as-is, boundary-crossing
// old segments are split through the shared slice primitive so their outside
// parts are preserved (f0Data offsets maintained), and the whole layer is
// merged and sorted once by startFrame. writes must be sorted, non-overlapping
// frame ranges (mergeFrameRanges output); each write lands in the result once.
inline std::vector<PitchCorrectionSegment> replaceSegmentsInFrameRanges(
    const std::vector<PitchCorrectionSegment>& existingSegments,
    const std::vector<PitchCorrectionSegment>& newSegments,
    const std::vector<F0FrameRange>& writes)
{
    std::vector<PitchCorrectionSegment> mergedSegments;
    mergedSegments.reserve(existingSegments.size() + newSegments.size());

    for (const auto& seg : existingSegments) {
        int cursor = seg.startFrame;
        bool touched = false;
        for (const auto& write : writes) {
            if (write.startFrame >= seg.endFrame)
                break;
            if (write.endFrameExclusive <= cursor)
                continue;
            touched = true;
            if (write.startFrame > cursor)
                mergedSegments.push_back(sliceCorrectionSegment(seg, cursor, write.startFrame));
            cursor = std::max(cursor, write.endFrameExclusive);
            if (cursor >= seg.endFrame)
                break;
        }
        if (!touched)
            mergedSegments.push_back(seg);
        else if (cursor < seg.endFrame)
            mergedSegments.push_back(sliceCorrectionSegment(seg, cursor, seg.endFrame));
    }

    for (const auto& seg : newSegments) {
        for (const auto& write : writes) {
            if (write.startFrame >= seg.endFrame)
                break;
            if (write.endFrameExclusive <= seg.startFrame)
                continue;
            const int clipStart = std::max(seg.startFrame, write.startFrame);
            const int clipEnd = std::min(seg.endFrame, write.endFrameExclusive);
            if (clipStart >= clipEnd)
                continue;
            if (clipStart == seg.startFrame && clipEnd == seg.endFrame)
                mergedSegments.push_back(seg);
            else
                mergedSegments.push_back(sliceCorrectionSegment(seg, clipStart, clipEnd));
        }
    }

    std::sort(mergedSegments.begin(), mergedSegments.end(),
              [](const PitchCorrectionSegment& a, const PitchCorrectionSegment& b) {
                  return a.startFrame < b.startFrame;
              });
    return mergedSegments;
}

} // namespace OpenTune

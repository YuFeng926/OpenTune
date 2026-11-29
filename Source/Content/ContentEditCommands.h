#pragma once

#include "ContentKey.h"
#include "../Utils/F0Timeline.h"
#include "../Utils/Note.h"
#include "../Utils/AutomationLane.h"
#include "../Utils/PitchCurve.h"
#include "../Utils/TimeGrid.h"
#include "../Utils/PitchShiftSettings.h"
#include "../Utils/NoteGeneratorTypes.h"
#include "../Utils/DetectedKey.h"
#include "../DSP/ReferenceFeatures.h"
#include <juce_audio_basics/juce_audio_basics.h>
#include <algorithm>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

namespace OpenTune {

class PitchShiftEditAction;
class PianoRollEditAction;
class TimeGridEditAction;
struct EditableContentSnapshot;

using ContentCommitSnapshot = std::shared_ptr<const EditableContentSnapshot>;

struct ContentEditRangeFrames {
    int startFrame{0};
    int endFrameExclusive{0};
};

struct EditScope {
    std::vector<ContentEditRangeFrames> writes;
    std::vector<NoteRangeSeconds> noteRanges;
};

inline std::vector<NoteRangeSeconds> mergeNoteRanges(std::vector<NoteRangeSeconds> ranges)
{
    ranges.erase(std::remove_if(ranges.begin(), ranges.end(), [](const auto& range) {
        return range.endSeconds <= range.startSeconds;
    }), ranges.end());
    std::sort(ranges.begin(), ranges.end(), [](const auto& a, const auto& b) {
        return a.startSeconds < b.startSeconds
            || (a.startSeconds == b.startSeconds && a.endSeconds < b.endSeconds);
    });
    std::vector<NoteRangeSeconds> merged;
    for (const auto& range : ranges) {
        if (!merged.empty() && range.startSeconds <= merged.back().endSeconds)
            merged.back().endSeconds = std::max(merged.back().endSeconds, range.endSeconds);
        else
            merged.push_back(range);
    }
    return merged;
}

inline bool noteOverlapsRanges(const Note& note, const std::vector<NoteRangeSeconds>& ranges)
{
    return note.endTime > note.startTime
        && std::any_of(ranges.begin(), ranges.end(), [&note](const auto& range) {
            return note.startTime < range.endSeconds && note.endTime > range.startSeconds;
        });
}

inline bool noteBodyOverlapsFrameRange(const F0Timeline& timeline, const Note& note,
                                       int rangeStartFrame, int rangeEndFrameExclusive)
{
    const int noteStart = timeline.exclusiveFrameAt(note.startTime);
    const int noteEnd = timeline.exclusiveFrameAt(note.endTime);
    if (noteStart >= noteEnd)
        return false;
    return halfOpenRangesOverlap(noteStart, noteEnd, rangeStartFrame, rangeEndFrameExclusive);
}

inline bool noteBodyOverlapsFrameRanges(const F0Timeline& timeline, const Note& note,
                                        const std::vector<ContentEditRangeFrames>& ranges)
{
    return std::any_of(ranges.begin(), ranges.end(), [&timeline, &note](const auto& range) {
        return noteBodyOverlapsFrameRange(
            timeline, note, range.startFrame, range.endFrameExclusive);
    });
}

inline std::vector<NoteRangeSeconds> noteRangesForPositions(
    const std::vector<Note>& notes, const std::vector<std::size_t>& positions)
{
    std::vector<NoteRangeSeconds> ranges;
    ranges.reserve(positions.size());
    for (const auto position : positions) {
        if (position >= notes.size())
            continue;
        const auto& note = notes[position];
        if (note.endTime > note.startTime)
            ranges.push_back({note.startTime, note.endTime});
    }
    return mergeNoteRanges(std::move(ranges));
}

struct CorrectionGroup {
    F0FrameRange calculation;
    std::vector<ContentEditRangeFrames> writes;
};

inline EditScope scopeForNotes(const F0Timeline& timeline,
                               const std::vector<Note>& notes,
                               const std::vector<std::size_t>& positions)
{
    EditScope scope;
    auto ordered = positions;
    std::sort(ordered.begin(), ordered.end());
    ordered.erase(std::unique(ordered.begin(), ordered.end()), ordered.end());

    for (const auto position : ordered) {
        if (position >= notes.size())
            continue;
        const auto& note = notes[position];
        if (note.endTime <= note.startTime)
            continue;
        // 短音（exclusiveFrameAt 两端同帧）没有独占帧体：不产生帧写区，
        // 否则帧写区会清除共享帧内邻音的曲线来源。秒区始终进 noteRanges，
        // 纯音符变更走 notes-only 提交。
        const int startFrame = timeline.exclusiveFrameAt(note.startTime);
        const int endFrameExclusive = timeline.exclusiveFrameAt(note.endTime);
        if (startFrame < endFrameExclusive)
            scope.writes.push_back({startFrame, endFrameExclusive});
        scope.noteRanges.push_back({note.startTime, note.endTime});
    }

    std::sort(scope.writes.begin(), scope.writes.end(), [](const auto& a, const auto& b) {
        return a.startFrame < b.startFrame
            || (a.startFrame == b.startFrame && a.endFrameExclusive < b.endFrameExclusive);
    });

    std::vector<ContentEditRangeFrames> merged;
    for (const auto& write : scope.writes) {
        if (!merged.empty() && write.startFrame <= merged.back().endFrameExclusive) {
            merged.back().endFrameExclusive = std::max(merged.back().endFrameExclusive,
                                                       write.endFrameExclusive);
        } else {
            merged.push_back(write);
        }
    }
    scope.writes = std::move(merged);
    scope.noteRanges = mergeNoteRanges(std::move(scope.noteRanges));
    return scope;
}

inline std::vector<ContentEditRangeFrames> intersectFrameRanges(
    const std::vector<ContentEditRangeFrames>& left,
    const std::vector<ContentEditRangeFrames>& right)
{
    std::vector<ContentEditRangeFrames> intersections;
    for (const auto& a : left)
        for (const auto& b : right) {
            const int start = std::max(a.startFrame, b.startFrame);
            const int end = std::min(a.endFrameExclusive, b.endFrameExclusive);
            if (start < end)
                intersections.push_back({start, end});
        }
    std::sort(intersections.begin(), intersections.end(), [](const auto& a, const auto& b) {
        return a.startFrame < b.startFrame
            || (a.startFrame == b.startFrame && a.endFrameExclusive < b.endFrameExclusive);
    });
    std::vector<ContentEditRangeFrames> merged;
    for (const auto& range : intersections) {
        if (!merged.empty() && range.startFrame <= merged.back().endFrameExclusive)
            merged.back().endFrameExclusive = std::max(merged.back().endFrameExclusive, range.endFrameExclusive);
        else
            merged.push_back(range);
    }
    return merged;
}

inline std::vector<CorrectionGroup> correctionGroupsForWrites(
    int frameCount, const std::vector<ContentEditRangeFrames>& writes)
{
    std::vector<CorrectionGroup> groups;
    for (const auto& write : writes) {
        const int start = std::max(0, write.startFrame);
        const int end = std::min(frameCount, write.endFrameExclusive);
        if (start >= end)
            continue;
        // 计算区 = 写区按修正上下文扩展；扩展区相交或相接的写区合成一个计算组，
        // 组内保留原始写区——DSP 只在计算区读取上下文，只向写区写回。
        const auto calculation = PitchCurve::expandNoteBasedCorrectionRange(start, end, frameCount);
        if (calculation.isEmpty())
            continue;
        if (!groups.empty() && calculation.startFrame <= groups.back().calculation.endFrameExclusive) {
            groups.back().calculation.startFrame = std::min(
                groups.back().calculation.startFrame, calculation.startFrame);
            groups.back().calculation.endFrameExclusive = std::max(
                groups.back().calculation.endFrameExclusive, calculation.endFrameExclusive);
            groups.back().writes.push_back({start, end});
        } else {
            groups.push_back({calculation, {{start, end}}});
        }
    }
    return groups;
}

using ContentEditRangeSeconds = NoteRangeSeconds;

struct ContentNoteRangePatch {
    ContentEditRangeSeconds affectedRange;
    std::vector<Note> afterNotesInRange;
};

struct ContentNoteValueEdit {
    enum class Kind { TargetPitch, ShiftCents, SetPitchOffset, Parameters };
    Kind kind = Kind::TargetPitch;
    std::size_t position = 0;
    double targetMidi = 0.0;
    double deltaCents = 0.0;
    double pitchOffset = 0.0;
    std::optional<double> retuneSpeed;
    std::optional<double> vibratoDepth;
    std::optional<double> vibratoRate;
    std::optional<double> pitchDriftScale;
};

struct ContentNoteValueEditRequest { std::vector<ContentNoteValueEdit> edits; };
struct ContentNoteValueEditPlan {
    std::vector<Note> notes;
    std::vector<std::size_t> changedPositions;
};

struct ContentNoteCorrectionPlan {
    F0FrameRange affectedRange;
    std::vector<ContentEditRangeFrames> writes;
    std::vector<NoteRangeSeconds> noteRanges;
    std::vector<Note> notes;
    std::vector<PitchCorrectionSegment> segments;
    // 规划期写区边界切分手工段的重接边界：首次提交与撤销/重做走同一条
    // joinCapturedSegments 路径，手工笔画在首提后保持单段。
    std::vector<int> joinAt;
    std::shared_ptr<const PitchCurveSnapshot> correctedCurve;
};

struct ContentRegeneratePlan {
    std::vector<ContentEditRangeFrames> writes;
    std::vector<NoteRangeSeconds> noteRanges;
    std::vector<Note> notes;
    std::vector<PitchCorrectionSegment> segments;
    std::vector<int> joinAt;
    std::shared_ptr<const PitchCurveSnapshot> correctedCurve;
};

struct ContentAutoSnapPlan {
    enum class Status { NoChange, EmptyRange, Commit };
    Status status = Status::NoChange;
    std::vector<Note> notes;
    ContentNoteCorrectionPlan correction;
};

struct ContentEditCommitResult {
    ContentCommitSnapshot snapshot;
    PianoRollEditAction* undoAction = nullptr;
};

struct ContentDetectedKeyEditResult { DetectedKey before; bool changed = false; };

class ContentEditCommands
{
public:
    virtual ~ContentEditCommands() = default;

    virtual bool replaceContentNotesForFullMutation(ContentKey, std::vector<Note>) = 0;

    // 只替换 notes（mergeNotesRange 合并入 affectedRange）、推进 notesRevision/contentRevision、
    // 发布新 snapshot；调用方统一按 affectedRange 调度局部 Stage1 重渲染；
    // 不推进 pitchRevision、不写 correction segments。
    virtual ContentCommitSnapshot commitNoteTopologyPatch(ContentKey, ContentNoteRangePatch) = 0;

    virtual ContentCommitSnapshot commitNotesAndSegments(ContentKey, std::vector<Note>,
        std::vector<PitchCorrectionSegment>, ContentEditRangeFrames,
        const std::vector<NoteRangeSeconds>&) = 0;
    virtual ContentCommitSnapshot commitNotesAndSegmentsInRanges(ContentKey, std::vector<Note>,
        std::vector<PitchCorrectionSegment>, const std::vector<ContentEditRangeFrames>&,
        const std::vector<NoteRangeSeconds>&, const std::vector<int>& joinAt = {}) = 0;
    virtual ContentCommitSnapshot commitNotesAndSegmentsWithOriginalF0(ContentKey, std::vector<Note>,
        std::vector<PitchCorrectionSegment>, ContentEditRangeFrames,
        const std::vector<NoteRangeSeconds>&, std::vector<float>,
        std::optional<std::vector<F0FrameRange>> erasedRanges = std::nullopt,
        const std::vector<int>& joinAt = {}) = 0;
    virtual ContentEditCommitResult commitNotesAndSegmentsUndoable(ContentKey, std::vector<Note>,
        std::vector<PitchCorrectionSegment>, ContentEditRangeFrames,
        const std::vector<NoteRangeSeconds>&, const juce::String&) = 0;
    virtual ContentEditCommitResult commitNotesAndSegmentsUndoableInRanges(ContentKey,
        std::vector<Note>, std::vector<PitchCorrectionSegment>,
        const std::vector<ContentEditRangeFrames>&, const std::vector<NoteRangeSeconds>&,
        const juce::String&, const std::vector<int>& joinAt = {}) = 0;
    virtual std::unique_ptr<PianoRollEditAction> createPianoRollEditAction(ContentKey,
        const std::vector<Note>&, const std::vector<PitchCorrectionSegment>&,
        ContentCommitSnapshot, const std::vector<ContentEditRangeFrames>&,
        const std::vector<NoteRangeSeconds>&, const juce::String&) const = 0;
    ContentNoteValueEditPlan planNoteValueEdit(
        const std::vector<Note>& notes,
        const ContentNoteValueEditRequest& request) const;
    virtual std::optional<ContentNoteCorrectionPlan> planNoteCorrection(
        const EditableContentSnapshot&, const std::vector<Note>&,
        const EditScope&, const NoteGeneratorParams&) const = 0;
    virtual ContentAutoSnapPlan planAutoSnap(const EditableContentSnapshot&,
        const std::optional<std::vector<std::size_t>>&, const ScaleSnapConfig&,
        const NoteGeneratorParams&) const = 0;
    virtual std::optional<ContentRegeneratePlan> planRegenerate(const EditableContentSnapshot&,
        const std::vector<ContentEditRangeFrames>&, const NoteGeneratorParams&,
        const std::optional<ScaleSnapConfig>&) const = 0;

    static bool canGenerateNotesOnly(const EditableContentSnapshot& snapshot);
    static std::optional<ContentNoteRangePatch> planGenerateNotesOnly(
        const EditableContentSnapshot& snapshot, const NoteGeneratorParams& params);
    static std::optional<ContentNoteRangePatch> planInitialNotesOnly(
        const EditableContentSnapshot& snapshot, const NoteGeneratorParams& params);

    virtual bool setTimeGrid(ContentKey, std::shared_ptr<const TimeGridSnapshot>) = 0;

    // Commits the grid and pushes the action; the returned pointer is non-owning.
    virtual TimeGridEditAction* commitTimeGridEdit(ContentKey,
        std::shared_ptr<const TimeGridSnapshot>, std::shared_ptr<const TimeGridSnapshot>,
        const juce::String&) = 0;
    virtual std::optional<ContentDetectedKeyEditResult> setDetectedKey(ContentKey, const DetectedKey&) = 0;
    virtual bool applyPitchShiftState(ContentKey, const PitchShiftEditState&) = 0;
    // Commits the shift and pushes the action; the returned pointer is non-owning.
    virtual PitchShiftEditAction* commitPitchShiftEdit(ContentKey, const PitchShiftSettings&) = 0;
    // Whole-content notes-only command. The content owner submits the topology and
    // handles render, dirty and redo. Generating notes leaves corrections untouched.
    virtual bool generateNotesOnly(ContentKey, const NoteGeneratorParams&) = 0;
    virtual bool commitGeneratedNotesOnly(ContentKey, ContentNoteRangePatch) = 0;
    // TimeGrid anchor seed entry (async preheat + seed). Actual grid changes are
    // finalized by the processor owner, including redo invalidation and edit notification.
    virtual bool ensureTimeToolAnchorSeed(ContentKey) = 0;
    // 一次替换整个 AutomationLane，只推进 notesRevision（gain 仅 playback 读
    // late apply，不推进 contentRevision、不使 RenderCache 失效），调用
    // republishPlaybackSource()；不 enqueue render。
    virtual ContentCommitSnapshot commitVolumeEnvelope(ContentKey, AutomationLane) = 0;
    // 无渲染发布入口：按 content domain 调现有装配函数，只读最新 snapshot、
    // 发布包含最新 AutomationLane 与 TimeGrid 的不可变播放源。
    virtual void republishPlaybackSource(ContentKey) = 0;
};

} // namespace OpenTune

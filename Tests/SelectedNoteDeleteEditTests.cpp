#include "ContentEditCommandsStub.h"
#include "Content/ContentPatchGeometry.h"
#include "Content/EditableContentSnapshot.h"
#include "Utils/PianoRollEditAction.h"
#include "Utils/SelectedNoteDeleteEdit.h"
#include "NoteCompare.h"
#include "SelectedNoteDeleteEditOracle.h"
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

using OpenTune::TestSupport::sameNote;
using OpenTune::TestSupport::sameNotes;
using OpenTune::TestSupport::sameNoteRanges;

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
    const auto& affectedRange = edit.afterPatch.affectedRange;
    // 前像由调用方持有的内容快照给出：受影响秒区内的音符就是删除前的区间内容。
    const auto beforeNotesInRange = filterNotesToRange(
        snapshot.notes, affectedRange.startSeconds, affectedRange.endSeconds);
    if (plan.status != SelectedNoteDeleteStatus::Ready
        || affectedRange.startSeconds != snapshot.notes[0].startTime
        || affectedRange.endSeconds != snapshot.notes[2].endTime
        || beforeNotesInRange.size() != 3
        || !sameNotes(beforeNotesInRange,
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

// 删除的撤销补丁是纯音符重放：无曲线写区、无曲线段，撤销只恢复音符。
bool checkUndoActionsUseBoundKey()
{
    const ContentKey key{ DomainKind::StandaloneClip, 91, 4 };
    auto commands = std::make_shared<RecordingCommands>();
    const auto snapshot = makeSnapshot(true);
    const auto plan = planSelectedNoteDelete(snapshot, { 0, 2 }, snapshot.notesRevision);
    const auto& edit = plan.edit;
    const std::vector<NoteRangeSeconds> noteRanges{ edit.afterPatch.affectedRange };
    // 前像来自调用方快照：受影响秒区内的音符。
    const auto beforeNotesInRange = filterNotesToRange(
        snapshot.notes, edit.afterPatch.affectedRange.startSeconds,
        edit.afterPatch.affectedRange.endSeconds);

    PianoRollEditAction noteAction(
        commands, key, "Delete note",
        beforeNotesInRange, edit.afterPatch.afterNotesInRange,
        std::vector<PitchCorrectionSegment>{}, std::vector<PitchCorrectionSegment>{},
        std::vector<F0FrameRange>{}, noteRanges, noteRanges);

    noteAction.undo();
    if (commands->lastKey != key || commands->noteCommits.size() != 1)
        return false;
    const auto& undoCommit = commands->noteCommits.back();
    if (!undoCommit.segments.empty() || !undoCommit.writes.empty()
        || !sameNotes(undoCommit.notes, beforeNotesInRange)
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

using OpenTune::TestSupport::oraclePlanSelectedNoteDelete;
using OpenTune::TestSupport::oracleChangedSegmentWrites;

bool expect(bool condition, const char* name)
{
    if (!condition)
        std::cerr << "FAIL: " << name << "\n";
    return condition;
}

bool sameFrameRanges(const std::vector<F0FrameRange>& left,
                     const std::vector<F0FrameRange>& right)
{
    if (left.size() != right.size())
        return false;
    for (std::size_t i = 0; i < left.size(); ++i)
        if (left[i].startFrame != right[i].startFrame
            || left[i].endFrameExclusive != right[i].endFrameExclusive)
            return false;
    return true;
}

PitchCorrectionSegment makeFullSegment(int startFrame, int endFrameExclusive, float value,
                                       PitchCorrectionSegment::Source source)
{
    PitchCorrectionSegment segment(startFrame, endFrameExclusive,
                                   std::vector<float>(static_cast<std::size_t>(
                                       endFrameExclusive - startFrame), value),
                                   source);
    segment.baseF0Data = std::vector<float>(segment.f0Data.size(), value * 0.5f);
    segment.parameterSnapshot.retuneSpeed = 0.25f;
    segment.parameterSnapshot.vibratoDepth = 12.0f;
    segment.parameterSnapshot.vibratoRate = 6.5f;
    segment.parameterSnapshot.pitchDriftScale = 1.5f;
    segment.parameterSnapshot.parametersAuthored = false;
    return segment;
}

// 旧的逐写区差分循环（HEAD 逐写区 before/after 裁切比较）作为 oracle；新实现逐写区
// 只定位一次重叠窗口并裁剪一次，判据顺序、输出写区与段必须逐值相同。
bool testChangedSegmentWritesMatchesOldDiff()
{
    const auto before = std::vector<PitchCorrectionSegment>{
        makeFullSegment(0, 10, 220.0f, PitchCorrectionSegment::Source::NoteBased),
        makeFullSegment(10, 20, 230.0f, PitchCorrectionSegment::Source::NoteBased),
        makeFullSegment(30, 40, 240.0f, PitchCorrectionSegment::Source::NoteBased)};
    const std::vector<F0FrameRange> allWrites{{0, 10}, {10, 20}, {30, 40}};

    bool ok = true;
    auto checkCase = [&](const char* name,
                         const std::vector<PitchCorrectionSegment>& beforeSegments,
                         const std::vector<PitchCorrectionSegment>& afterSegments,
                         const std::vector<F0FrameRange>& writes) {
        const auto actual = changedSegmentWrites(beforeSegments, afterSegments, writes);
        const auto expected = oracleChangedSegmentWrites(beforeSegments, afterSegments, writes);
        const bool same = sameFrameRanges(actual.writes, expected.writes)
            && sameSegments(actual.segments, expected.segments);
        if (!expect(same, name))
            ok = false;
    };

    checkCase("changedSegmentWrites identical segments", before, before, allWrites);
    checkCase("changedSegmentWrites both empty", {}, {}, {{0, 10}, {30, 40}});

    auto expectSingleFieldChange = [&](const char* name, auto mutate) {
        auto after = before;
        mutate(after.front());
        checkCase(name, before, after, {{0, 10}});
    };
    expectSingleFieldChange("changedSegmentWrites f0Data", [](PitchCorrectionSegment& segment) {
        segment.f0Data[2] += 1.0f;
    });
    expectSingleFieldChange("changedSegmentWrites baseF0Data", [](PitchCorrectionSegment& segment) {
        segment.baseF0Data[3] += 1.0f;
    });
    expectSingleFieldChange("changedSegmentWrites parametersAuthored",
                            [](PitchCorrectionSegment& segment) {
                                segment.parameterSnapshot.parametersAuthored = true;
                            });
    expectSingleFieldChange("changedSegmentWrites source", [](PitchCorrectionSegment& segment) {
        segment.source = PitchCorrectionSegment::Source::HandDraw;
    });
    expectSingleFieldChange("changedSegmentWrites retuneSpeed", [](PitchCorrectionSegment& segment) {
        segment.parameterSnapshot.retuneSpeed += 0.1f;
    });
    expectSingleFieldChange("changedSegmentWrites vibratoDepth", [](PitchCorrectionSegment& segment) {
        segment.parameterSnapshot.vibratoDepth += 1.0f;
    });
    expectSingleFieldChange("changedSegmentWrites vibratoRate", [](PitchCorrectionSegment& segment) {
        segment.parameterSnapshot.vibratoRate += 0.5f;
    });
    expectSingleFieldChange("changedSegmentWrites pitchDriftScale",
                            [](PitchCorrectionSegment& segment) {
                                segment.parameterSnapshot.pitchDriftScale += 0.25f;
                            });

    {
        auto after = before;
        after.front().f0Data[1] += 1.0f;
        checkCase("changedSegmentWrites before nonempty after empty",
                  {before.front()}, {}, {{0, 10}});
    }
    {
        auto after = before;
        after.front().f0Data[1] += 1.0f;
        checkCase("changedSegmentWrites crossed write boundary", before, after, {{5, 15}});
    }
    {
        auto after = before;
        after.back().f0Data[4] += 1.0f;
        checkCase("changedSegmentWrites multi-write only later changes", before, after,
                  {{0, 10}, {30, 40}});
    }
    {
        auto after = before;
        after.back().f0Data[4] += 1.0f;
        checkCase("changedSegmentWrites changes outside write ignored", before, after,
                  {{0, 10}, {10, 20}});
    }
    {
        auto after = before;
        after.front() = makeFullSegment(0, 5, 221.0f, PitchCorrectionSegment::Source::NoteBased);
        PitchCorrectionSegment second = makeFullSegment(
            5, 10, 222.0f, PitchCorrectionSegment::Source::NoteBased);
        after.insert(after.begin() + 1, second);
        checkCase("changedSegmentWrites before after count differ", before, after, {{0, 10}});
    }
    return ok;
}

bool sameDeletePlan(const SelectedNoteDeletePlan& actual, const SelectedNoteDeletePlan& expected)
{
    return actual.status == expected.status
        && actual.edit.afterPatch.affectedRange.startSeconds
               == expected.edit.afterPatch.affectedRange.startSeconds
        && actual.edit.afterPatch.affectedRange.endSeconds
               == expected.edit.afterPatch.affectedRange.endSeconds
        && sameNotes(actual.edit.afterPatch.afterNotesInRange,
                     expected.edit.afterPatch.afterNotesInRange)
        && sameFrameRanges(actual.writes, expected.writes)
        && sameSegments(actual.afterSegments, expected.afterSegments)
        && actual.pitchCurveEdited == expected.pitchCurveEdited;
}

bool testDeletePlanMatchesOldOracle()
{
    bool ok = true;
    auto checkPlan = [&](const char* name, const EditableContentSnapshot& snapshot,
                         const std::vector<int>& selected, uint64_t expectedRevision,
                         bool notesPrimary) {
        const auto actual = planSelectedNoteDelete(snapshot, selected, expectedRevision, notesPrimary);
        const auto expected = oraclePlanSelectedNoteDelete(
            snapshot, selected, expectedRevision, notesPrimary);
        if (!expect(sameDeletePlan(actual, expected), name))
            ok = false;
    };

    const auto snapshot = makeSnapshot(true);
    checkPlan("delete plan existing multi-selection", snapshot, {0, 2},
              snapshot.notesRevision, false);
    checkPlan("delete plan notes-primary", snapshot, {0, 2},
              snapshot.notesRevision, true);
    checkPlan("delete plan without curve", makeSnapshot(false), {0},
              snapshot.notesRevision, false);
    checkPlan("delete plan stale revision", snapshot, {0, 2},
              snapshot.notesRevision + 1, false);
    checkPlan("delete plan invalid selection", snapshot, {0, 8},
              snapshot.notesRevision, false);
    checkPlan("delete plan no target", snapshot, {}, snapshot.notesRevision, false);

    {
        EditableContentSnapshot orphan;
        orphan.notesRevision = 3;
        const F0Timeline timeline(10, 1000.0, 100);
        orphan.notes = {makeNote(timeline, 40, 50, 220.0f), makeNote(timeline, 10, 20, 246.94f)};
        PitchCorrectionSegment segment(
            10, 20, std::vector<float>(10, 300.0f),
            PitchCorrectionSegment::Source::NoteBased);
        orphan.pitchCurve = std::make_shared<const PitchCurveSnapshot>(
            std::vector<float>(100, 220.0f), std::vector<float>(100, 1.0f),
            std::vector<PitchCorrectionSegment>{segment}, 10, 1000.0);
        checkPlan("delete plan orphaned correction", orphan, {0}, orphan.notesRevision, false);
    }
    {
        EditableContentSnapshot mixed;
        mixed.notesRevision = 17;
        const F0Timeline timeline(10, 1000.0, 100);
        mixed.notes = {makeNote(timeline, 8, 20, 220.0f), makeNote(timeline, 22, 30, 246.94f),
                       makeNote(timeline, 60, 70, 261.63f)};
        auto manual = makeFullSegment(0, 8, 300.0f, PitchCorrectionSegment::Source::HandDraw);
        manual.parameterSnapshot.retuneSpeed = 0.65f;
        manual.parameterSnapshot.vibratoDepth = 40.0f;
        manual.parameterSnapshot.parametersAuthored = true;
        auto noteBased = makeFullSegment(8, 20, 320.0f, PitchCorrectionSegment::Source::NoteBased);
        noteBased.parameterSnapshot.retuneSpeed = 0.9f;
        noteBased.parameterSnapshot.vibratoDepth = 55.0f;
        noteBased.parameterSnapshot.vibratoRate = 9.5f;
        noteBased.parameterSnapshot.pitchDriftScale = 2.0f;
        noteBased.parameterSnapshot.parametersAuthored = true;
        auto outside = makeFullSegment(60, 70, 340.0f, PitchCorrectionSegment::Source::NoteBased);
        outside.parameterSnapshot.retuneSpeed = 0.7f;
        mixed.pitchCurve = std::make_shared<const PitchCurveSnapshot>(
            std::vector<float>(100, 220.0f), std::vector<float>(100, 1.0f),
            std::vector<PitchCorrectionSegment>{manual, noteBased, outside}, 10, 1000.0);
        checkPlan("delete plan mixed segments notes-primary", mixed, {0},
                  mixed.notesRevision, true);
        checkPlan("delete plan mixed segments notes-secondary", mixed, {0},
                  mixed.notesRevision, false);
        checkPlan("delete plan mixed segments multi-select", mixed, {0, 2},
                  mixed.notesRevision, true);
    }
    {
        EditableContentSnapshot cleared;
        cleared.notesRevision = 5;
        const F0Timeline timeline(10, 1000.0, 100);
        cleared.notes = {makeNote(timeline, 10, 20, 220.0f), makeNote(timeline, 40, 50, 246.94f)};
        PitchCorrectionSegment segment(
            10, 20, std::vector<float>(10, 300.0f),
            PitchCorrectionSegment::Source::NoteBased);
        cleared.pitchCurve = std::make_shared<const PitchCurveSnapshot>(
            std::vector<float>(100, 220.0f), std::vector<float>(100, 1.0f),
            std::vector<PitchCorrectionSegment>{segment}, 10, 1000.0);
        checkPlan("delete plan clears curve to empty after", cleared, {0},
                  cleared.notesRevision, true);
    }
    return ok;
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
    if (!testChangedSegmentWritesMatchesOldDiff()) {
        std::cerr << "Selected-note delete changed-segment diff oracle check failed\n";
        return 1;
    }
    if (!testDeletePlanMatchesOldOracle()) {
        std::cerr << "Selected-note delete plan oracle check failed\n";
        return 1;
    }
    return 0;
}

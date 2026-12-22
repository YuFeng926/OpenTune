#include "Utils/NoteResizeEdit.h"
#include <cmath>
#include <iostream>
#include <vector>

#include "TestAssert.h"

namespace {

using namespace OpenTune;

Note note(double start, double end, bool dirty = false)
{
    Note result;
    result.startTime = start;
    result.endTime = end;
    result.dirty = dirty;
    return result;
}

bool near(double left, double right)
{
    return OpenTune::TestSupport::nearlyEqual(left, right, 1.0e-6);
}

bool checkResizeWithinGaps()
{
    const std::vector<Note> notes = {
        note(0.0, 1.0), note(2.0, 4.0), note(5.0, 6.0)
    };
    const auto left = planNoteResizeEdit(notes, 1, NoteResizeEdge::Left, 1.5, 0.02);
    if (!near(left.afterNotes[1].startTime, 1.5)
        || left.afterNotes[0].endTime != 1.0
        || !left.afterNotes[1].dirty
        || !near(left.dirtyStartTime, 1.5)
        || left.dirtyEndTime != 4.0)
        return false;

    const auto right = planNoteResizeEdit(notes, 1, NoteResizeEdge::Right, 4.5, 0.02);
    return near(right.afterNotes[1].endTime, 4.5)
        && right.afterNotes[2].startTime == 5.0
        && !right.afterNotes[2].dirty
        && right.dirtyStartTime == 2.0
        && near(right.dirtyEndTime, 4.5);
}

bool checkNeighborYieldAndDirtyRanges()
{
    const auto left = planNoteResizeEdit(
        { note(1.0, 2.0), note(3.0, 5.0) }, 1, NoteResizeEdge::Left, 0.0, 0.02);
    if (!near(left.afterNotes[0].endTime, 1.02)
        || !left.afterNotes[0].dirty
        || !near(left.afterNotes[1].startTime, 1.02)
        || !near(left.dirtyStartTime, 1.0)
        || left.dirtyEndTime != 5.0)
        return false;

    const auto right = planNoteResizeEdit(
        { note(1.0, 3.0), note(4.0, 5.0) }, 0, NoteResizeEdge::Right, 6.0, 0.02);
    return near(right.afterNotes[0].endTime, 4.98)
        && near(right.afterNotes[1].startTime, 4.98)
        && right.afterNotes[1].dirty
        && right.dirtyStartTime == 1.0
        && right.dirtyEndTime == 5.0;
}

bool checkTargetMinimumDuration()
{
    const auto left = planNoteResizeEdit(
        { note(2.0, 2.1) }, 0, NoteResizeEdge::Left, 9.0, 0.02);
    const auto right = planNoteResizeEdit(
        { note(2.0, 2.1) }, 0, NoteResizeEdge::Right, -1.0, 0.02);
    return near(left.afterNotes[0].startTime, 2.08)
        && near(left.afterNotes[0].endTime - left.afterNotes[0].startTime, 0.02)
        && near(right.afterNotes[0].endTime, 2.02)
        && near(right.afterNotes[0].endTime - right.afterNotes[0].startTime, 0.02);
}

bool checkShortNeighborsKeepTheirEndpoints()
{
    const auto left = planNoteResizeEdit(
        { note(1.0, 1.01), note(2.0, 4.0) }, 1, NoteResizeEdge::Left, 0.0, 0.02);
    if (left.afterNotes[0].startTime != 1.0
        || left.afterNotes[0].endTime != 1.01
        || left.afterNotes[0].dirty
        || !near(left.afterNotes[1].startTime, 1.01))
        return false;

    const auto right = planNoteResizeEdit(
        { note(1.0, 3.0), note(4.0, 4.01) }, 0, NoteResizeEdge::Right, 6.0, 0.02);
    return right.afterNotes[1].startTime == 4.0
        && right.afterNotes[1].endTime == 4.01
        && !right.afterNotes[1].dirty
        && right.afterNotes[0].endTime == 4.0;
}

// 旧整表复制实现原样保留作 oracle（仅测试可达；生产唯一原语是 applyNoteResizeEdit）。
struct OracleNoteResizePlan
{
    std::vector<Note> afterNotes;
    double dirtyStartTime = 0.0;
    double dirtyEndTime = 0.0;
};

OracleNoteResizePlan oraclePlanNoteResizeEdit(const std::vector<Note>& notes,
                                              int noteIndex,
                                              NoteResizeEdge edge,
                                              double clampedTime,
                                              double minDuration)
{
    OracleNoteResizePlan plan;
    plan.afterNotes = notes;
    if (noteIndex < 0 || noteIndex >= static_cast<int>(plan.afterNotes.size())
        || edge == NoteResizeEdge::None)
        return plan;

    const auto index = static_cast<std::size_t>(noteIndex);
    const Note& originalTarget = notes[index];
    auto& target = plan.afterNotes[index];
    plan.dirtyStartTime = originalTarget.startTime;
    plan.dirtyEndTime = originalTarget.endTime;

    if (edge == NoteResizeEdge::Left) {
        double newStart = std::min(clampedTime, target.endTime - minDuration);
        newStart = std::max(0.0, newStart);
        if (noteIndex > 0) {
            const auto& prev = plan.afterNotes[index - 1];
            if (newStart < prev.endTime) {
                const double oldPrevEnd = prev.endTime;
                newStart = std::max(newStart, std::min(prev.endTime, prev.startTime + minDuration));
                if (newStart < prev.endTime) {
                    auto& yielded = plan.afterNotes[index - 1];
                    yielded.endTime = newStart;
                    yielded.dirty = true;
                    plan.dirtyStartTime = std::min(plan.dirtyStartTime, yielded.startTime);
                    plan.dirtyEndTime = std::max(plan.dirtyEndTime, oldPrevEnd);
                }
            }
        }
        target.startTime = newStart;
        plan.dirtyStartTime = std::min(plan.dirtyStartTime, target.startTime);
    } else if (edge == NoteResizeEdge::Right) {
        double newEnd = std::max(clampedTime, target.startTime + minDuration);
        if (noteIndex + 1 < static_cast<int>(plan.afterNotes.size())) {
            const auto& next = plan.afterNotes[index + 1];
            if (newEnd > next.startTime) {
                const double oldNextStart = next.startTime;
                newEnd = std::min(newEnd, std::max(next.startTime, next.endTime - minDuration));
                if (newEnd > next.startTime) {
                    auto& yielded = plan.afterNotes[index + 1];
                    yielded.startTime = newEnd;
                    yielded.dirty = true;
                    plan.dirtyStartTime = std::min(plan.dirtyStartTime, oldNextStart);
                    plan.dirtyEndTime = std::max(plan.dirtyEndTime, yielded.endTime);
                }
            }
        }
        target.endTime = newEnd;
        plan.dirtyEndTime = std::max(plan.dirtyEndTime, target.endTime);
    }

    target.dirty = true;
    return plan;
}

bool sameNote(const Note& left, const Note& right)
{
    return left.startTime == right.startTime
        && left.endTime == right.endTime
        && left.pitch == right.pitch
        && left.originalPitch == right.originalPitch
        && left.pitchOffset == right.pitchOffset
        && left.retuneSpeed == right.retuneSpeed
        && left.vibratoDepth == right.vibratoDepth
        && left.vibratoRate == right.vibratoRate
        && left.outputGainDb == right.outputGainDb
        && left.pitchDriftScale == right.pitchDriftScale
        && left.isVoiced == right.isVoiced
        && left.dirty == right.dirty
        && left.eq == right.eq;
}

bool sameNotes(const std::vector<Note>& left, const std::vector<Note>& right)
{
    if (left.size() != right.size())
        return false;
    for (std::size_t i = 0; i < left.size(); ++i)
        if (!sameNote(left[i], right[i]))
            return false;
    return true;
}

// 新旧逐值对拍：applyNoteResizeEdit 与旧整表 oracle、兼容适配 planNoteResizeEdit 三方一致。
bool matchesOracle(const char* name,
                   const std::vector<Note>& notes,
                   int noteIndex,
                   NoteResizeEdge edge,
                   double clampedTime,
                   double minDuration)
{
    const auto oracle = oraclePlanNoteResizeEdit(notes, noteIndex, edge, clampedTime, minDuration);
    std::vector<Note> after = notes;
    const auto result = applyNoteResizeEdit(after, noteIndex, edge, clampedTime, minDuration);
    const auto adapter = planNoteResizeEdit(notes, noteIndex, edge, clampedTime, minDuration);

    bool expectedGeometry = false;
    bool expectedChanged = false;
    int expectedYielded = -1;
    for (std::size_t i = 0; i < notes.size(); ++i) {
        const bool geometry = notes[i].startTime != oracle.afterNotes[i].startTime
            || notes[i].endTime != oracle.afterNotes[i].endTime;
        expectedGeometry = expectedGeometry || geometry;
        if (geometry && i != static_cast<std::size_t>(noteIndex))
            expectedYielded = static_cast<int>(i);
        expectedChanged = expectedChanged || !sameNote(notes[i], oracle.afterNotes[i]);
    }
    const int expectedTarget = (noteIndex >= 0 && noteIndex < static_cast<int>(notes.size())
                                && edge != NoteResizeEdge::None)
        ? noteIndex : -1;

    if (!sameNotes(after, oracle.afterNotes)
        || !sameNotes(adapter.afterNotes, oracle.afterNotes)
        || adapter.dirtyStartTime != oracle.dirtyStartTime
        || adapter.dirtyEndTime != oracle.dirtyEndTime
        || result.dirtyStartTime != oracle.dirtyStartTime
        || result.dirtyEndTime != oracle.dirtyEndTime
        || result.targetIndex != expectedTarget
        || result.yieldedIndex != expectedYielded
        || result.geometryChanged != expectedGeometry
        || result.changed != expectedChanged) {
        std::cerr << "applyNoteResizeEdit oracle mismatch: " << name << "\n";
        return false;
    }
    return true;
}

bool checkApplyMatchesOracle()
{
    const std::vector<Note> gaps{ note(0.0, 1.0), note(2.0, 4.0), note(5.0, 6.0) };
    const std::vector<Note> neighbors{ note(1.0, 2.0), note(3.0, 5.0) };
    const std::vector<Note> shortLeft{ note(1.0, 1.01), note(2.0, 4.0) };
    const std::vector<Note> shortRight{ note(1.0, 3.0), note(4.0, 4.01) };
    const std::vector<Note> multi{ note(0.0, 1.0), note(0.5, 2.0), note(1.0, 3.0),
                                   note(1.0, 1.0), note(4.0, 5.0, true) };
    const std::vector<Note> single{ note(2.0, 2.1) };
    const std::vector<Note> empty;

    return matchesOracle("gap left", gaps, 1, NoteResizeEdge::Left, 1.5, 0.02)
        && matchesOracle("gap right", gaps, 1, NoteResizeEdge::Right, 4.5, 0.02)
        && matchesOracle("neighbor yield left", neighbors, 1, NoteResizeEdge::Left, 0.0, 0.02)
        && matchesOracle("neighbor yield right", { note(1.0, 3.0), note(4.0, 5.0) },
                         0, NoteResizeEdge::Right, 6.0, 0.02)
        && matchesOracle("target minimum left", single, 0, NoteResizeEdge::Left, 9.0, 0.02)
        && matchesOracle("target minimum right", single, 0, NoteResizeEdge::Right, -1.0, 0.02)
        && matchesOracle("short neighbor left", shortLeft, 1, NoteResizeEdge::Left, 0.0, 0.02)
        && matchesOracle("short neighbor right", shortRight, 0, NoteResizeEdge::Right, 6.0, 0.02)
        && matchesOracle("empty", empty, 0, NoteResizeEdge::Left, 1.0, 0.02)
        && matchesOracle("edge none", gaps, 1, NoteResizeEdge::None, 1.5, 0.02)
        && matchesOracle("index below", gaps, -1, NoteResizeEdge::Left, 1.5, 0.02)
        && matchesOracle("index above", gaps, 3, NoteResizeEdge::Right, 4.5, 0.02)
        && matchesOracle("clamp zero", gaps, 1, NoteResizeEdge::Left, -5.0, 0.02)
        && matchesOracle("clamp end", gaps, 1, NoteResizeEdge::Right, 99.0, 0.02)
        && matchesOracle("multi left", multi, 1, NoteResizeEdge::Left, 0.0, 0.02)
        && matchesOracle("multi right", multi, 2, NoteResizeEdge::Right, 2.0, 0.02)
        && matchesOracle("multi middle", multi, 0, NoteResizeEdge::Right, 0.9, 0.02)
        && matchesOracle("dirty target", multi, 4, NoteResizeEdge::Left, 4.0, 0.02)
        && matchesOracle("zero length neighbor", multi, 2, NoteResizeEdge::Left, 0.9, 0.02);
}

} // namespace

int main()
{
    if (!checkResizeWithinGaps()) {
        std::cerr << "Note resize gap boundaries failed\n";
        return 1;
    }
    if (!checkNeighborYieldAndDirtyRanges()) {
        std::cerr << "Note resize neighbor yield/dirty range failed\n";
        return 1;
    }
    if (!checkTargetMinimumDuration()) {
        std::cerr << "Note resize target minimum duration failed\n";
        return 1;
    }
    if (!checkShortNeighborsKeepTheirEndpoints()) {
        std::cerr << "Note resize short-neighbor boundary failed\n";
        return 1;
    }
    if (!checkApplyMatchesOracle()) {
        std::cerr << "Note resize apply oracle equivalence failed\n";
        return 1;
    }
    return 0;
}

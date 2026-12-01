#include "DrawNoteEdit.h"

#include "NoteDraftEdit.h"
#include "PitchUtils.h"
#include <algorithm>
#include <cmath>
#include <utility>

namespace OpenTune {

namespace {

float calculateEffectivePIP(const EditableContentSnapshot& snapshot, const Note& note)
{
    if (snapshot.pitchCurve == nullptr || note.endTime <= note.startTime)
        return -1.0f;

    const auto& curve = *snapshot.pitchCurve;
    const auto& originalF0 = curve.getOriginalF0();
    const F0Timeline timeline(curve.getHopSize(), curve.getSampleRate(),
                              static_cast<int>(curve.size()));
    if (timeline.isEmpty())
        return -1.0f;

    const auto noteRange = timeline.nonEmptyRangeForTimes(note.startTime, note.endTime);
    if (noteRange.startFrame >= noteRange.endFrameExclusive)
        return -1.0f;

    const float pitchRatio = static_cast<float>(snapshot.pitchShiftSettings.getPitchRatio());
    std::vector<float> voicedF0;
    voicedF0.reserve(static_cast<std::size_t>(noteRange.endFrameExclusive - noteRange.startFrame));
    for (int frame = noteRange.startFrame; frame < noteRange.endFrameExclusive; ++frame) {
        const float effectiveF0 = originalF0[static_cast<std::size_t>(frame)] * pitchRatio;
        if (effectiveF0 > 0.0f)
            voicedF0.push_back(effectiveF0);
    }

    if (voicedF0.empty())
        return -1.0f;

    std::sort(voicedF0.begin(), voicedF0.end());
    return voicedF0[voicedF0.size() / 2];
}

} // namespace

DrawNoteEditPlan planDrawNoteEdit(const EditableContentSnapshot& snapshot,
                                  const DrawNoteEditInput& input,
                                  uint64_t expectedNotesRevision)
{
    DrawNoteEditPlan plan;
    if (snapshot.notesRevision != expectedNotesRevision) {
        plan.status = DrawNotePlanStatus::StaleRevision;
        return plan;
    }

    plan.afterNotes = snapshot.notes;
    if (input.pitch <= 0.0f)
        return plan;

    std::vector<Note> updatedNotes;
    updatedNotes.reserve(plan.afterNotes.size() + 2);
    for (const auto& note : plan.afterNotes) {
        const bool overlaps = note.endTime > input.startSeconds
            && note.startTime < input.endSeconds;
        if (!overlaps) {
            updatedNotes.push_back(note);
            continue;
        }

        if (note.startTime < input.startSeconds) {
            Note left = note;
            left.endTime = input.startSeconds;
            if (left.endTime > left.startTime)
                updatedNotes.push_back(left);
        }

        if (note.endTime > input.endSeconds) {
            Note right = note;
            right.startTime = input.endSeconds;
            if (right.endTime > right.startTime)
                updatedNotes.push_back(right);
        }
    }

    Note newNote;
    newNote.startTime = input.startSeconds;
    newNote.endTime = input.endSeconds;
    newNote.pitch = input.pitch;
    newNote.pitchOffset = 0.0f;
    newNote.retuneSpeed = input.retuneSpeed;
    newNote.vibratoDepth = input.vibratoDepth;
    newNote.vibratoRate = input.vibratoRate;
    newNote.dirty = true;

    const float newPip = calculateEffectivePIP(snapshot, newNote);
    if (newPip > 0.0f) {
        const float sourceMidi = PitchUtils::freqToMidi(newPip);
        newNote.pitch = PitchUtils::midiToFreq(std::round(sourceMidi));
        newNote.originalPitch = newPip;

        const float targetMidi = PitchUtils::freqToMidi(input.pitch);
        newNote.pitchOffset = targetMidi - std::round(sourceMidi);
    } else {
        newNote.pitch = input.pitch;
        newNote.originalPitch = input.pitch;
        newNote.pitchOffset = 0.0f;
    }

    plan.insertedNote = newNote;
    NoteSequence finalSequence;
    finalSequence.setNotesSorted(updatedNotes);
    finalSequence.insertNoteSorted(newNote);
    plan.afterNotes = finalSequence.getNotes();
    auto noteDraftPlan = planNoteDraftEdit(snapshot.notes, plan.afterNotes);
    if (noteDraftPlan.status == NoteDraftEditStatus::NoChange) {
        plan.status = DrawNotePlanStatus::NoChange;
        return plan;
    }
    plan.beforePatch = std::move(noteDraftPlan.beforePatch);
    plan.afterPatch = std::move(noteDraftPlan.afterPatch);
    // N = 被替换音符旧秒区 ∪ 新音符秒区：draft patch 的秒区（旧记录 ∪ 新记录）。
    plan.noteRanges = {plan.beforePatch.affectedRange, plan.afterPatch.affectedRange};

    if (snapshot.pitchCurve != nullptr) {
        const auto& curveSnapshot = snapshot.pitchCurve;
        const F0Timeline timeline(curveSnapshot->getHopSize(), curveSnapshot->getSampleRate(),
                                  static_cast<int>(curveSnapshot->size()));
        // 写区 = 新音符帧体（两端 exclusiveFrameAt）：帧空时没有曲线写区，
        // 只走音符拓扑提交，不把画笔秒区扩成整帧。
        const F0FrameRange noteRange = noteFrameBody(newNote, timeline);
        if (!noteRange.isEmpty()) {
            NoteGeneratorParams params;
            params.retuneSpeed = input.retuneSpeed;
            params.vibratoDepth = input.vibratoDepth;
            params.vibratoRate = input.vibratoRate;
            // 唯一修正规划：noteRange 扩张、完整手工段覆盖与烘焙共用共享 planner。
            const auto correction = ContentEditCommands::planNoteCorrectionInRanges(
                snapshot, plan.afterNotes, {noteRange}, plan.noteRanges, params);
            if (correction) {
                plan.pitchCurveEdited = true;
                plan.affectedRange = correction->writes.front();
                plan.segmentsToCommit = correction->segments;
                plan.joinAt = correction->joinAt;
            }
        }
    }

    plan.status = DrawNotePlanStatus::Ready;
    return plan;
}

} // namespace OpenTune

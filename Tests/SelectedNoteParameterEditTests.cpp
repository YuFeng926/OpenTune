#include "ContentEditCommandsStub.h"
#include "Content/ContentPatchGeometry.h"
#include "Content/EditableContentSnapshot.h"
#include "Utils/PitchUtils.h"
#include "Utils/PianoRollEditAction.h"
#include "Utils/SelectedNoteParameterEdit.h"
#include "Content/ContentPatchGeometry.h"
#include <algorithm>
#include <cmath>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace {

using namespace OpenTune;
using namespace OpenTune::TestSupport;

bool sameNote(const Note& left, const Note& right)
{
    return left.startTime == right.startTime
        && left.endTime == right.endTime
        && left.pitch == right.pitch
        && left.pitchOffset == right.pitchOffset
        && left.originalPitch == right.originalPitch
        && left.retuneSpeed == right.retuneSpeed
        && left.vibratoDepth == right.vibratoDepth
        && left.vibratoRate == right.vibratoRate
        && left.pitchDriftScale == right.pitchDriftScale
        && left.dirty == right.dirty;
}

bool sameNotes(const std::vector<Note>& left, const std::vector<Note>& right)
{
    if (left.size() != right.size())
        return false;
    for (size_t i = 0; i < left.size(); ++i) {
        if (!sameNote(left[i], right[i]))
            return false;
    }
    return true;
}

bool sameSegment(const PitchCorrectionSegment& left, const PitchCorrectionSegment& right)
{
    return left.startFrame == right.startFrame
        && left.endFrame == right.endFrame
        && left.f0Data == right.f0Data
        && left.baseF0Data == right.baseF0Data
        && left.parameterSnapshot.retuneSpeed == right.parameterSnapshot.retuneSpeed
        && left.parameterSnapshot.vibratoDepth == right.parameterSnapshot.vibratoDepth
        && left.parameterSnapshot.vibratoRate == right.parameterSnapshot.vibratoRate
        && left.parameterSnapshot.pitchDriftScale == right.parameterSnapshot.pitchDriftScale
        && left.source == right.source;
}

bool sameSegments(const std::vector<PitchCorrectionSegment>& left,
                  const std::vector<PitchCorrectionSegment>& right)
{
    if (left.size() != right.size())
        return false;
    for (size_t i = 0; i < left.size(); ++i) {
        if (!sameSegment(left[i], right[i]))
            return false;
    }
    return true;
}

std::vector<PitchCorrectionSegment> segmentsInRange(
    const std::vector<PitchCorrectionSegment>& segments, int start, int end)
{
    return clipSegmentsToFrameRange(segments, start, end);
}

EditableContentSnapshot makeSnapshot()
{
    EditableContentSnapshot snapshot;
    Note selected;
    selected.startTime = 0.2;
    selected.endTime = 0.5;
    selected.pitch = 246.94f;
    selected.originalPitch = 220.0f;
    selected.retuneSpeed = 0.15f;
    selected.vibratoDepth = 0.0f;
    selected.vibratoRate = 7.5f;

    Note adjacent = selected;
    adjacent.startTime = 0.55;
    adjacent.endTime = 0.8;
    adjacent.pitch = 261.63f;
    adjacent.originalPitch = 220.0f;
    snapshot.notes = {selected, adjacent};
    snapshot.pitchShiftSettings = PitchShiftSettings{2, 0};

    std::vector<float> originalF0(200, 220.0f);
    std::vector<float> originalEnergy(200, 1.0f);
    PitchCorrectionSegment crossing(0, 10,
                                    {220.0f, 221.0f, 222.0f, 223.0f, 224.0f,
                                     225.0f, 226.0f, 227.0f, 228.0f, 229.0f},
                                    PitchCorrectionSegment::Source::HandDraw);
    crossing.baseF0Data = {210.0f, 211.0f, 212.0f, 213.0f, 214.0f,
                           215.0f, 216.0f, 217.0f, 218.0f, 219.0f};
    snapshot.pitchCurve = std::make_shared<const PitchCurveSnapshot>(
        std::move(originalF0), std::move(originalEnergy),
        std::vector<PitchCorrectionSegment>{std::move(crossing)}, 10, 1000.0);
    return snapshot;
}

class CorrectionPlanningCommands final : public ContentEditCommandsStub
{
public:
    std::optional<ContentNoteCorrectionPlan> planNoteCorrection(
        const EditableContentSnapshot& snapshot, const std::vector<Note>& notes,
        const EditScope& scope,
        const NoteGeneratorParams& params) const override
    {
        if (snapshot.pitchCurve == nullptr || scope.writes.empty())
            return std::nullopt;
        const auto groups = correctionGroupsForWrites(static_cast<int>(snapshot.pitchCurve->size()), scope.writes);
        if (groups.empty())
            return std::nullopt;
        auto curve = PitchCurve::fromSnapshot(snapshot.pitchCurve);
        ContentNoteCorrectionPlan plan;
        plan.writes = scope.writes;
        plan.noteRanges = scope.noteRanges;
        plan.notes = notes;
        plan.affectedRange = groups.front().calculation;
        for (const auto& group : groups) {
            plan.affectedRange.startFrame = std::min(plan.affectedRange.startFrame, group.calculation.startFrame);
            plan.affectedRange.endFrameExclusive = std::max(
                plan.affectedRange.endFrameExclusive, group.calculation.endFrameExclusive);
        }
        plan.correctedCurve = curve->applyCorrectionToGroups(
            notes, groups, static_cast<float>(snapshot.pitchShiftSettings.getPitchRatio()),
            params.retuneSpeed, params.vibratoDepth, params.vibratoRate, params.pitchDriftScale);
        plan.segments = captureSegments(plan.correctedCurve->getCorrectionSegments(), scope.writes).segments;
        return plan;
    }
};

bool checkPurePlanForParameter(AudioEditingScheme::ParameterId id, float value,
                               float retuneDefault, float depthDefault, float rateDefault)
{
    const auto snapshot = makeSnapshot();
    const ContentKey key{DomainKind::StandaloneClip, 77, 0};
    const std::vector<int> selectedIndices{0};
    const CorrectionPlanningCommands commands;
    const auto patch = planSelectedNoteParameterEdit(
        commands, key, snapshot, selectedIndices,
        snapshot.notesRevision, id, value,
        retuneDefault, depthDefault, rateDefault);
    if (!patch || !patch->changed || patch->contentKey != key)
        return false;

    auto legacyAfterNotes = snapshot.notes;
    auto& selected = legacyAfterNotes[0];
    selected.dirty = true;
    switch (id) {
        case AudioEditingScheme::ParameterId::RetuneSpeed: selected.retuneSpeed = value; break;
        case AudioEditingScheme::ParameterId::VibratoDepth: selected.vibratoDepth = value; break;
        case AudioEditingScheme::ParameterId::VibratoRate: selected.vibratoRate = value; break;
        case AudioEditingScheme::ParameterId::NoteSplit: return false;
    }

    const auto curveSnapshot = snapshot.pitchCurve;
    const F0Timeline timeline(curveSnapshot->getHopSize(), curveSnapshot->getSampleRate(),
                              static_cast<int>(curveSnapshot->size()));
    const auto editRange = timeline.rangeForTimes(selected.startTime, selected.endTime);
    const auto scope = scopeForNotes(timeline, legacyAfterNotes, {0});
    const auto groups = correctionGroupsForWrites(static_cast<int>(curveSnapshot->size()), scope.writes);
    auto legacyCurve = PitchCurve::fromSnapshot(curveSnapshot);
    const auto legacyAfterCurve = legacyCurve->applyCorrectionToRange(
        legacyAfterNotes,
        editRange.startFrame,
        editRange.endFrameExclusive,
        static_cast<float>(snapshot.pitchShiftSettings.getPitchRatio()),
        retuneDefault,
        depthDefault,
        rateDefault);
    if (groups.size() != 1 || patch->writes.size() != 1
        || patch->writes[0].startFrame != editRange.startFrame
        || patch->writes[0].endFrameExclusive != editRange.endFrameExclusive)
        return false;
    const auto affectedRange = groups.front().calculation;
    return patch->affectedRange.startFrame == affectedRange.startFrame
        && patch->affectedRange.endFrameExclusive == affectedRange.endFrameExclusive
        && sameNotes(patch->afterNotes, legacyAfterNotes)
        && sameSegments(patch->afterSegments,
                        segmentsInRange(legacyAfterCurve->getCorrectionSegments(),
                                        editRange.startFrame, editRange.endFrameExclusive));
}

bool checkStaleNotesRevisionRejected()
{
    const auto snapshot = makeSnapshot();
    const ContentKey key{DomainKind::StandaloneClip, 77, 0};
    const ContentEditCommandsStub commands;
    const auto patch = planSelectedNoteParameterEdit(
        commands, key, snapshot, {0}, snapshot.notesRevision + 1,
        AudioEditingScheme::ParameterId::RetuneSpeed, 0.8f, 0.15f, 0.0f, 7.5f);
    return !patch;
}

bool checkSharedNoteValuePlanner()
{
    const ContentEditCommandsStub commands;
    const auto snapshot = makeSnapshot();

    ContentNoteValueEditRequest targetRequest;
    ContentNoteValueEdit target{ContentNoteValueEdit::Kind::TargetPitch, 0};
    target.targetMidi = 69.0;
    targetRequest.edits.push_back(target);
    const auto targetPlan = commands.planNoteValueEdit(snapshot.notes, targetRequest);
    if (targetPlan.changedPositions != std::vector<std::size_t>{0}
        || std::abs(targetPlan.notes[0].getAdjustedPitch() - 440.0f) > 0.01f
        || targetPlan.notes[0].pitchOffset != 0.0f
        || !targetPlan.notes[0].dirty)
        return false;

    ContentNoteValueEditRequest centsRequest;
    ContentNoteValueEdit cents{ContentNoteValueEdit::Kind::ShiftCents, 0};
    cents.deltaCents = 25.0;
    centsRequest.edits.push_back(cents);
    const auto centsPlan = commands.planNoteValueEdit(snapshot.notes, centsRequest);
    if (centsPlan.notes[0].pitchOffset != 0.25f || !centsPlan.notes[0].dirty)
        return false;

    ContentNoteValueEditRequest offsetRequest;
    ContentNoteValueEdit offset{ContentNoteValueEdit::Kind::SetPitchOffset, 0};
    offset.pitchOffset = -0.5;
    offsetRequest.edits.push_back(offset);
    const auto offsetPlan = commands.planNoteValueEdit(snapshot.notes, offsetRequest);
    if (offsetPlan.changedPositions != std::vector<std::size_t>{0}
        || offsetPlan.notes[0].pitchOffset != -0.5f
        || !offsetPlan.notes[0].dirty)
        return false;

    auto offsetNote = snapshot.notes[0];
    offsetNote.pitchOffset = 0.25f;
    const std::vector<Note> offsetNotes{offsetNote};
    ContentNoteValueEditRequest sameEffectivePitchRequest;
    ContentNoteValueEdit sameEffectivePitch{ContentNoteValueEdit::Kind::TargetPitch, 0};
    sameEffectivePitch.targetMidi = PitchUtils::freqToMidi(offsetNote.getAdjustedPitch());
    sameEffectivePitchRequest.edits.push_back(sameEffectivePitch);
    const auto sameEffectivePitchPlan = commands.planNoteValueEdit(offsetNotes, sameEffectivePitchRequest);
    if (!sameEffectivePitchPlan.changedPositions.empty()
        || sameEffectivePitchPlan.notes[0].pitchOffset != offsetNote.pitchOffset)
        return false;

    ContentNoteValueEditRequest parameterRequest;
    ContentNoteValueEdit parameters{ContentNoteValueEdit::Kind::Parameters, 0};
    parameters.retuneSpeed = 1.2;
    parameters.vibratoDepth = 120.0;
    parameters.vibratoRate = 2.0;
    parameters.pitchDriftScale = 2.5;
    parameterRequest.edits.push_back(parameters);
    const auto parameterPlan = commands.planNoteValueEdit(snapshot.notes, parameterRequest);
    return parameterPlan.changedPositions == std::vector<std::size_t>{0}
        && parameterPlan.notes[0].retuneSpeed == 1.0f
        && parameterPlan.notes[0].vibratoDepth == 100.0f
        && parameterPlan.notes[0].vibratoRate == 3.0f
        && parameterPlan.notes[0].pitchDriftScale == 2.5f;
}

bool checkSegmentSlices()
{
    PitchCorrectionSegment segment(5, 21, {}, PitchCorrectionSegment::Source::LineAnchor);
    segment.parameterSnapshot.retuneSpeed = 0.3f;
    segment.parameterSnapshot.vibratoDepth = 12.0f;
    segment.parameterSnapshot.vibratoRate = 8.0f;
    segment.parameterSnapshot.pitchDriftScale = 1.7f;
    for (int frame = 0; frame < 16; ++frame) {
        segment.f0Data.push_back(100.0f + static_cast<float>(frame));
        segment.baseF0Data.push_back(500.0f + 3.0f * static_cast<float>(frame));
    }

    const auto left = sliceCorrectionSegment(segment, 5, 9);
    const auto middle = sliceCorrectionSegment(segment, 9, 15);
    const auto right = sliceCorrectionSegment(segment, 15, 21);
    const auto twice = sliceCorrectionSegment(sliceCorrectionSegment(segment, 7, 18), 9, 15);
    if (left.f0Data != std::vector<float>({100, 101, 102, 103})
        || left.baseF0Data != std::vector<float>({500, 503, 506, 509})
        || middle.f0Data != std::vector<float>({104, 105, 106, 107, 108, 109})
        || middle.baseF0Data != std::vector<float>({512, 515, 518, 521, 524, 527})
        || right.f0Data != std::vector<float>({110, 111, 112, 113, 114, 115})
        || right.baseF0Data != std::vector<float>({530, 533, 536, 539, 542, 545})
        || !sameSegment(middle, twice))
        return false;

    auto noBase = segment;
    noBase.baseF0Data.clear();
    return sliceCorrectionSegment(noBase, 9, 15).baseF0Data.empty();
}

bool checkDisjointWritesPreserveContextFrames()
{
    const F0Timeline timeline(1, 1.0, 216);
    std::vector<Note> notes;
    const std::vector<std::pair<int, int>> noteFrames{{32, 64}, {64, 96}, {96, 120},
                                                       {120, 152}, {152, 184}};
    for (std::size_t i = 0; i < noteFrames.size(); ++i) {
        Note note;
        note.startTime = timeline.timeAtFrame(noteFrames[i].first);
        note.endTime = timeline.timeAtFrame(noteFrames[i].second);
        note.pitch = 220.0f;
        note.originalPitch = 220.0f;
        note.pitchOffset = static_cast<float>(i * 2);
        note.retuneSpeed = 0.2f;
        notes.push_back(note);
    }

    PitchCorrectionSegment left(92, 101, {}, PitchCorrectionSegment::Source::HandDraw);
    PitchCorrectionSegment center(106, 111, {}, PitchCorrectionSegment::Source::HandDraw);
    PitchCorrectionSegment right(116, 124, {}, PitchCorrectionSegment::Source::LineAnchor);
    for (auto* segment : {&left, &center, &right}) {
        for (int frame = segment->startFrame; frame < segment->endFrame; ++frame) {
            segment->f0Data.push_back(400.0f + static_cast<float>(frame));
            segment->baseF0Data.push_back(600.0f + static_cast<float>(frame));
        }
        segment->parameterSnapshot = {0.37f, 17.0f, 8.5f, 1.4f};
    }
    auto before = std::make_shared<const PitchCurveSnapshot>(
        std::vector<float>(216, 220.0f), std::vector<float>(216, 1.0f),
        std::vector<PitchCorrectionSegment>{left, center, right}, 1, 1.0);
    const auto scope = scopeForNotes(timeline, notes, {0, 1, 3, 4});
    const auto groups = correctionGroupsForWrites(216, scope.writes);
    if (scope.writes.size() != 2
        || scope.writes[0].startFrame != 32 || scope.writes[0].endFrameExclusive != 96
        || scope.writes[1].startFrame != 120 || scope.writes[1].endFrameExclusive != 184
        || groups.size() != 1 || groups.front().writes.size() != 2
        || groups.front().writes[0].startFrame != 32
        || groups.front().writes[0].endFrameExclusive != 96
        || groups.front().writes[1].startFrame != 120
        || groups.front().writes[1].endFrameExclusive != 184)
        return false;

    auto curve = PitchCurve::fromSnapshot(before);
    const auto after = curve->applyCorrectionToGroups(notes, groups, 1.0f, 0.2f, 0.0f, 7.5f);
    const auto frameState = [](const PitchCurveSnapshot& snapshot, int frame) {
        struct State {
            bool covered = false;
            float f0 = 0.0f;
            float base = 0.0f;
            bool hasBase = false;
            PitchCorrectionSegment::Source source = PitchCorrectionSegment::Source::None;
            PitchCorrectionSegment::ParameterSnapshot parameters;
        } state;
        for (const auto& segment : snapshot.getCorrectionSegments()) {
            if (frame < segment.startFrame || frame >= segment.endFrame)
                continue;
            const int offset = frame - segment.startFrame;
            state.covered = true;
            state.f0 = segment.f0Data[static_cast<std::size_t>(offset)];
            state.hasBase = !segment.baseF0Data.empty();
            if (state.hasBase)
                state.base = segment.baseF0Data[static_cast<std::size_t>(offset)];
            state.source = segment.source;
            state.parameters = segment.parameterSnapshot;
            break;
        }
        return state;
    };
    const auto originalLeft = frameState(*before, 96);
    const auto updatedLeft = frameState(*after, 96);
    const auto originalRight = frameState(*before, 119);
    const auto updatedRight = frameState(*after, 119);
    if (!originalLeft.covered || !updatedLeft.covered
        || originalLeft.source != PitchCorrectionSegment::Source::HandDraw
        || updatedLeft.source != PitchCorrectionSegment::Source::HandDraw
        || originalLeft.f0 != 496.0f || updatedLeft.f0 != 496.0f
        || originalLeft.base != 696.0f || updatedLeft.base != 696.0f
        || !originalRight.covered || !updatedRight.covered
        || originalRight.source != PitchCorrectionSegment::Source::LineAnchor
        || updatedRight.source != PitchCorrectionSegment::Source::LineAnchor
        || originalRight.f0 != 519.0f || updatedRight.f0 != 519.0f
        || originalRight.base != 719.0f || updatedRight.base != 719.0f)
        return false;
    for (int frame = 96; frame < 120; ++frame) {
        const auto original = frameState(*before, frame);
        const auto updated = frameState(*after, frame);
        if (original.covered != updated.covered || original.f0 != updated.f0
            || original.base != updated.base || original.hasBase != updated.hasBase
            || original.source != updated.source
            || original.parameters.retuneSpeed != updated.parameters.retuneSpeed
            || original.parameters.vibratoDepth != updated.parameters.vibratoDepth
            || original.parameters.vibratoRate != updated.parameters.vibratoRate
            || original.parameters.pitchDriftScale != updated.parameters.pitchDriftScale)
            return false;
    }

    const auto& afterSegments = after->getCorrectionSegments();
    const auto isNoteBasedAt = [&afterSegments](int frame) {
        return std::any_of(afterSegments.begin(), afterSegments.end(), [frame](const auto& segment) {
            return segment.startFrame <= frame && frame < segment.endFrame
                && segment.source == PitchCorrectionSegment::Source::NoteBased;
        });
    };
    return isNoteBasedAt(40) && isNoteBasedAt(130);
}

class SegmentStateCommands final : public ContentEditCommandsStub
{
public:
    std::vector<PitchCorrectionSegment> currentSegments;
    int commits = 0;

    ContentCommitSnapshot commitNotesAndSegmentsInRanges(
        ContentKey, std::vector<Note>, std::vector<PitchCorrectionSegment> segments,
        const std::vector<ContentEditRangeFrames>& ranges,
        const std::vector<NoteRangeSeconds>&,
        const std::vector<int>& joinAt) override
    {
        for (const auto& range : ranges)
            currentSegments = replaceSegmentsInFrameRange(
                currentSegments,
                clipSegmentsToFrameRange(segments, range.startFrame, range.endFrameExclusive),
                range.startFrame, range.endFrameExclusive);
        currentSegments = joinCapturedSegments(std::move(currentSegments), joinAt);
        ++commits;
        return {};
    }
};

bool checkSegmentJoinCapture()
{
    PitchCorrectionSegment original(0, 24, {}, PitchCorrectionSegment::Source::HandDraw);
    PitchCorrectionSegment independent(24, 27, {}, PitchCorrectionSegment::Source::HandDraw);
    original.parameterSnapshot = {0.4f, 21.0f, 9.0f, 1.3f};
    independent.parameterSnapshot = original.parameterSnapshot;
    for (int frame = original.startFrame; frame < original.endFrame; ++frame) {
        original.f0Data.push_back(200.0f + static_cast<float>(frame));
        original.baseF0Data.push_back(400.0f + static_cast<float>(frame));
    }
    independent.f0Data = {224.0f, 225.0f, 226.0f};
    independent.baseF0Data = {472.0f, 475.0f, 478.0f};
    const std::vector<PitchCorrectionSegment> before{original, independent};
    const std::vector<ContentEditRangeFrames> writes{{4, 8}, {12, 16}};
    const auto beforePatch = captureSegments(before, writes);
    auto after = before;
    for (const auto& write : writes) {
        PitchCorrectionSegment replacement(write.startFrame, write.endFrameExclusive, {},
                                            PitchCorrectionSegment::Source::NoteBased);
        replacement.parameterSnapshot = {0.4f, 21.0f, 9.0f, 1.3f};
        for (int frame = write.startFrame; frame < write.endFrameExclusive; ++frame) {
            replacement.f0Data.push_back(800.0f + static_cast<float>(frame));
            replacement.baseF0Data.push_back(900.0f + static_cast<float>(frame));
        }
        after = replaceSegmentsInFrameRange(after, {replacement}, write.startFrame, write.endFrameExclusive);
    }
    const auto afterPatch = captureSegments(after, writes);
    if (beforePatch.segments.size() != 2
        || beforePatch.joinAt != std::vector<int>({4, 8, 12, 16}))
        return false;

    const ContentKey key{DomainKind::StandaloneClip, 92, 4};
    auto commands = std::make_shared<SegmentStateCommands>();
    commands->currentSegments = after;
    UndoManager history;
    history.addAction(std::make_unique<PianoRollEditAction>(
        commands, key, "Edit note", std::vector<Note>{}, std::vector<Note>{},
        beforePatch.segments, afterPatch.segments, std::vector<NoteRangeSeconds>{}, writes,
        std::vector<float>{}, std::vector<float>{}, std::vector<F0FrameRange>{},
        std::vector<F0FrameRange>{}, beforePatch.joinAt, afterPatch.joinAt));

    for (int cycle = 0; cycle < 2; ++cycle) {
        if (history.undo() == nullptr || !sameSegments(commands->currentSegments, before)
            || history.redo() == nullptr || !sameSegments(commands->currentSegments, after))
            return false;
    }
    return commands->commits == 4 && history.cursor() == 1;
}

bool checkFrameSelectionWriteIntersection()
{
    const F0Timeline timeline(1, 1.0, 100);
    Note note;
    note.startTime = 32.0;
    note.endTime = 64.0;
    const auto noteScope = scopeForNotes(timeline, {note}, {0});
    const auto writes = intersectFrameRanges({{40, 44}}, noteScope.writes);
    if (writes.size() != 1 || writes[0].startFrame != 40 || writes[0].endFrameExclusive != 44
        || (writes[0].startFrame <= 55 && 55 < writes[0].endFrameExclusive))
        return false;

    const F0Timeline shortTimeline(10, 1000.0, 100);
    Note shortNote;
    shortNote.startTime = 0.201;
    shortNote.endTime = 0.204;
    return shortTimeline.exclusiveFrameAt(shortNote.startTime) == 21
        && shortTimeline.exclusiveFrameAt(shortNote.endTime) == 21
        && !noteBodyOverlapsFrameRange(shortTimeline, shortNote, 21, 96);
}

bool checkEditScopesAndCorrectionGroups()
{
    const F0Timeline timeline(1, 1.0, 200);
    Note second;
    second.startTime = 11.0;
    second.endTime = 20.0;
    Note first;
    first.startTime = 0.0;
    first.endTime = 10.0;
    const auto scope = scopeForNotes(timeline, {second, first}, {1, 0, 1});
    if (scope.writes.size() != 2
        || scope.writes[0].startFrame != 0 || scope.writes[0].endFrameExclusive != 10
        || scope.writes[1].startFrame != 11 || scope.writes[1].endFrameExclusive != 20)
        return false;

    for (const auto [gap, expectedGroups] : {std::pair{1, 1}, {32, 1}, {33, 2}}) {
        const std::vector<ContentEditRangeFrames> writes{{0, 10}, {10 + gap, 20 + gap}};
        const auto groups = correctionGroupsForWrites(200, writes);
        if (groups.size() != static_cast<std::size_t>(expectedGroups)
            || groups.front().writes.size() != (expectedGroups == 1 ? 2u : 1u))
            return false;
        if (expectedGroups == 2 && groups.back().writes.size() != 1)
            return false;
    }
    return true;
}

class RecordingCommands final : public ContentEditCommandsStub
{
public:
    ContentKey lastKey;
    std::vector<Note> lastNotes;
    std::vector<PitchCorrectionSegment> lastSegments;
    ContentEditRangeFrames lastRange;
    std::vector<ContentEditRangeFrames> lastRanges;
    std::vector<NoteRangeSeconds> lastNoteRanges;
    int commits = 0;

    bool replaceContentNotesForFullMutation(ContentKey, std::vector<Note>) override { return false; }
    ContentCommitSnapshot commitNoteTopologyPatch(ContentKey, ContentNoteRangePatch) override { return {}; }
    ContentCommitSnapshot commitNotesAndSegments(
        ContentKey key, std::vector<Note> notes, std::vector<PitchCorrectionSegment> segments,
        ContentEditRangeFrames range, const std::vector<NoteRangeSeconds>& noteRanges) override
    {
        lastKey = key;
        lastNotes = std::move(notes);
        lastSegments = std::move(segments);
        lastRange = range;
        lastNoteRanges = noteRanges;
        ++commits;
        return {};
    }
    ContentCommitSnapshot commitNotesAndSegmentsInRanges(
        ContentKey key, std::vector<Note> notes, std::vector<PitchCorrectionSegment> segments,
        const std::vector<ContentEditRangeFrames>& ranges,
        const std::vector<NoteRangeSeconds>& noteRanges,
        const std::vector<int>&) override
    {
        lastRanges = ranges;
        lastNoteRanges = noteRanges;
        if (ranges.size() != 1)
            return {};
        return commitNotesAndSegments(key, std::move(notes), std::move(segments), ranges.front(), noteRanges);
    }
    ContentCommitSnapshot commitNotesAndSegmentsWithOriginalF0(
        ContentKey, std::vector<Note>, std::vector<PitchCorrectionSegment>, ContentEditRangeFrames,
        const std::vector<NoteRangeSeconds>&, std::vector<float>,
        std::optional<std::vector<F0FrameRange>>, const std::vector<int>&) override { return {}; }
    bool setTimeGrid(ContentKey, std::shared_ptr<const TimeGridSnapshot>) override { return false; }
    bool applyPitchShiftState(ContentKey, const PitchShiftEditState&) override { return false; }
};

bool checkEditActionUsesBoundContentKey()
{
    const ContentKey key{DomainKind::StandaloneClip, 91, 4};
    auto commands = std::make_shared<RecordingCommands>();
    Note before;
    before.startTime = 0.2;
    before.endTime = 0.4;
    before.retuneSpeed = 0.15f;
    Note after = before;
    after.retuneSpeed = 0.8f;
    PitchCorrectionSegment beforeSegment(12, 14, {220.0f, 221.0f},
                                         PitchCorrectionSegment::Source::NoteBased);
    PitchCorrectionSegment afterSegment(12, 14, {240.0f, 241.0f},
                                        PitchCorrectionSegment::Source::NoteBased);

    PianoRollEditAction action(
        commands, key, "Edit note", {before}, {after}, {beforeSegment}, {afterSegment},
        std::vector<NoteRangeSeconds>{{0.2, 0.4}},
        std::vector<ContentEditRangeFrames>{{12, 14}});
    action.undo();
    if (commands->commits != 1 || commands->lastKey != key
        || !sameNotes(commands->lastNotes, {before})
        || !sameSegments(commands->lastSegments, {beforeSegment}))
        return false;

    action.redo();
    return commands->commits == 2 && commands->lastKey == key
        && sameNotes(commands->lastNotes, {after})
        && sameSegments(commands->lastSegments, {afterSegment});
}

} // namespace

int main()
{
    const auto check = [](bool passed, const char* name) {
        if (!passed)
            std::cerr << name << " failed\n";
        return passed;
    };
    if (!check(checkPurePlanForParameter(AudioEditingScheme::ParameterId::RetuneSpeed,
                                         0.8f, 0.22f, 0.0f, 7.5f), "Retune plan")
        || !check(checkPurePlanForParameter(AudioEditingScheme::ParameterId::VibratoDepth,
                                            35.0f, 0.15f, 0.0f, 7.5f), "Vibrato depth plan")
        || !check(checkPurePlanForParameter(AudioEditingScheme::ParameterId::VibratoRate,
                                            9.0f, 0.15f, 0.0f, 7.5f), "Vibrato rate plan")
        || !check(checkSharedNoteValuePlanner(), "Shared note value planner")
        || !check(checkStaleNotesRevisionRejected(), "Stale revision")
        || !check(checkSegmentSlices(), "Segment slices")
        || !check(checkEditScopesAndCorrectionGroups(), "Edit scopes and groups")
        || !check(checkFrameSelectionWriteIntersection(), "Frame-selection write intersection")
        || !check(checkSegmentJoinCapture(), "Segment join capture")
        || !check(checkDisjointWritesPreserveContextFrames(), "Disjoint writes preserve context")
        || !check(checkEditActionUsesBoundContentKey(), "Edit action undo/redo"))
        return 1;
    return 0;
}

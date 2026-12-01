#include "ContentEditCommandsStub.h"
#include "Content/ContentPatchGeometry.h"
#include "Content/EditableContentSnapshot.h"
#include "Utils/PianoRollEditAction.h"
#include "Utils/SelectedNoteParameterEdit.h"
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

    // 远离前两个音符的第三个音符：用于验证两段选区之间的空档不被重算。
    Note distant = selected;
    distant.startTime = 2.0;
    distant.endTime = 2.3;
    distant.pitch = 293.66f;
    distant.originalPitch = 220.0f;

    snapshot.notes = {selected, adjacent, distant};
    snapshot.pitchShiftSettings = PitchShiftSettings{2, 0};

    std::vector<float> originalF0(300, 220.0f);
    std::vector<float> originalEnergy(300, 1.0f);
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

bool checkPurePlanForParameter(AudioEditingScheme::ParameterId id, float value,
                               float retuneDefault, float depthDefault, float rateDefault)
{
    const auto snapshot = makeSnapshot();
    const ContentKey key{DomainKind::StandaloneClip, 77, 0};
    // 选中第 1、3 个音符：中间第 2 个音符不在任何选中范围内。
    const std::vector<int> selectedIndices{0, 2};
    const ContentEditCommandsStub commands;
    const auto patch = planSelectedNoteParameterEdit(
        commands, key, snapshot, selectedIndices,
        snapshot.notesRevision, id, value,
        retuneDefault, depthDefault, rateDefault);
    if (!patch || !patch->changed || patch->contentKey != key)
        return false;

    auto expectedAfterNotes = snapshot.notes;
    for (const int index : selectedIndices) {
        auto& note = expectedAfterNotes[static_cast<std::size_t>(index)];
        note.dirty = true;
        switch (id) {
            case AudioEditingScheme::ParameterId::RetuneSpeed: note.retuneSpeed = value; break;
            case AudioEditingScheme::ParameterId::VibratoDepth: note.vibratoDepth = value; break;
            case AudioEditingScheme::ParameterId::VibratoRate: note.vibratoRate = value; break;
            case AudioEditingScheme::ParameterId::NoteSplit: return false;
        }
    }
    if (!sameNotes(patch->afterNotes, expectedAfterNotes))
        return false;

    const auto curveSnapshot = snapshot.pitchCurve;
    const auto noteRanges = ContentEditCommands::noteFrameRanges(*curveSnapshot, expectedAfterNotes, {0, 2});
    if (noteRanges.size() != 2 || patch->affectedRanges.size() != 2)
        return false;
    if (noteRanges[0].startFrame != 20 || noteRanges[0].endFrameExclusive != 50
        || noteRanges[1].startFrame != 200 || noteRanges[1].endFrameExclusive != 230)
        return false;

    // 写区只覆盖被编辑音符的帧体与相交手工段，不再按上下文扩区。
    const auto expectedFirst = expandRangeToCoverWholeManualSegments(
        curveSnapshot->getCorrectionSegments(), noteRanges[0]);
    const auto expectedSecond = expandRangeToCoverWholeManualSegments(
        curveSnapshot->getCorrectionSegments(), noteRanges[1]);
    if (patch->affectedRanges[0].startFrame != expectedFirst.startFrame
        || patch->affectedRanges[0].endFrameExclusive != expectedFirst.endFrameExclusive
        || patch->affectedRanges[1].startFrame != expectedSecond.startFrame
        || patch->affectedRanges[1].endFrameExclusive != expectedSecond.endFrameExclusive)
        return false;

    // N = 被编辑音符的旧秒区 ∪ 新秒区。
    if (patch->noteRanges.size() != 2
        || patch->noteRanges[0].startSeconds != 0.2 || patch->noteRanges[0].endSeconds != 0.5
        || patch->noteRanges[1].startSeconds != 2.0 || patch->noteRanges[1].endSeconds != 2.3)
        return false;

    // 两段之间的空档不进入任何范围，空档内的曲线段全部保持原样。
    const int gapFrame = (patch->affectedRanges[0].endFrameExclusive
                          + patch->affectedRanges[1].startFrame) / 2;
    for (const auto& range : patch->affectedRanges)
        if (gapFrame >= range.startFrame && gapFrame < range.endFrameExclusive)
            return false;
    if (patch->afterSegments.empty())
        return false;
    for (const auto& segment : patch->afterSegments)
        if (!std::any_of(patch->affectedRanges.begin(), patch->affectedRanges.end(),
                         [&segment](const F0FrameRange& range) {
                             return segment.startFrame >= range.startFrame
                                 && segment.endFrame <= range.endFrameExclusive;
                         }))
            return false;

    // 写区外的手工段不进写回集：手工段原样留在内容里，不被写区切分。
    const auto& beforeSegments = curveSnapshot->getCorrectionSegments();
    const auto handDraw = std::find_if(beforeSegments.begin(), beforeSegments.end(),
                                       [](const PitchCorrectionSegment& segment) {
                                           return segment.source == PitchCorrectionSegment::Source::HandDraw;
                                       });
    if (handDraw == beforeSegments.end())
        return false;
    const auto kept = std::find_if(patch->afterSegments.begin(), patch->afterSegments.end(),
                                   [&handDraw](const PitchCorrectionSegment& segment) {
                                       return segment.startFrame == handDraw->startFrame
                                           && segment.endFrame == handDraw->endFrame;
                                   });
    return kept == patch->afterSegments.end();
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

class RecordingCommands final : public ContentEditCommandsStub
{
public:
    ContentKey lastKey;
    std::vector<Note> lastNotes;
    std::vector<PitchCorrectionSegment> lastSegments;
    ContentEditRangeFrames lastRange;
    std::vector<ContentEditRangeFrames> lastWrites;
    std::vector<NoteRangeSeconds> lastNoteRanges;
    std::vector<int> lastJoinAt;
    int commits = 0;

    bool replaceContentNotesForFullMutation(ContentKey, std::vector<Note>) override { return false; }
    ContentCommitSnapshot commitNoteTopologyPatch(ContentKey, ContentNoteRangePatch) override { return {}; }
    ContentEditCommitResult commitNotesAndSegmentsUndoableInRanges(
        ContentKey key, std::vector<Note> notes, std::vector<PitchCorrectionSegment> segments,
        const std::vector<ContentEditRangeFrames>& writes, std::vector<NoteRangeSeconds> noteRanges,
        const juce::String&, std::vector<int> joinAt) override
    {
        lastKey = key;
        lastNotes = std::move(notes);
        lastSegments = std::move(segments);
        lastWrites = writes;
        lastNoteRanges = std::move(noteRanges);
        lastJoinAt = std::move(joinAt);
        ++commits;
        return {};
    }
    ContentCommitSnapshot commitNotesAndSegments(
        ContentKey key, std::vector<Note> notes, std::vector<PitchCorrectionSegment> segments,
        ContentEditRangeFrames write, std::vector<NoteRangeSeconds> noteRanges,
        std::vector<int> joinAt) override
    {
        lastKey = key;
        lastNotes = std::move(notes);
        lastSegments = std::move(segments);
        lastRange = write;
        lastNoteRanges = std::move(noteRanges);
        lastJoinAt = std::move(joinAt);
        ++commits;
        return {};
    }
    ContentCommitSnapshot commitNotesAndSegmentsInRanges(
        ContentKey key, std::vector<Note> notes, std::vector<PitchCorrectionSegment> segments,
        const std::vector<ContentEditRangeFrames>& writes, std::vector<NoteRangeSeconds> noteRanges,
        std::vector<int> joinAt) override
    {
        if (writes.size() != 1)
            return {};
        return commitNotesAndSegments(key, std::move(notes), std::move(segments), writes.front(),
                                      std::move(noteRanges), std::move(joinAt));
    }
    ContentCommitSnapshot commitNotesAndSegmentsWithOriginalF0(
        ContentKey, std::vector<Note>, std::vector<PitchCorrectionSegment>, ContentEditRangeFrames,
        std::vector<NoteRangeSeconds>, std::vector<float>, std::optional<std::vector<F0FrameRange>>,
        std::vector<int>) override { return {}; }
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
        std::vector<ContentEditRangeFrames>{{12, 14}},
        std::vector<NoteRangeSeconds>{{0.2, 0.4}}, std::vector<NoteRangeSeconds>{{0.2, 0.4}},
        std::vector<int>{}, std::vector<int>{});
    action.undo();
    if (commands->commits != 1 || commands->lastKey != key
        || !sameNotes(commands->lastNotes, {before})
        || !sameSegments(commands->lastSegments, {beforeSegment})
        || commands->lastNoteRanges.size() != 1
        || commands->lastNoteRanges[0].startSeconds != 0.2
        || commands->lastNoteRanges[0].endSeconds != 0.4)
        return false;

    action.redo();
    return commands->commits == 2 && commands->lastKey == key
        && sameNotes(commands->lastNotes, {after})
        && sameSegments(commands->lastSegments, {afterSegment})
        && commands->lastNoteRanges.size() == 1;
}

// 帧空短音（0.201–0.205 落进同一帧）没有曲线写区：字段改动必须按 N 纯音符提交，
// 不能只报 Applied 而不落库。
bool testFrameEmptyShortNoteParameterEditCommits()
{
    EditableContentSnapshot snapshot;
    snapshot.notesRevision = 21;
    Note shortNote;
    shortNote.startTime = 0.201;
    shortNote.endTime = 0.205;
    shortNote.pitch = 330.0f;
    shortNote.originalPitch = 330.0f;
    shortNote.retuneSpeed = 0.15f;
    shortNote.vibratoDepth = 0.0f;
    shortNote.vibratoRate = 7.5f;
    snapshot.notes = {shortNote};
    snapshot.pitchCurve = std::make_shared<const PitchCurveSnapshot>(
        std::vector<float>(300, 330.0f), std::vector<float>(300, 1.0f),
        std::vector<PitchCorrectionSegment>{}, 10, 1000.0);

    const ContentKey key{DomainKind::StandaloneClip, 77, 1};
    auto commands = std::make_shared<RecordingCommands>();
    const auto patch = planSelectedNoteParameterEdit(
        *commands, key, snapshot, {0}, snapshot.notesRevision,
        AudioEditingScheme::ParameterId::RetuneSpeed, 0.8f, 0.15f, 0.0f, 7.5f);
    if (!patch || !patch->changed || !patch->affectedRanges.empty()
        || !patch->afterSegments.empty())
        return false;
    if (patch->noteRanges.size() != 1
        || patch->noteRanges[0].startSeconds != 0.201
        || patch->noteRanges[0].endSeconds != 0.205
        || patch->afterNotes.size() != 1
        || patch->afterNotes[0].retuneSpeed != 0.8f)
        return false;

    // 处理器对该 patch 的提交形状：W 来自 affectedRanges（空），N 非空 → 纯音符提交。
    std::vector<ContentEditRangeFrames> writes;
    for (const auto& range : patch->affectedRanges)
        writes.push_back({range.startFrame, range.endFrameExclusive});
    commands->commitNotesAndSegmentsUndoableInRanges(
        patch->contentKey, patch->afterNotes, patch->afterSegments, writes,
        patch->noteRanges, "Edit note", patch->joinAt);
    return commands->commits == 1 && commands->lastWrites.empty()
        && commands->lastNoteRanges.size() == 1
        && commands->lastNoteRanges[0].startSeconds == 0.201
        && commands->lastNoteRanges[0].endSeconds == 0.205
        && commands->lastNotes.size() == 1
        && commands->lastNotes[0].retuneSpeed == 0.8f;
}

} // namespace

int main()
{
    if (!checkPurePlanForParameter(AudioEditingScheme::ParameterId::RetuneSpeed,
                                   0.8f, 0.22f, 0.0f, 7.5f)
        || !checkPurePlanForParameter(AudioEditingScheme::ParameterId::VibratoDepth,
                                      35.0f, 0.15f, 0.0f, 7.5f)
        || !checkPurePlanForParameter(AudioEditingScheme::ParameterId::VibratoRate,
                                      9.0f, 0.15f, 0.0f, 7.5f)
        || !checkSharedNoteValuePlanner()
        || !checkStaleNotesRevisionRejected()
        || !testFrameEmptyShortNoteParameterEditCommits()
        || !checkEditActionUsesBoundContentKey()) {
        std::cerr << "Selected-note parameter edit regression failed\n";
        return 1;
    }
    return 0;
}

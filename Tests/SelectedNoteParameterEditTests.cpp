#include "ContentEditCommandsStub.h"
#include "Content/ContentPatchGeometry.h"
#include "Content/EditableContentSnapshot.h"
#include "Utils/PianoRollEditAction.h"
#include "Utils/SelectedNoteParameterEdit.h"
#include "NoteCompare.h"
#include "SelectedNoteValueEditOracle.h"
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

using OpenTune::TestSupport::sameNote;
using OpenTune::TestSupport::sameNotes;
using OpenTune::TestSupport::sameSegment;
using OpenTune::TestSupport::sameSegments;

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
    snapshot.noteIndex = std::make_shared<const NoteIndex>(NoteIndex::build(snapshot.notes));
    snapshot.pitchShiftSettings = PitchShiftSettings{2, 0};

    std::vector<float> originalF0(300, 220.0f);
    std::vector<float> originalEnergy(300, 1.0f);
    PitchCorrectionSegment crossing(0, 10,
                                    {220.0f, 221.0f, 222.0f, 223.0f, 224.0f,
                                     225.0f, 226.0f, 227.0f, 228.0f, 229.0f},
                                    PitchCorrectionSegment::Source::HandDraw);
    snapshot.pitchCurve = std::make_shared<const PitchCurveSnapshot>(
        std::move(originalF0), std::move(originalEnergy),
        std::vector<PitchCorrectionSegment>{std::move(crossing)}, 10, 1000.0);
    return snapshot;
}

bool checkPurePlanForParameter(AudioEditingScheme::ParameterId id, float value,
                               float retuneDefault)
{
    const auto snapshot = makeSnapshot();
    const ContentKey key{DomainKind::StandaloneClip, 77, 0};
    // 选中第 1、3 个音符：中间第 2 个音符不在任何选中范围内。
    const std::vector<int> selectedIndices{0, 2};
    const ContentEditCommandsStub commands;
    const auto patch = planSelectedNoteParameterEdit(
        commands, key, snapshot, selectedIndices,
        snapshot.notesRevision, id, value,
        retuneDefault);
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

    // 写区只覆盖被编辑音符的帧体，不扩到相交手工段，也不按上下文扩区。
    const auto curveSnapshot = snapshot.pitchCurve;
    const auto noteRanges = ContentEditCommands::noteFrameRanges(*curveSnapshot, expectedAfterNotes, {0, 2});
    if (noteRanges.size() != 2 || patch->affectedRanges.size() != 2)
        return false;
    if (noteRanges[0].startFrame != 20 || noteRanges[0].endFrameExclusive != 50
        || noteRanges[1].startFrame != 200 || noteRanges[1].endFrameExclusive != 230)
        return false;
    if (patch->affectedRanges[0].startFrame != noteRanges[0].startFrame
        || patch->affectedRanges[0].endFrameExclusive != noteRanges[0].endFrameExclusive
        || patch->affectedRanges[1].startFrame != noteRanges[1].startFrame
        || patch->affectedRanges[1].endFrameExclusive != noteRanges[1].endFrameExclusive)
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
        AudioEditingScheme::ParameterId::RetuneSpeed, 0.8f, 0.15f);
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

    // 小于 material 阈值的精确改动仍由下一次值编辑沿用，工作表不重建。
    auto notes = snapshot.notes;
    const auto* storage = notes.data();
    ContentNoteValueEdit tiny{ContentNoteValueEdit::Kind::Parameters, 0};
    tiny.vibratoDepth = 5.0e-7;
    auto tinyPlan = commands.planNoteValueEdit(std::move(notes), {{tiny}});
    if (!tinyPlan.changedPositions.empty() || !tinyPlan.notes[0].dirty
        || tinyPlan.notes.data() != storage || tinyPlan.notes[0].vibratoDepth != 5.0e-7f)
        return false;
    const auto shifted = commands.planNoteValueEdit(std::move(tinyPlan.notes), centsRequest);
    if (shifted.changedPositions != std::vector<std::size_t>{0} || shifted.notes.data() != storage
        || shifted.notes[0].vibratoDepth != 5.0e-7f || shifted.notes[0].pitchOffset != 0.25f)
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
    // 原地原语与规划返回值规则等价：同一请求下字段与变化索引逐项相等。
    const auto sameValueFields = [](const Note& a, const Note& b) {
        return a.pitch == b.pitch && a.pitchOffset == b.pitchOffset && a.dirty == b.dirty
            && a.retuneSpeed == b.retuneSpeed && a.vibratoDepth == b.vibratoDepth
            && a.vibratoRate == b.vibratoRate && a.pitchDriftScale == b.pitchDriftScale;
    };
    const auto equivalentToPlan = [&](const ContentNoteValueEditRequest& request) {
        auto inPlace = snapshot.notes;
        std::vector<std::size_t> changed;
        ContentEditCommands::applyNoteValueEditsInPlace(inPlace, request, changed);
        const auto plan = commands.planNoteValueEdit(snapshot.notes, request);
        return changed == plan.changedPositions
            && std::equal(inPlace.begin(), inPlace.end(), plan.notes.begin(), sameValueFields);
    };
    return parameterPlan.changedPositions == std::vector<std::size_t>{0}
        && parameterPlan.notes[0].retuneSpeed == 1.0f
        && parameterPlan.notes[0].vibratoDepth == 100.0f
        && parameterPlan.notes[0].vibratoRate == 3.0f
        && parameterPlan.notes[0].pitchDriftScale == 2.5f
        && equivalentToPlan(offsetRequest)
        && equivalentToPlan(parameterRequest);
}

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
        std::vector<F0FrameRange>{{12, 14}},
        std::vector<NoteRangeSeconds>{{0.2, 0.4}}, std::vector<NoteRangeSeconds>{{0.2, 0.4}});
    action.undo();
    if (commands->commits != 1 || commands->lastKey != key
        || !sameNotes(commands->lastNotes, {before})
        || !sameSegments(commands->lastSegments, {beforeSegment})
        || commands->noteCommits.size() != 1
        || commands->noteCommits.back().entry != RecordingCommands::NoteEntry::InRanges
        || commands->lastNoteRanges.size() != 1
        || commands->lastNoteRanges[0].startSeconds != 0.2
        || commands->lastNoteRanges[0].endSeconds != 0.4)
        return false;

    action.redo();
    return commands->commits == 2 && commands->lastKey == key
        && sameNotes(commands->lastNotes, {after})
        && sameSegments(commands->lastSegments, {afterSegment})
        && commands->noteCommits.size() == 2
        && commands->noteCommits.back().entry == RecordingCommands::NoteEntry::InRanges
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
        AudioEditingScheme::ParameterId::RetuneSpeed, 0.8f, 0.15f);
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
    commands->commitNotesAndSegmentsUndoableInRanges(
        patch->contentKey, patch->afterNotes, patch->afterSegments, patch->affectedRanges,
        patch->noteRanges, "Edit note");
    return commands->commits == 1 && commands->lastWrites.empty()
        && commands->lastNoteRanges.size() == 1
        && commands->lastNoteRanges[0].startSeconds == 0.201
        && commands->lastNoteRanges[0].endSeconds == 0.205
        && commands->lastNotes.size() == 1
        && commands->lastNotes[0].retuneSpeed == 0.8f;
}

// ── 同值重算不产生写区（结构收敛需求表第六节第 1 条）──────────────────────────
// 用规划结果构造「已提交」的稳态快照：曲线写回形状与 commitContentNotesAndSegmentsInternal
// 一致（写区内替换、写区外保留），音符取规划后的字段。
EditableContentSnapshot replayPatch(const EditableContentSnapshot& before,
                                    const SelectedNoteParameterPatch& patch)
{
    EditableContentSnapshot after = before;
    after.notes = patch.afterNotes;
    after.noteIndex = std::make_shared<const NoteIndex>(NoteIndex::build(after.notes));
    auto curve = PitchCurve::fromSnapshot(before.pitchCurve);
    curve->replaceCorrectionSegments(replaceSegmentsInFrameRanges(
        before.pitchCurve->getCorrectionSegments(), patch.afterSegments, patch.affectedRanges));
    after.pitchCurve = curve->getSnapshot();
    return after;
}

// 处理器 editSelectedNoteParameter 的提交门：!changed 时不落库。
int commitsThroughProcessorGate(RecordingCommands& commands,
                                const SelectedNoteParameterPatch& patch)
{
    if (patch.changed)
        commands.commitNotesAndSegmentsUndoableInRanges(
            patch.contentKey, patch.afterNotes, patch.afterSegments, patch.affectedRanges,
            patch.noteRanges, "Edit note");
    return commands.commits;
}

std::optional<SelectedNoteParameterPatch> planRetuneEdit(
    const EditableContentSnapshot& snapshot,
    const std::vector<int>& selected,
    float value,
    ContentKey key)
{
    const ContentEditCommandsStub commands;
    return planSelectedNoteParameterEdit(
        commands, key, snapshot, selected, snapshot.notesRevision,
        AudioEditingScheme::ParameterId::RetuneSpeed, value, 0.15f);
}

// ── AP-05 新旧逐值对拍：旧实现参考见 Tests/SelectedNoteValueEditOracle.h ──────────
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

bool sameValuePlans(const ContentNoteValueEditPlan& left, const ContentNoteValueEditPlan& right)
{
    return left.changedPositions == right.changedPositions
        && sameNotes(left.notes, right.notes);
}

bool samePatches(const SelectedNoteParameterPatch& left,
                 const SelectedNoteParameterPatch& right)
{
    return left.contentKey == right.contentKey
        && left.changed == right.changed
        && sameNotes(left.afterNotes, right.afterNotes)
        && sameNoteRanges(left.noteRanges, right.noteRanges)
        && sameSegments(left.afterSegments, right.afterSegments)
        && sameFrameRanges(left.affectedRanges, right.affectedRanges);
}

std::optional<SelectedNoteParameterPatch> oraclePlanRetuneEdit(
    const EditableContentSnapshot& snapshot,
    const std::vector<int>& selected,
    float value,
    ContentKey key)
{
    const ContentEditCommandsStub commands;
    return oraclePlanSelectedNoteParameterEdit(
        commands, key, snapshot, selected, snapshot.notesRevision,
        AudioEditingScheme::ParameterId::RetuneSpeed, value, 0.15f);
}

// 稳态快照：字段与曲线互相一致（当前 0.15 的曲线已经提交过）。
std::optional<EditableContentSnapshot> makeSteadySnapshot()
{
    const auto snapshot = makeSnapshot();
    const auto patch = planRetuneEdit(snapshot, {0, 2}, 0.15f,
                                      ContentKey{DomainKind::StandaloneClip, 77, 0});
    if (!patch)
        return std::nullopt;
    return replayPatch(snapshot, *patch);
}

// 稳态快照上同值重算：没有写区、没有段，处理器同款门一次也不提交。
bool testSameValueRecomputeDoesNotCommit()
{
    const auto steady = makeSteadySnapshot();
    if (!steady)
        return false;
    const auto patch = planRetuneEdit(*steady, {0, 2}, 0.15f,
                                      ContentKey{DomainKind::StandaloneClip, 77, 5});
    if (!patch || patch->changed || !patch->affectedRanges.empty()
        || !patch->afterSegments.empty() || !patch->noteRanges.empty())
        return false;

    RecordingCommands recorder;
    return commitsThroughProcessorGate(recorder, *patch) == 0;
}

// 字段真的变了：写区仍是两个被编辑音符各自的帧体，照常提交。
bool testChangedFieldStillCommits()
{
    const auto steady = makeSteadySnapshot();
    if (!steady)
        return false;
    const auto patch = planRetuneEdit(*steady, {0, 2}, 0.8f,
                                      ContentKey{DomainKind::StandaloneClip, 77, 6});
    if (!patch || !patch->changed || patch->affectedRanges.size() != 2
        || patch->afterSegments.empty())
        return false;
    if (patch->affectedRanges[0].startFrame != 20
        || patch->affectedRanges[0].endFrameExclusive != 50
        || patch->affectedRanges[1].startFrame != 200
        || patch->affectedRanges[1].endFrameExclusive != 230)
        return false;

    RecordingCommands recorder;
    if (commitsThroughProcessorGate(recorder, *patch) != 1)
        return false;
    return recorder.lastWrites.size() == 2
        && recorder.lastSegments.size() == patch->afterSegments.size()
        && recorder.lastNotes.size() == 3;
}

// 只有 parametersAuthored 不同（数值全同）也算变化：授权位是内容的一部分，必须落库。
bool testAuthorizedFlagOnlyDifferenceCommits()
{
    const auto steady = makeSteadySnapshot();
    if (!steady)
        return false;
    const ContentKey key{DomainKind::StandaloneClip, 77, 7};

    auto segments = steady->pitchCurve->getCorrectionSegments();
    bool anyNoteBased = false;
    for (auto& segment : segments) {
        if (segment.source != PitchCorrectionSegment::Source::NoteBased)
            continue;
        segment.parameterSnapshot.parametersAuthored = true;
        anyNoteBased = true;
    }
    if (!anyNoteBased)
        return false;
    EditableContentSnapshot authorized = *steady;
    authorized.pitchCurve = std::make_shared<const PitchCurveSnapshot>(
        steady->pitchCurve->getOriginalF0Ref(), steady->pitchCurve->getOriginalEnergyRef(),
        std::move(segments), steady->pitchCurve->getHopSize(), steady->pitchCurve->getSampleRate(),
        steady->pitchCurve->getRenderGeneration(), steady->pitchCurve->getErasedRanges(),
        steady->pitchCurve->getOriginSeconds());

    const auto patch = planRetuneEdit(authorized, {0, 2}, 0.15f, key);
    if (!patch || !patch->changed || patch->affectedRanges.size() != 2
        || patch->afterSegments.empty())
        return false;
    // 独立判据：写回段与写区前像除授权位外逐字段相同，且授权被撤销。
    const auto sameExceptAuthored = [](const PitchCorrectionSegment& left,
                                       const PitchCorrectionSegment& right) {
        return left.startFrame == right.startFrame && left.endFrame == right.endFrame
            && left.source == right.source
            && left.f0Data == right.f0Data && left.baseF0Data == right.baseF0Data
            && left.parameterSnapshot.retuneSpeed == right.parameterSnapshot.retuneSpeed
            && left.parameterSnapshot.vibratoDepth == right.parameterSnapshot.vibratoDepth
            && left.parameterSnapshot.vibratoRate == right.parameterSnapshot.vibratoRate
            && left.parameterSnapshot.pitchDriftScale == right.parameterSnapshot.pitchDriftScale;
    };
    std::size_t cursor = 0;
    for (const auto& write : patch->affectedRanges) {
        const auto beforePieces = clipSegmentsToFrameRange(
            authorized.pitchCurve->getCorrectionSegments(),
            write.startFrame, write.endFrameExclusive);
        if (cursor + beforePieces.size() > patch->afterSegments.size())
            return false;
        for (std::size_t i = 0; i < beforePieces.size(); ++i) {
            const auto& after = patch->afterSegments[cursor + i];
            if (!sameExceptAuthored(beforePieces[i], after)
                || after.parameterSnapshot.parametersAuthored)
                return false;
        }
        cursor += beforePieces.size();
    }
    if (cursor != patch->afterSegments.size())
        return false;

    // AP-05：授权位差异场景同样与旧实现逐值对拍（旧实现无逐写区差分，此处变化覆盖两个写区）。
    const auto oraclePatch = oraclePlanRetuneEdit(authorized, {0, 2}, 0.15f, key);
    if (!oraclePatch || !samePatches(*patch, *oraclePatch))
        return false;

    RecordingCommands recorder;
    return commitsThroughProcessorGate(recorder, *patch) == 1;
}

// 帧空短音同值重算：既没有字段变化也没有曲线写区，不提交。
bool testFrameEmptyShortNoteSameValueDoesNotCommit()
{
    EditableContentSnapshot snapshot;
    snapshot.notesRevision = 23;
    Note shortNote;
    shortNote.startTime = 0.201;
    shortNote.endTime = 0.205;
    shortNote.pitch = 330.0f;
    shortNote.originalPitch = 330.0f;
    shortNote.retuneSpeed = 0.15f;
    shortNote.vibratoDepth = 0.0f;
    shortNote.vibratoRate = 7.5f;
    snapshot.notes = {shortNote};
    snapshot.noteIndex = std::make_shared<const NoteIndex>(NoteIndex::build(snapshot.notes));
    snapshot.pitchCurve = std::make_shared<const PitchCurveSnapshot>(
        std::vector<float>(300, 330.0f), std::vector<float>(300, 1.0f),
        std::vector<PitchCorrectionSegment>{}, 10, 1000.0);

    const auto patch = planRetuneEdit(snapshot, {0}, 0.15f,
                                      ContentKey{DomainKind::StandaloneClip, 77, 8});
    if (!patch || patch->changed || !patch->affectedRanges.empty()
        || !patch->afterSegments.empty() || !patch->noteRanges.empty())
        return false;

    RecordingCommands recorder;
    return commitsThroughProcessorGate(recorder, *patch) == 0;
}

// 多音符只变部分：只有真正变化的音符的写区进入补丁，未变音符的写区被差分滤掉。
bool testOnlyChangedNoteRangeIsWritten()
{
    const auto snapshot = makeSnapshot();
    const ContentKey key{DomainKind::StandaloneClip, 77, 9};

    const auto seed = planRetuneEdit(snapshot, {0, 2}, 0.15f, key);
    if (!seed)
        return false;
    const auto steadyFifteen = replayPatch(snapshot, *seed);

    const auto bump = planRetuneEdit(steadyFifteen, {0, 2}, 0.8f, key);
    if (!bump || !bump->changed)
        return false;
    const auto steadyEighty = replayPatch(steadyFifteen, *bump);

    const auto revert = planRetuneEdit(steadyEighty, {2}, 0.15f, key);
    if (!revert || !revert->changed || revert->affectedRanges.size() != 1)
        return false;
    const auto steadyMixed = replayPatch(steadyEighty, *revert);

    const auto patch = planRetuneEdit(steadyMixed, {0, 2}, 0.8f, key);
    if (!patch || !patch->changed)
        return false;
    if (patch->affectedRanges.size() != 1
        || patch->affectedRanges[0].startFrame != 200
        || patch->affectedRanges[0].endFrameExclusive != 230)
        return false;
    if (patch->noteRanges.size() != 1
        || patch->noteRanges[0].startSeconds != 2.0
        || patch->noteRanges[0].endSeconds != 2.3)
        return false;
    for (const auto& segment : patch->afterSegments)
        if (segment.startFrame < 200 || segment.endFrame > 230)
            return false;

    RecordingCommands recorder;
    return commitsThroughProcessorGate(recorder, *patch) == 1
        && recorder.lastWrites.size() == 1
        && recorder.lastWrites[0].startFrame == 200;
}

// 跨手工段的手工曲线：音符帧体 [20,50) 与手绘段 [16,30) 相交，写区扩到整段 [16,50)。
// 非稳态（曲线还没有音符段）时同值也提交；回放成稳态后同值不再提交。
bool testManualSegmentCrossingSameValue()
{
    EditableContentSnapshot snapshot;
    Note note;
    note.startTime = 0.2;
    note.endTime = 0.5;
    note.pitch = 246.94f;
    note.originalPitch = 220.0f;
    note.retuneSpeed = 0.15f;
    note.vibratoDepth = 0.0f;
    note.vibratoRate = 7.5f;
    snapshot.notes = {note};
    snapshot.noteIndex = std::make_shared<const NoteIndex>(NoteIndex::build(snapshot.notes));

    // 音符帧体 [20,50) 从帧 20 开始；手绘段 [16,30) 跨过帧体左边界，写区扩到 [16,50)。
    PitchCorrectionSegment manual(16, 30, std::vector<float>(14, 250.0f),
                                  PitchCorrectionSegment::Source::HandDraw);
    manual.baseF0Data = manual.f0Data;
    snapshot.pitchCurve = std::make_shared<const PitchCurveSnapshot>(
        std::vector<float>(300, 220.0f), std::vector<float>(300, 1.0f),
        std::vector<PitchCorrectionSegment>{manual}, 10, 1000.0);

    const ContentKey key{DomainKind::StandaloneClip, 77, 10};
    const auto first = planRetuneEdit(snapshot, {0}, 0.15f, key);
    if (!first || !first->changed || first->affectedRanges.size() != 1)
        return false;
    // 写区覆盖整条手工段，不被音符帧体边界切分。
    if (first->affectedRanges[0].startFrame != 16
        || first->affectedRanges[0].endFrameExclusive != 50)
        return false;
    RecordingCommands firstRecorder;
    if (commitsThroughProcessorGate(firstRecorder, *first) != 1)
        return false;

    const auto steady = replayPatch(snapshot, *first);
    const auto again = planRetuneEdit(steady, {0}, 0.15f, key);
    if (!again || again->changed || !again->affectedRanges.empty()
        || !again->afterSegments.empty())
        return false;
    RecordingCommands steadyRecorder;
    return commitsThroughProcessorGate(steadyRecorder, *again) == 0;
}

// AP-05：值编辑原语与旧 planNoteValueEdit 逐字段逐值对拍。
// 场景：单参数（retuneSpeed / vibratoDepth / vibratoRate / pitchDriftScale）、
// 同值、多参数单音符（含钳位）、多参数多音符。
bool testValueEditPlannerOracleEquivalence()
{
    const ContentEditCommandsStub commands;
    const auto snapshot = makeSnapshot();
    const auto agrees = [&](const ContentNoteValueEditRequest& request) {
        return sameValuePlans(commands.planNoteValueEdit(snapshot.notes, request),
                              oraclePlanNoteValueEdit(snapshot.notes, request));
    };

    const auto singleParameter = [&](auto setField) {
        ContentNoteValueEdit edit{ContentNoteValueEdit::Kind::Parameters, 0};
        setField(edit);
        ContentNoteValueEditRequest request;
        request.edits.push_back(edit);
        return agrees(request);
    };
    if (!singleParameter([](ContentNoteValueEdit& edit) { edit.retuneSpeed = 0.8; })
        || !singleParameter([](ContentNoteValueEdit& edit) { edit.vibratoDepth = 35.0; })
        || !singleParameter([](ContentNoteValueEdit& edit) { edit.vibratoRate = 9.0; })
        || !singleParameter([](ContentNoteValueEdit& edit) { edit.pitchDriftScale = 2.5; }))
        return false;

    // 同值：新旧都不产生变化索引，字段保持原样且不置 dirty。
    ContentNoteValueEditRequest sameValueRequest;
    ContentNoteValueEdit sameValue{ContentNoteValueEdit::Kind::Parameters, 0};
    sameValue.retuneSpeed = 0.15;
    sameValue.vibratoDepth = 0.0;
    sameValue.vibratoRate = 7.5;
    sameValue.pitchDriftScale = 1.0;
    sameValueRequest.edits.push_back(sameValue);
    const auto sameCurrent = commands.planNoteValueEdit(snapshot.notes, sameValueRequest);
    const auto sameOracle = oraclePlanNoteValueEdit(snapshot.notes, sameValueRequest);
    if (!sameValuePlans(sameCurrent, sameOracle)
        || !sameCurrent.changedPositions.empty() || !sameOracle.changedPositions.empty()
        || !sameNotes(sameCurrent.notes, snapshot.notes))
        return false;

    // 多参数单音符（含钳位）。
    ContentNoteValueEditRequest multiSingleRequest;
    ContentNoteValueEdit multiSingle{ContentNoteValueEdit::Kind::Parameters, 0};
    multiSingle.retuneSpeed = 1.2;
    multiSingle.vibratoDepth = 120.0;
    multiSingle.vibratoRate = 2.0;
    multiSingle.pitchDriftScale = 2.5;
    multiSingleRequest.edits.push_back(multiSingle);
    if (!agrees(multiSingleRequest))
        return false;

    // 多参数多音符：两个目标各自不同参数组合。
    ContentNoteValueEditRequest multiNoteRequest;
    ContentNoteValueEdit first{ContentNoteValueEdit::Kind::Parameters, 0};
    first.retuneSpeed = 0.8;
    first.vibratoDepth = 35.0;
    ContentNoteValueEdit second{ContentNoteValueEdit::Kind::Parameters, 2};
    second.vibratoRate = 9.0;
    second.pitchDriftScale = 0.4;
    multiNoteRequest.edits = {first, second};
    const auto multiCurrent = commands.planNoteValueEdit(snapshot.notes, multiNoteRequest);
    const auto multiOracle = oraclePlanNoteValueEdit(snapshot.notes, multiNoteRequest);
    return sameValuePlans(multiCurrent, multiOracle)
        && multiCurrent.changedPositions == std::vector<std::size_t>{0, 2};
}

// AP-05：planSelectedNoteParameterEdit 与旧实现逐字段逐值对拍。
// 字段真变化时新旧整份 patch 必须完全一致（含 afterNotes/noteRanges/afterSegments/
// affectedRanges/changed/contentKey）；同值重算的新旧差异是 AP-05 批准的行为差异。
bool testSelectedParameterEditOracleEquivalence()
{
    const ContentEditCommandsStub commands;
    const ContentKey key{DomainKind::StandaloneClip, 77, 20};
    const auto steady = makeSteadySnapshot();
    if (!steady || !steady->noteIndex)
        return false;

    struct ChangedCase
    {
        AudioEditingScheme::ParameterId id;
        float value;
        std::vector<int> selected;
    };
    const ChangedCase changedCases[] = {
        { AudioEditingScheme::ParameterId::RetuneSpeed, 0.8f, {0} },
        { AudioEditingScheme::ParameterId::RetuneSpeed, 0.8f, {0, 2} },
        { AudioEditingScheme::ParameterId::VibratoDepth, 35.0f, {0} },
        { AudioEditingScheme::ParameterId::VibratoDepth, 35.0f, {0, 2} },
        { AudioEditingScheme::ParameterId::VibratoRate, 9.0f, {0} },
        { AudioEditingScheme::ParameterId::VibratoRate, 9.0f, {0, 2} },
    };
    for (const auto& testCase : changedCases) {
        const auto current = planSelectedNoteParameterEdit(
            commands, key, *steady, testCase.selected, steady->notesRevision,
            testCase.id, testCase.value, 0.15f);
        const auto oracle = oraclePlanSelectedNoteParameterEdit(
            commands, key, *steady, testCase.selected, steady->notesRevision,
            testCase.id, testCase.value, 0.15f);
        if (!current || !oracle || !current->changed || !oracle->changed)
            return false;
        if (!samePatches(*current, *oracle))
            return false;
        // 字段真变化：写区是每个被编辑音符的帧体，音符秒区 N 覆盖各自旧秒区。
        const auto bodies = ContentEditCommands::noteFrameRanges(
            *steady->pitchCurve, current->afterNotes,
            std::vector<std::size_t>(testCase.selected.begin(), testCase.selected.end()));
        if (!sameFrameRanges(current->affectedRanges, bodies)
            || current->noteRanges.size() != testCase.selected.size())
            return false;
    }

    // 同值重算（稳态）：新实现 changed=false + 空写区/空段/空 N；
    // 旧实现没有逐写区差分，changed=true 且带候选写区与段（AP-05 已批准差异）。
    const auto sameCurrent = planRetuneEdit(*steady, {0, 2}, 0.15f, key);
    const auto sameOracle = oraclePlanRetuneEdit(*steady, {0, 2}, 0.15f, key);
    if (!sameCurrent || !sameOracle)
        return false;
    if (sameCurrent->changed || !sameCurrent->affectedRanges.empty()
        || !sameCurrent->afterSegments.empty() || !sameCurrent->noteRanges.empty())
        return false;
    if (!sameOracle->changed || sameOracle->afterSegments.empty()
        || !sameOracle->noteRanges.empty()
        || !sameFrameRanges(sameOracle->affectedRanges, {{20, 50}, {200, 230}}))
        return false;
    // 新旧音符域一致（同值不改字段）。
    if (!sameNotes(sameCurrent->afterNotes, sameOracle->afterNotes))
        return false;
    // 差异集合：旧候选写区中全部写区都对应未变化音符；新实现收窄后为空。
    const auto unchangedBodies = ContentEditCommands::noteFrameRanges(
        *steady->pitchCurve, sameOracle->afterNotes, {0, 2});
    if (!sameFrameRanges(sameOracle->affectedRanges, unchangedBodies)
        || !sameFrameRanges(unchangedBodies, {{20, 50}, {200, 230}}))
        return false;

    // 多音符部分变化：音符 0 已是 0.8（未变化），音符 2 是 0.15（变化）。
    const auto base = makeSnapshot();
    const auto seed = planRetuneEdit(base, {0, 2}, 0.15f, key);
    if (!seed)
        return false;
    const auto steadyFifteen = replayPatch(base, *seed);
    const auto bump = planRetuneEdit(steadyFifteen, {0, 2}, 0.8f, key);
    if (!bump || !bump->changed)
        return false;
    const auto steadyEighty = replayPatch(steadyFifteen, *bump);
    const auto revert = planRetuneEdit(steadyEighty, {2}, 0.15f, key);
    if (!revert || !revert->changed)
        return false;
    const auto steadyMixed = replayPatch(steadyEighty, *revert);

    const auto partialCurrent = planRetuneEdit(steadyMixed, {0, 2}, 0.8f, key);
    const auto partialOracle = oraclePlanRetuneEdit(steadyMixed, {0, 2}, 0.8f, key);
    if (!partialCurrent || !partialOracle
        || !partialCurrent->changed || !partialOracle->changed)
        return false;
    if (!sameNotes(partialCurrent->afterNotes, partialOracle->afterNotes)
        || !sameNoteRanges(partialCurrent->noteRanges, partialOracle->noteRanges))
        return false;
    if (partialCurrent->noteRanges.size() != 1
        || partialCurrent->noteRanges[0].startSeconds != 2.0
        || partialCurrent->noteRanges[0].endSeconds != 2.3)
        return false;
    // 旧实现：affectedRanges 是候选写区（两个音符帧体）；新实现收窄为音符 2 的写区。
    if (!sameFrameRanges(partialOracle->affectedRanges, {{20, 50}, {200, 230}})
        || !sameFrameRanges(partialCurrent->affectedRanges, {{200, 230}}))
        return false;
    // 差异集合 = 未变化音符 0 对应的写区，逐值等于音符 0 的帧体。
    const auto untouchedBodies = ContentEditCommands::noteFrameRanges(
        *steadyMixed.pitchCurve, partialCurrent->afterNotes, {0});
    if (!sameFrameRanges(untouchedBodies, {{20, 50}})
        || partialOracle->affectedRanges.size() != 2
        || partialCurrent->affectedRanges.size() != 1
        || !sameFrameRanges({partialOracle->affectedRanges[0]}, untouchedBodies)
        || !sameFrameRanges({partialOracle->affectedRanges[1]},
                            partialCurrent->affectedRanges))
        return false;
    // 新 afterSegments 是旧 afterSegments 中收窄后写区内的切片；被丢弃写区里的旧段
    // 与写区前像逐字段相同（正是旧实现多写的原因）。
    std::vector<PitchCorrectionSegment> oracleKept;
    std::vector<PitchCorrectionSegment> oracleDropped;
    for (const auto& segment : partialOracle->afterSegments) {
        if (segment.startFrame >= 200 && segment.endFrame <= 230)
            oracleKept.push_back(segment);
        else
            oracleDropped.push_back(segment);
    }
    if (!sameSegments(partialCurrent->afterSegments, oracleKept))
        return false;
    return sameSegments(oracleDropped,
                        clipSegmentsToFrameRange(steadyMixed.pitchCurve->getCorrectionSegments(),
                                                 20, 50));
}

// AP-05：帧空短音新旧一致（字段变化走 N 纯音符；同值新旧都不提交）。
bool testFrameEmptyShortNoteOracleEquivalence()
{
    EditableContentSnapshot snapshot;
    snapshot.notesRevision = 24;
    Note shortNote;
    shortNote.startTime = 0.201;
    shortNote.endTime = 0.205;
    shortNote.pitch = 330.0f;
    shortNote.originalPitch = 330.0f;
    shortNote.retuneSpeed = 0.15f;
    shortNote.vibratoDepth = 0.0f;
    shortNote.vibratoRate = 7.5f;
    snapshot.notes = {shortNote};
    snapshot.noteIndex = std::make_shared<const NoteIndex>(NoteIndex::build(snapshot.notes));
    snapshot.pitchCurve = std::make_shared<const PitchCurveSnapshot>(
        std::vector<float>(300, 330.0f), std::vector<float>(300, 1.0f),
        std::vector<PitchCorrectionSegment>{}, 10, 1000.0);
    const ContentKey key{DomainKind::StandaloneClip, 77, 21};

    const auto changedCurrent = planRetuneEdit(snapshot, {0}, 0.8f, key);
    const auto changedOracle = oraclePlanRetuneEdit(snapshot, {0}, 0.8f, key);
    if (!changedCurrent || !changedOracle
        || !samePatches(*changedCurrent, *changedOracle))
        return false;
    if (!changedCurrent->changed || !changedCurrent->affectedRanges.empty()
        || !changedCurrent->afterSegments.empty()
        || changedCurrent->noteRanges.size() != 1)
        return false;

    const auto sameCurrent = planRetuneEdit(snapshot, {0}, 0.15f, key);
    const auto sameOracle = oraclePlanRetuneEdit(snapshot, {0}, 0.15f, key);
    if (!sameCurrent || !sameOracle || !samePatches(*sameCurrent, *sameOracle))
        return false;
    return !sameCurrent->changed && !sameOracle->changed
        && sameCurrent->affectedRanges.empty() && sameOracle->affectedRanges.empty()
        && sameCurrent->afterSegments.empty() && sameOracle->afterSegments.empty()
        && sameCurrent->noteRanges.empty() && sameOracle->noteRanges.empty();
}

// AP-05：跨手工段新旧一致（真变化写区扩到整条手工段）；回放稳态后同值的差异
// 正是未变化音符的候选写区 [16,50)（旧实现多写、新实现收窄为空）。
bool testManualSegmentCrossingOracleEquivalence()
{
    EditableContentSnapshot snapshot;
    Note note;
    note.startTime = 0.2;
    note.endTime = 0.5;
    note.pitch = 246.94f;
    note.originalPitch = 220.0f;
    note.retuneSpeed = 0.15f;
    note.vibratoDepth = 0.0f;
    note.vibratoRate = 7.5f;
    snapshot.notes = {note};
    snapshot.noteIndex = std::make_shared<const NoteIndex>(NoteIndex::build(snapshot.notes));
    PitchCorrectionSegment manual(16, 30, std::vector<float>(14, 250.0f),
                                  PitchCorrectionSegment::Source::HandDraw);
    manual.baseF0Data = manual.f0Data;
    snapshot.pitchCurve = std::make_shared<const PitchCurveSnapshot>(
        std::vector<float>(300, 220.0f), std::vector<float>(300, 1.0f),
        std::vector<PitchCorrectionSegment>{manual}, 10, 1000.0);
    const ContentKey key{DomainKind::StandaloneClip, 77, 22};

    const auto changedCurrent = planRetuneEdit(snapshot, {0}, 0.8f, key);
    const auto changedOracle = oraclePlanRetuneEdit(snapshot, {0}, 0.8f, key);
    if (!changedCurrent || !changedOracle
        || !samePatches(*changedCurrent, *changedOracle))
        return false;
    if (!changedCurrent->changed
        || !sameFrameRanges(changedCurrent->affectedRanges, {{16, 50}}))
        return false;

    const auto steady = replayPatch(snapshot, *changedCurrent);
    const auto sameCurrent = planRetuneEdit(steady, {0}, 0.8f, key);
    const auto sameOracle = oraclePlanRetuneEdit(steady, {0}, 0.8f, key);
    if (!sameCurrent || !sameOracle
        || !sameNotes(sameCurrent->afterNotes, sameOracle->afterNotes))
        return false;
    if (sameCurrent->changed || !sameCurrent->affectedRanges.empty()
        || !sameCurrent->afterSegments.empty() || !sameCurrent->noteRanges.empty())
        return false;
    return sameOracle->changed && !sameOracle->afterSegments.empty()
        && sameOracle->noteRanges.empty()
        && sameFrameRanges(sameOracle->affectedRanges, {{16, 50}});
}

} // namespace

int main()
{
    if (!checkPurePlanForParameter(AudioEditingScheme::ParameterId::RetuneSpeed,
                                   0.8f, 0.22f)
        || !checkPurePlanForParameter(AudioEditingScheme::ParameterId::VibratoDepth,
                                      35.0f, 0.15f)
        || !checkPurePlanForParameter(AudioEditingScheme::ParameterId::VibratoRate,
                                      9.0f, 0.15f)
        || !checkSharedNoteValuePlanner()
        || !checkStaleNotesRevisionRejected()
        || !testFrameEmptyShortNoteParameterEditCommits()
        || !testSameValueRecomputeDoesNotCommit()
        || !testChangedFieldStillCommits()
        || !testAuthorizedFlagOnlyDifferenceCommits()
        || !testFrameEmptyShortNoteSameValueDoesNotCommit()
        || !testOnlyChangedNoteRangeIsWritten()
        || !testManualSegmentCrossingSameValue()
        || !testValueEditPlannerOracleEquivalence()
        || !testSelectedParameterEditOracleEquivalence()
        || !testFrameEmptyShortNoteOracleEquivalence()
        || !testManualSegmentCrossingOracleEquivalence()
        || !checkEditActionUsesBoundContentKey()) {
        std::cerr << "Selected-note parameter edit regression failed\n";
        return 1;
    }
    return 0;
}

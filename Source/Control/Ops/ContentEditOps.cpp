// SPDX-License-Identifier: AGPL-3.0-or-later
#include "ContentEditOps.h"

#include "EditSupport.h"
#include "OpsSupport.h"
#include "WriteEnvelope.h"

#include "Content/ContentEditCommands.h"
#include "Content/EditableContentSnapshot.h"
#include "Control/Edit/ControlUndoId.h"
#include "PluginProcessor.h"
#include "Utils/LocalizationManager.h"
#include "Utils/PianoRollEditAction.h"
#include "Utils/PitchShiftEditAction.h"
#include "Utils/PitchUtils.h"
#include "Utils/ScaleUiMapping.h"
#include "Utils/UndoActionNames.h"

#include <algorithm>
#include <cmath>
#include <unordered_map>

namespace OpenTune {

namespace {

/** Changes lists at most this many notes. */
constexpr std::size_t kMaxListedNotes = 200;

JsonValue contentRef(const std::string& contentId)
{
    auto ref = JsonValue::object();
    ref.appendMember("contentId", JsonValue::string(contentId));
    return ref;
}

bool failWith(ControlParamReader& reader, std::string& why)
{
    why = reader.why();
    return false;
}

bool reject(ControlParamReader& reader, std::string& why, std::string message)
{
    reader.fail(std::move(message));
    return failWith(reader, why);
}

// ---- content.editNotes: params ---------------------------------------------------------------------

struct NoteSelection
{
    enum class Kind {
        Indices,
        Range,
        All
    };
    Kind kind = Kind::All;
    std::vector<std::size_t> indices;
    double startSec = 0.0;
    double endSec = 0.0;
};

enum class NoteOpKind {
    SetTargetPitch,
    ShiftCents,
    SnapToScale,
    SetParams
};

struct NoteOp
{
    NoteOpKind kind = NoteOpKind::SetTargetPitch;
    NoteSelection select;
    double targetMidi = 0.0;
    double deltaCents = 0.0;
    /** snapToScale: the explicit key, or none with clipKey. */
    std::optional<DetectedKey> key;
    bool clipKey = false;
    std::optional<double> retuneSpeed;
    std::optional<double> vibratoDepth;
    std::optional<double> vibratoRateHz;
    std::optional<double> pitchDriftScale;
};

struct EditNotesParams
{
    ControlHandle contentId;
    std::string expectedRevision;
    std::optional<std::string> expectedKeyRevision;
    std::vector<NoteOp> ops;
    bool dryRun = false;
};

/** $defs.select: exactly one of indices (1 to 1000 unique non-negative integers), range (a content range) and
    all (true). */
bool parseSelect(const JsonValue* value, NoteSelection& out, ControlParamReader& outer)
{
    if (value == nullptr || !value->isObject() || value->size() != 1)
        return outer.fail("select must be an object with exactly one of indices, range and all");
    if (const JsonValue* indices = value->find("indices")) {
        if (!indices->isArray() || indices->size() < 1 || indices->size() > 1000)
            return outer.fail("select.indices must be an array of 1 to 1000 note indexes");
        out.kind = NoteSelection::Kind::Indices;
        for (std::size_t i = 0; i < indices->size(); ++i) {
            const auto& item = indices->at(i);
            const double number = item.isNumber() ? item.asDouble() : -1.0;
            if (!item.isNumber() || !std::isfinite(number) || std::floor(number) != number || number < 0.0
                || number > 9.0e15)
                return outer.fail("select.indices must hold non-negative integers");
            const auto index = static_cast<std::size_t>(number);
            if (std::find(out.indices.begin(), out.indices.end(), index) != out.indices.end())
                return outer.fail("select.indices must not repeat an index");
            out.indices.push_back(index);
        }
        return true;
    }
    if (value->find("range") != nullptr) {
        ControlParamReader reader(*value);
        std::optional<ControlTimeRange> range;
        if (!controlParseRange(reader, "range", false, range) || !range)
            return outer.fail("select." + reader.why());
        // 空区间与反向区间不是合法选择，与 autoTune.ranges 同一校验。
        if (range->end <= range->start)
            return outer.fail("select.range needs end greater than start");
        out.kind = NoteSelection::Kind::Range;
        out.startSec = range->start;
        out.endSec = range->end;
        return true;
    }
    const JsonValue* all = value->find("all");
    if (all == nullptr || !all->isBoolean() || !all->asBoolean())
        return outer.fail("select must be an object with exactly one of indices, range and all (all: true)");
    out.kind = NoteSelection::Kind::All;
    return true;
}

/** One item of ops ($defs.op): the op's closed form. */
bool parseOp(const JsonValue& value, NoteOp& out, std::string& why)
{
    if (!value.isObject()) {
        why = "every op must be an object";
        return false;
    }
    ControlParamReader reader(value);
    const JsonValue* op = reader.member("op");
    const std::string name = op != nullptr && op->isString() ? op->text() : std::string();
    if (name == "setTargetPitch") {
        out.kind = NoteOpKind::SetTargetPitch;
        std::optional<double> targetMidi;
        if (!reader.onlyMembers({"op", "select", "targetMidi"})
            || !reader.optionalNumber("targetMidi", 0.0, 127.0, targetMidi))
            return failWith(reader, why);
        if (!targetMidi)
            return reject(reader, why, "op setTargetPitch needs targetMidi");
        out.targetMidi = *targetMidi;
    } else if (name == "shiftCents") {
        out.kind = NoteOpKind::ShiftCents;
        std::optional<double> deltaCents;
        if (!reader.onlyMembers({"op", "select", "deltaCents"})
            || !reader.optionalNumber("deltaCents", -1200.0, 1200.0, deltaCents))
            return failWith(reader, why);
        if (!deltaCents)
            return reject(reader, why, "op shiftCents needs deltaCents");
        out.deltaCents = *deltaCents;
    } else if (name == "snapToScale") {
        out.kind = NoteOpKind::SnapToScale;
        if (!reader.onlyMembers({"op", "select", "key"}))
            return failWith(reader, why);
        const JsonValue* key = reader.member("key");
        DetectedKey parsed;
        if (key != nullptr && key->isString() && key->text() == "clipKey")
            out.clipKey = true;
        else if (key != nullptr && controlParseKeyInput(*key, parsed))
            out.key = parsed;
        else
            return reject(reader, why, "op snapToScale needs key {root: 0..11, scale} or \"clipKey\"");
    } else if (name == "setParams") {
        out.kind = NoteOpKind::SetParams;
        if (!reader.onlyMembers({"op", "select", "retuneSpeed", "vibratoDepth", "vibratoRateHz", "pitchDriftScale"})
            || !reader.optionalNumber("retuneSpeed", 0.0, 1.0, out.retuneSpeed)
            || !reader.optionalNumber("vibratoDepth", 0.0, 100.0, out.vibratoDepth)
            || !reader.optionalNumber("vibratoRateHz", 3.0, 12.0, out.vibratoRateHz)
            || !reader.optionalNumber("pitchDriftScale", -2.0, 3.0, out.pitchDriftScale))
            return failWith(reader, why);
        if (!out.retuneSpeed && !out.vibratoDepth && !out.vibratoRateHz && !out.pitchDriftScale)
            return reject(reader, why, "op setParams needs at least one parameter");
    } else {
        return reject(reader, why, "op must be setTargetPitch, shiftCents, snapToScale or setParams");
    }
    if (!parseSelect(reader.member("select"), out.select, reader))
        return failWith(reader, why);
    return true;
}

/** Parses content.editNotes params. */
bool parseEditNotes(const JsonValue& params, EditNotesParams& out, std::string& why)
{
    ControlParamReader reader(params);
    std::optional<ControlHandle> contentId;
    std::optional<std::string> expectedRevision;
    if (!reader.onlyMembers({"contentId", "expectedRevision", "expectedKeyRevision", "ops", "dryRun"})
        || !reader.optionalHandle("contentId", ControlHandleKind::Content, contentId)
        || !controlReadRevisionToken(reader, "expectedRevision", expectedRevision)
        || !controlReadRevisionToken(reader, "expectedKeyRevision", out.expectedKeyRevision))
        return failWith(reader, why);
    if (!contentId || !expectedRevision)
        return reject(reader, why, "contentId, expectedRevision and ops are required");
    const JsonValue* ops = reader.member("ops");
    if (ops == nullptr || !ops->isArray() || ops->size() < 1 || ops->size() > 32)
        return reject(reader, why, "ops must be an array of 1 to 32 ops");
    bool clipKey = false;
    for (std::size_t i = 0; i < ops->size(); ++i) {
        NoteOp op;
        if (!parseOp(ops->at(i), op, why)) {
            why = "ops[" + std::to_string(i) + "]: " + why;
            return false;
        }
        clipKey = clipKey || op.clipKey;
        out.ops.push_back(std::move(op));
    }
    if (const JsonValue* dryRun = reader.member("dryRun")) {
        if (!dryRun->isBoolean())
            return reject(reader, why, "dryRun must be a boolean");
        out.dryRun = dryRun->asBoolean();
    }
    if (clipKey && !out.expectedKeyRevision)
        return reject(reader, why, "key clipKey needs expectedKeyRevision");
    out.contentId = *contentId;
    out.expectedRevision = *expectedRevision;
    return true;
}

// ---- content.editNotes: the ops --------------------------------------------------------------------------

/** The undo description the UI gives the same edit: the pitch move and the snap of the pitch tool
    (PianoRollToolHandler), the parameter knobs (PianoRollComponent::editParameter()) and the drift tool. The UI
    takes the text with LOC_RAW (the language of the window it belongs to) at the time of the edit; so does this,
    on the message thread, with the same keys. */
juce::String descriptionOf(const NoteOp& op)
{
    switch (op.kind) {
        case NoteOpKind::SetTargetPitch:
        case NoteOpKind::ShiftCents:
            return LOC_RAW("Move note");
        case NoteOpKind::SnapToScale:
            return LOC_RAW("Pitch snap");
        case NoteOpKind::SetParams:
            if (op.pitchDriftScale && !op.retuneSpeed && !op.vibratoDepth && !op.vibratoRateHz)
                return LOC_RAW("Drift correction");
            return LOC_RAW("Edit note");
    }
    return LOC_RAW("Edit note");
}

/** The positions of the selected notes in storage. index maps the protocol note index (content.getNotes order)
    to storage. An index beyond the notes gives NOT_FOUND(unknown_handle). */
Result<std::vector<std::size_t>> resolveSelection(const NoteSelection& select, const NoteIndex& index)
{
    std::vector<std::size_t> positions;
    switch (select.kind) {
        case NoteSelection::Kind::Indices:
            for (const auto noteIndex : select.indices) {
                if (noteIndex >= index.size())
                    return controlOpError("NOT_FOUND", "unknown_handle",
                                          "a note index is outside the notes at expectedRevision");
                positions.push_back(index.storageAt(noteIndex));
            }
            break;
        case NoteSelection::Kind::Range: {
            // The notes that overlap the range, as content.getNotes selects them; the protocol
            // positions queryRange returns become storage indexes for planning.notes.
            std::vector<std::size_t> hits;
            index.queryRange(select.startSec, select.endSec, hits);
            positions.reserve(hits.size());
            for (const auto hit : hits)
                positions.push_back(index.storageAt(hit));
            break;
        }
        case NoteSelection::Kind::All:
            positions.reserve(index.size());
            for (std::size_t position = 0; position < index.size(); ++position)
                positions.push_back(index.storageAt(position));
            break;
    }
    return positions;
}

Result<JsonValue> runEditNotes(ControlOpContext& context, const EditNotesParams& params)
{
    auto content = controlResolveContent(context, params.contentId);
    if (!content.ok())
        return content.error();
    const auto& ref = content.value();
    if (auto busy = controlCheckBusy(context))
        return *busy;
    if (auto notReady = controlCheckContentReady(context, ref))
        return *notReady;
    const auto versions = controlContentVersions(ref.contentId, *ref.snapshot);
    if (auto conflict = controlCheckExpectedTokens(versions, params.expectedRevision, params.expectedKeyRevision))
        return *conflict;
    const auto& snapshot = *ref.snapshot;
    // clipKey on a content without a key: there is no key to snap to (as content.autoTune refuses it).
    const bool usesClipKey =
        std::any_of(params.ops.begin(), params.ops.end(), [](const NoteOp& op) { return op.clipKey; });
    if (usesClipKey && snapshot.detectedKey.origin == Origin::Unset)
        return controlOpError("INVALID_ARGUMENT", "content_key_unset",
                              "key clipKey names the content's own key, but the content has no key; give the key "
                              "explicitly");
    // Note indexes count in start-time order, as content.getNotes counts them (NoteIndex).
    const auto& before = snapshot.notes;
    const auto& beforeIndex = *snapshot.noteIndex;
    EditableContentSnapshot planning = snapshot;
    planning.noteIndex.reset(); // planning 会改写 notes，不携带旧索引
    std::vector<std::vector<std::size_t>> selections;
    for (const auto& op : params.ops) {
        auto positions = resolveSelection(op.select, beforeIndex);
        if (!positions.ok())
            return positions.error();
        selections.push_back(std::move(positions).value());
    }

    auto& processor = context.processor();
    auto commands = processor.getContentCommands();
    ControlWriteEnvelope envelope(context);
    std::unordered_map<std::size_t, Note> pending;
    juce::String description;
    std::size_t plannedOps = 0;
    std::vector<F0FrameRange> correctionRanges;
    std::vector<NoteRangeSeconds> noteRanges;
    for (std::size_t i = 0; i < params.ops.size(); ++i) {
        const auto& op = params.ops[i];
        std::unordered_map<std::size_t, Note> previous;
        previous.reserve(selections[i].size());
        ContentNoteValueEditRequest request;
        for (const auto position : selections[i]) {
            previous.try_emplace(position, planning.notes[position]);
            ContentNoteValueEdit edit;
            edit.position = position;
            switch (op.kind) {
                case NoteOpKind::SetTargetPitch:
                    edit.kind = ContentNoteValueEdit::Kind::TargetPitch;
                    edit.targetMidi = op.targetMidi;
                    break;
                case NoteOpKind::ShiftCents:
                    edit.kind = ContentNoteValueEdit::Kind::ShiftCents;
                    edit.deltaCents = op.deltaCents;
                    break;
                case NoteOpKind::SnapToScale: {
                    // 吸附只改 pitchOffset（值编辑路径）：产品默认值只作为哨兵音符的
                    // 计算回退，不写进任何音符的存储参数。
                    const auto scaleSnap = makeScaleSnapConfig(
                                               op.clipKey ? snapshot.detectedKey : *op.key)
                                               .value_or(ScaleSnapConfig{});
                    const float midi = PitchUtils::freqToMidi(planning.notes[position].pitch);
                    edit.kind = ContentNoteValueEdit::Kind::SetPitchOffset;
                    edit.pitchOffset = scaleSnap.quantizeMidiToActiveScale(midi) - midi;
                    break;
                }
                case NoteOpKind::SetParams:
                    edit.kind = ContentNoteValueEdit::Kind::Parameters;
                    edit.retuneSpeed = op.retuneSpeed;
                    edit.vibratoDepth = op.vibratoDepth;
                    edit.vibratoRate = op.vibratoRateHz;
                    edit.pitchDriftScale = op.pitchDriftScale;
                    break;
            }
            request.edits.push_back(std::move(edit));
        }
        auto valuePlan = commands->planNoteValueEdit(std::move(planning.notes), request);
        planning.notes = std::move(valuePlan.notes);
        const auto& changed = valuePlan.changedPositions;
        if (changed.empty()) {
            // 精确存储值仍供后续 op 使用；同一位置只保留上次成功规划后的最早旧值。
            pending.merge(previous);
            continue;
        }

        // N = 本 op 实际变动音符旧秒区 ∪ 新秒区。
        std::vector<NoteRangeSeconds> opNoteRanges;
        opNoteRanges.reserve(changed.size());
        for (const auto position : changed) {
            const auto& beforeNote = previous.at(position);
            const auto& afterNote = planning.notes[position];
            opNoteRanges.push_back({std::min(beforeNote.startTime, afterNote.startTime),
                                    std::max(beforeNote.endTime, afterNote.endTime)});
        }

        // 每个改动音符各自的精确帧界：逐段重算曲线，不做首尾包络。
        const auto ranges = ContentEditCommands::noteFrameRanges(*planning.pitchCurve, planning.notes, changed);
        if (ranges.empty()) {
            // 帧空短音没有曲线写区：按 N 纯音符提交，不丢弃该次字段改动。
            noteRanges.insert(noteRanges.end(), opNoteRanges.begin(), opNoteRanges.end());
        } else {
            const auto correction = ContentEditCommands::planNoteCorrectionInRanges(
                planning, planning.notes, beforeIndex, ranges, std::move(opNoteRanges),
                productNoteGenerationDefaults(context).retuneSpeed);
            if (!correction) {
                for (auto& [position, note] : previous)
                    planning.notes[position] = std::move(note);
                continue;
            }
            planning.pitchCurve = correction->curve;
            correctionRanges.insert(correctionRanges.end(), correction->writes.begin(), correction->writes.end());
            noteRanges.insert(noteRanges.end(),
                              correction->noteRanges.begin(), correction->noteRanges.end());
        }
        pending.clear();
        if (plannedOps == 0)
            description = descriptionOf(op);
        ++plannedOps;
    }

    // 末尾尚未随成功规划生效的存储变化不进入预测和提交。
    for (auto& [position, note] : pending)
        planning.notes[position] = std::move(note);
    auto after = std::move(planning.notes);
    auto affectedRanges = mergeFrameRanges(std::move(correctionRanges));

    std::vector<PitchCorrectionSegment> segments;
    if (plannedOps != 0 && planning.pitchCurve != nullptr) {
        for (const auto& segment : planning.pitchCurve->getCorrectionSegments())
            if (std::any_of(affectedRanges.begin(), affectedRanges.end(), [&segment](const auto& range) {
                    return segment.startFrame < range.endFrameExclusive && segment.endFrame > range.startFrame;
                }))
                segments.push_back(segment);
    }
    std::string revisionAfter = versions.revision();
    std::optional<ControlContentVersions> committedVersions;
    std::shared_ptr<const EditableContentSnapshot> afterSnapshot;
    std::vector<ContentNoteChange> noteChanges;
    NoteIndex dryRunAfterIndex;
    const NoteIndex* afterIndex = nullptr;
    if (plannedOps == 0) {
        // No planned op: notes are unchanged; reuse the before index.
        afterIndex = &beforeIndex;
    } else if (!params.dryRun) {
        // The commit's entries are the API's, not the user's.
        UndoOriginScope originScope(processor.getUndoManager(), UndoOrigin::Control);
        auto edit = commands->commitNotesAndSegmentsUndoableInRanges(
            ref.key, after, segments, affectedRanges, noteRanges, description);
        if (edit.snapshot == nullptr || edit.undoAction == nullptr)
            return controlOpError("INTERNAL", "", "OpenTune did not commit the note edit");

        afterSnapshot = edit.snapshot;
        after = afterSnapshot->notes;
        committedVersions = controlContentVersions(ref.contentId, *afterSnapshot);
        revisionAfter = committedVersions->revision();
        noteChanges = edit.noteChanges;
        afterIndex = afterSnapshot->noteIndex.get();
        const auto undoId = controlUndoId(
            context.instanceShort(), processor.getUndoManager().entryIdOf(edit.undoAction));
        const std::vector<std::string> names{undoActionName(*edit.undoAction)};
        envelope.setUndoable(undoId, description.toStdString(), names);
    } else {
        noteChanges = ContentEditCommands::contentNoteChanges(before, after, noteRanges);
        dryRunAfterIndex = NoteIndex::build(after);
        afterIndex = &dryRunAfterIndex;
    }
    const auto omitted = controlListNoteChanges(envelope, ref.contentId, before, beforeIndex, after, *afterIndex,
                                                noteChanges, versions.revision(), revisionAfter, kMaxListedNotes);
    JsonValue result;
    if (params.dryRun) {
        envelope.contentChanged(versions, versions, true);
        // A commit of the predicted changes advances the notes revision, so it would report the content in
        // reRenderQueued: the prediction lists the commit's side effects.
        if (plannedOps != 0)
            controlAddReRenderQueued(envelope, {ref.contentId});
        result = envelope.predicted(context);
    } else {
        if (committedVersions) {
            envelope.contentChanged(versions, *committedVersions, true);
            if (controlRenderInputChanged(versions, *committedVersions))
                controlAddReRenderQueued(envelope, {ref.contentId});
        } else {
            envelope.contentChanged(versions, versions, true);
        }
        result = envelope.committed(context);
    }
    result.appendMember("omittedChangeCount", JsonValue::integer(static_cast<std::int64_t>(omitted)));
    return result;
}

// ---- content.setPitchShift ------------------------------------------------------------------------

struct SetPitchShiftParams
{
    ControlHandle contentId;
    PitchShiftSettings shift;
};

/** Parses content.setPitchShift params, including pitchShift. */
bool parseSetPitchShift(const JsonValue& params, SetPitchShiftParams& out, std::string& why)
{
    ControlParamReader reader(params);
    std::optional<ControlHandle> contentId;
    if (!reader.onlyMembers({"contentId", "pitchShift"})
        || !reader.optionalHandle("contentId", ControlHandleKind::Content, contentId))
        return failWith(reader, why);
    const JsonValue* shift = reader.member("pitchShift");
    if (!contentId || shift == nullptr)
        return reject(reader, why, "contentId and pitchShift are required");
    if (!shift->isObject())
        return reject(reader, why, "pitchShift must be {semitones, cents}");
    ControlParamReader inner(*shift);
    std::optional<std::int64_t> semitones;
    std::optional<std::int64_t> cents;
    if (!inner.onlyMembers({"semitones", "cents"}) || !inner.optionalInteger("semitones", -24, 24, semitones)
        || !inner.optionalInteger("cents", -99, 99, cents))
        return reject(reader, why, "pitchShift." + inner.why());
    if (!semitones || !cents)
        return reject(reader, why, "pitchShift must be {semitones, cents}");
    out.contentId = *contentId;
    out.shift.semitone = static_cast<int>(*semitones);
    out.shift.cents = static_cast<int>(*cents);
    return true;
}

Result<JsonValue> runSetPitchShift(ControlOpContext& context, const SetPitchShiftParams& params)
{
    auto content = controlResolveContent(context, params.contentId);
    if (!content.ok())
        return content.error();
    const auto& ref = content.value();
    if (auto busy = controlCheckBusy(context))
        return *busy;
    if (auto notReady = controlCheckContentReady(context, ref))
        return *notReady;

    auto& processor = context.processor();
    ControlWriteEnvelope envelope(context);
    const auto versions = controlContentVersions(ref.contentId, *ref.snapshot);
    // The shared command applies the shift and pushes its action; its non-owning result identifies that history entry.
    auto commands = processor.getContentCommands();
    UndoOriginScope originScope(processor.getUndoManager(), UndoOrigin::Control);
    auto* shift = commands->commitPitchShiftEdit(ref.key, params.shift);
    if (shift == nullptr) {
        envelope.contentChanged(versions, versions, true);
        return envelope.committed(context);
    }
    const auto after = controlLiveSnapshot(context, ref.key);
    if (after == nullptr) {
        envelope.contentChanged(versions, versions, true);
        return envelope.committed(context);
    }
    const auto afterVersions = controlContentVersions(ref.contentId, *after);
    const auto description = shift->getDescription();
    const auto undoId = controlUndoId(context.instanceShort(), processor.getUndoManager().entryIdOf(shift));
    const std::vector<std::string> names{undoActionName(*shift)};

    // Pitch-shift-only edits keep the content revision; the pitchShift token reflects the change.
    envelope.contentChanged(versions, afterVersions, true);
    controlDescribePitchShiftChange(envelope, ref.contentId, ref.snapshot->pitchShiftSettings,
                                    after->pitchShiftSettings);
    if (controlRenderInputChanged(versions, afterVersions))
        controlAddReRenderQueued(envelope, {ref.contentId});
    envelope.addWarning("KEY_NOT_TRANSPOSED", contentRef(ref.contentId));
    envelope.setUndoable(undoId, description.toStdString(), names);
    return envelope.committed(context);
}

} // namespace

void registerContentEditOps(ControlMethodTable& table)
{
    table.add(controlWriteMethod<EditNotesParams>("content.editNotes", {"edit.v1"}, parseEditNotes, runEditNotes));
    table.add(controlWriteMethod<SetPitchShiftParams>("content.setPitchShift", {"edit.v1"},
                                                     parseSetPitchShift, runSetPitchShift));
}

} // namespace OpenTune

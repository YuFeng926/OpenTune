// SPDX-License-Identifier: AGPL-3.0-or-later
#include "ContentTuneOps.h"

#include "EditSupport.h"
#include "OpsJson.h"
#include "OpsSupport.h"
#include "WriteEnvelope.h"

#include "Content/ContentEditCommands.h"
#include "Content/EditableContentSnapshot.h"
#include "Standalone/StandaloneUiControl.h"
#include "Control/Edit/ControlUndoId.h"
#include "PluginProcessor.h"
#include "Utils/F0Timeline.h"
#include "Utils/LocalizationManager.h"
#include "Utils/NoteGeneratorTypes.h"
#include "Utils/PitchControlConfig.h"
#include "Utils/ScaleSnap.h"
#include "Utils/PianoRollEditAction.h"
#include "Utils/PitchCurve.h"
#include "Utils/ScaleUiMapping.h"
#include "Utils/UndoActionNames.h"

#include <algorithm>
#include <cmath>
#include <numeric>

namespace OpenTune {

namespace {

/** Changes, created and removed list at most this many entries each. */
constexpr std::size_t kMaxListedEntries = 200;

JsonValue contentRef(const std::string& contentId)
{
    auto ref = JsonValue::object();
    ref.appendMember("contentId", JsonValue::string(contentId));
    return ref;
}

JsonValue keyInputJson(const DetectedKey& key)
{
    auto json = JsonValue::object();
    json.appendMember("root", JsonValue::integer(static_cast<int>(key.root)));
    json.appendMember("scale", JsonValue::string(controlScaleName(key.scale)));
    return json;
}

JsonValue field(JsonValue before, JsonValue after)
{
    return controlFieldJson(std::move(before), std::move(after), nullptr);
}

/** Whether the UI shows this content's key: the selected clip of the active track shows it, and the transport
    bar follows it on the editor's next heartbeat (PluginEditor's applyResolvedScaleForPlacementContent). */
bool keyShownInUi(ControlOpContext& context, const ContentKey& key)
{
    auto* bridge = context.bridge();
    const auto selected = bridge != nullptr ? bridge->selectedPlacementIds() : std::nullopt;
    if (!selected)
        return false;
    for (const auto& placement : controlLivePlacements(context))
        if (placement.placement.contentKey == key
            && std::find(selected->begin(), selected->end(), placement.placement.placementId) != selected->end())
            return true;
    return false;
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

/** The undo description of AUTO regenerate, the text the piano roll gives its AUTO entry
    (PianoRollComponent::applyAutoTuneToSelection()): LOC_RAW("AUTO correction"), the text in the language of the
    window at the time of the edit. */
juce::String autoTuneDescription()
{
    return LOC_RAW("AUTO correction");
}

/** The undo description of SNAP, the text the piano roll gives the AUTO button's snap
    (PianoRollComponent::applyAutoSnapToAllNotes()) and PianoRollToolHandler its double-click snap:
    LOC_RAW("Pitch snap"). */
juce::String snapDescription()
{
    return LOC_RAW("Pitch snap");
}

// ---- content.setKey -------------------------------------------------------------------------------

struct SetKeyParams
{
    ControlHandle contentId;
    DetectedKey key;
    std::optional<std::string> expectedKeyRevision;
};

/** Parses content.setKey params. */
bool parseSetKey(const JsonValue& params, SetKeyParams& out, std::string& why)
{
    ControlParamReader reader(params);
    std::optional<ControlHandle> contentId;
    if (!reader.onlyMembers({"contentId", "key", "expectedKeyRevision"})
        || !reader.optionalHandle("contentId", ControlHandleKind::Content, contentId)
        || !controlReadRevisionToken(reader, "expectedKeyRevision", out.expectedKeyRevision))
        return failWith(reader, why);
    if (!contentId)
        return reject(reader, why, "contentId is required");
    const JsonValue* key = reader.member("key");
    if (key == nullptr || !controlParseKeyInput(*key, out.key))
        return reject(reader, why, "key must be {root: 0..11, scale}");
    out.contentId = *contentId;
    return true;
}

Result<JsonValue> runSetKey(ControlOpContext& context, const SetKeyParams& params)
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
    if (auto conflict = controlCheckExpectedTokens(versions, std::nullopt, params.expectedKeyRevision))
        return *conflict;

    ControlWriteEnvelope envelope(context);
    auto commands = context.processor().getContentCommands();
    const auto keyEdit = commands->setDetectedKey(ref.key, params.key);
    if (!keyEdit)
        return controlOpError("INTERNAL", "", "OpenTune did not accept the key");
    const DetectedKey previous = keyEdit->before;
    if (!keyEdit->changed) {
        envelope.contentChanged(versions, versions, true);
        return envelope.committed(context);
    }

    // setDetectedKey() already clears redo and notifies the product owner.
    auto fields = JsonValue::object();
    if (previous.root != params.key.root || previous.origin == Origin::Unset)
        fields.appendMember(
            "root",
            field(previous.origin == Origin::Unset ? JsonValue() : JsonValue::integer(static_cast<int>(previous.root)),
                  JsonValue::integer(static_cast<int>(params.key.root))));
    if (previous.scale != params.key.scale || previous.origin == Origin::Unset)
        fields.appendMember(
            "scale",
            field(previous.origin == Origin::Unset ? JsonValue() : JsonValue::string(controlScaleName(previous.scale)),
                  JsonValue::string(controlScaleName(params.key.scale))));
    if (previous.origin != Origin::Manual)
        fields.appendMember("origin",
                            field(previous.origin == Origin::Automatic ? JsonValue::string("automatic") : JsonValue(),
                                  JsonValue::string("manual")));
    envelope.addChange("key", contentRef(ref.contentId), JsonValue(), std::move(fields));

    // The previous root and scale, with the key revision right after the change. A
    // content without a key before cannot get "no key" back; nor can an instance without edit.v1.
    JsonValue revert;
    const auto now = controlLiveSnapshot(context, ref.key);
    if (previous.origin != Origin::Unset && now != nullptr) {
        auto revertParams = JsonValue::object();
        revertParams.appendMember("contentId", JsonValue::string(ref.contentId));
        revertParams.appendMember("key", keyInputJson(previous));
        revertParams.appendMember("expectedKeyRevision",
                                  JsonValue::string(controlContentVersions(ref.contentId, *now).key));
        revert = controlRevertRecipe("content.setKey", std::move(revertParams));
    }
    if (keyShownInUi(context, ref.key)) {
        auto effect = JsonValue::object();
        effect.appendMember("revert", revert);
        envelope.addSideEffect("uiScaleChanged", std::move(effect));
    }
    envelope.setNotUndoable("ui_parity", std::move(revert));
    envelope.contentChanged(versions, now != nullptr ? controlContentVersions(ref.contentId, *now) : versions, true);
    return envelope.committed(context);
}

// ---- content.autoTune -----------------------------------------------------------------------------

enum class TuneMode {
    Regenerate,
    SnapNotes,
    NotesOnly
};

const char* modeName(TuneMode mode)
{
    switch (mode) {
        case TuneMode::Regenerate:
            return "regenerate";
        case TuneMode::SnapNotes:
            return "snapNotes";
        case TuneMode::NotesOnly:
            return "notesOnly";
    }
    return "regenerate";
}

struct AutoTuneParams
{
    ControlHandle contentId;
    TuneMode mode = TuneMode::Regenerate;
    std::string expectedRevision;
    /** Content seconds; empty for the whole content. */
    std::vector<std::pair<double, double>> ranges;
    std::optional<DetectedKey> key;
    bool clipKey = false;
    std::optional<std::string> expectedKeyRevision;
    std::optional<double> retuneSpeed;
    std::optional<double> vibratoDepth;
    std::optional<double> vibratoRateHz;
    std::optional<double> noteSplitCents;
    bool dryRun = false;
};

bool readRanges(ControlParamReader& reader, std::vector<std::pair<double, double>>& out)
{
    const JsonValue* ranges = reader.member("ranges");
    if (ranges == nullptr)
        return true;
    if (!ranges->isArray() || ranges->size() < 1 || ranges->size() > 16)
        return reader.fail("ranges must be an array of 1 to 16 ranges");
    for (std::size_t i = 0; i < ranges->size(); ++i) {
        const auto& range = ranges->at(i);
        const JsonValue* start = range.isObject() ? range.find("startContentSec") : nullptr;
        const JsonValue* end = range.isObject() ? range.find("endContentSec") : nullptr;
        if (start == nullptr || end == nullptr || range.size() != 2 || !start->isNumber() || !end->isNumber()
            || !std::isfinite(start->asDouble()) || !std::isfinite(end->asDouble()) || start->asDouble() < 0.0
            || end->asDouble() < 0.0 || end->asDouble() < start->asDouble())
            return reader.fail(
                "every range must be {startContentSec, endContentSec} of non-negative seconds with end >= start");
        out.emplace_back(start->asDouble(), end->asDouble());
    }
    return true;
}

bool readGeneratorParams(ControlParamReader& reader, AutoTuneParams& out)
{
    const JsonValue* params = reader.member("params");
    if (params == nullptr)
        return true;
    if (!params->isObject())
        return reader.fail("params must be an object");
    ControlParamReader inner(*params);
    if (!inner.onlyMembers({"retuneSpeed", "vibratoDepth", "vibratoRateHz", "noteSplitCents"})
        || !inner.optionalNumber("retuneSpeed", 0.0, 1.0, out.retuneSpeed)
        || !inner.optionalNumber("vibratoDepth", 0.0, 100.0, out.vibratoDepth)
        || !inner.optionalNumber("vibratoRateHz", 3.0, 12.0, out.vibratoRateHz)
        || !inner.optionalNumber("noteSplitCents", PitchControlConfig::kMinNoteSplitCents,
                                 PitchControlConfig::kMaxNoteSplitCents, out.noteSplitCents))
        return reader.fail("params." + inner.why());
    return true;
}

/** Parses content.autoTune params, including the conditions per mode. */
bool parseAutoTune(const JsonValue& params, AutoTuneParams& out, std::string& why)
{
    ControlParamReader reader(params);
    std::optional<ControlHandle> contentId;
    std::optional<std::string> expectedRevision;
    if (!reader.onlyMembers(
            {"contentId", "mode", "expectedRevision", "ranges", "key", "expectedKeyRevision", "params", "dryRun"})
        || !reader.optionalHandle("contentId", ControlHandleKind::Content, contentId)
        || !controlReadRevisionToken(reader, "expectedRevision", expectedRevision)
        || !controlReadRevisionToken(reader, "expectedKeyRevision", out.expectedKeyRevision)
        || !readRanges(reader, out.ranges) || !readGeneratorParams(reader, out))
        return failWith(reader, why);
    if (!contentId || !expectedRevision)
        return reject(reader, why, "contentId, mode and expectedRevision are required");
    const JsonValue* mode = reader.member("mode");
    bool known = false;
    for (const auto candidate : {TuneMode::Regenerate, TuneMode::SnapNotes, TuneMode::NotesOnly})
        if (mode != nullptr && mode->isString() && mode->text() == modeName(candidate)) {
            out.mode = candidate;
            known = true;
        }
    if (!known)
        return reject(reader, why, "mode must be regenerate, snapNotes or notesOnly");
    if (const JsonValue* key = reader.member("key")) {
        DetectedKey parsed;
        if (key->isString() && key->text() == "clipKey")
            out.clipKey = true;
        else if (controlParseKeyInput(*key, parsed))
            out.key = parsed;
        else
            return reject(reader, why, "key must be {root: 0..11, scale} or \"clipKey\"");
    }
    if (const JsonValue* dryRun = reader.member("dryRun")) {
        if (!dryRun->isBoolean())
            return reject(reader, why, "dryRun must be a boolean");
        out.dryRun = dryRun->asBoolean();
    }
    const bool hasKey = reader.member("key") != nullptr;
    const bool hasRanges = reader.member("ranges") != nullptr;
    switch (out.mode) {
        case TuneMode::Regenerate:
            if (!hasKey)
                return reject(reader, why, "mode regenerate needs key");
            break;
        case TuneMode::SnapNotes:
            if (!hasKey)
                return reject(reader, why, "mode snapNotes needs key");
            // noteSplitCents 是 regenerate 的分段阈值，SNAP 不生成音符，不用它。
            if (out.noteSplitCents)
                return reject(reader, why, "mode snapNotes takes no params.noteSplitCents");
            break;
        case TuneMode::NotesOnly:
            if (hasRanges || hasKey)
                return reject(reader, why, "mode notesOnly takes no ranges or key");
            break;
    }
    if (out.clipKey && !out.expectedKeyRevision)
        return reject(reader, why, "key clipKey needs expectedKeyRevision");
    out.contentId = *contentId;
    out.expectedRevision = *expectedRevision;
    return true;
}

/** 产品的创建默认（编辑器当前旋钮值）加本次请求的显式覆盖：缺省值与 UI 的生成输入同源。
    noteSplitCents 是 UI Note Split 旋钮设置的分段阈值。 */
NoteGeneratorParams generatorParams(ControlOpContext& context, const AutoTuneParams& params)
{
    NoteGeneratorParams generator = productNoteGenerationDefaults(context);
    if (params.retuneSpeed)
        generator.retuneSpeed = static_cast<float>(*params.retuneSpeed);
    if (params.vibratoDepth)
        generator.vibratoDepth = static_cast<float>(*params.vibratoDepth);
    if (params.vibratoRateHz)
        generator.vibratoRate = static_cast<float>(*params.vibratoRateHz);
    if (params.noteSplitCents)
        generator.policy.transitionThresholdCents = static_cast<float>(*params.noteSplitCents);
    return generator;
}

/** The params the mode actually used. SNAP does not generate notes, so its paramsUsed lists only the three
    correction parameters it reads, never the note-split threshold of the generator. */
JsonValue paramsUsedJson(const NoteGeneratorParams& generator, TuneMode mode)
{
    auto json = JsonValue::object();
    json.appendMember("retuneSpeed", controlJsonNumber(generator.retuneSpeed, 4));
    json.appendMember("vibratoDepth", controlJsonNumber(generator.vibratoDepth, 4));
    json.appendMember("vibratoRateHz", controlJsonNumber(generator.vibratoRate, 4));
    if (mode != TuneMode::SnapNotes)
        json.appendMember("noteSplitCents", controlJsonNumber(generator.policy.transitionThresholdCents, 4));
    return json;
}

bool sameNote(const Note& a, const Note& b)
{
    return a.startTime == b.startTime && a.endTime == b.endTime && a.pitch == b.pitch
           && a.originalPitch == b.originalPitch && a.pitchOffset == b.pitchOffset && a.retuneSpeed == b.retuneSpeed
           && a.vibratoDepth == b.vibratoDepth && a.vibratoRate == b.vibratoRate
           && a.pitchDriftScale == b.pitchDriftScale && a.isVoiced == b.isVoiced;
}

/**
 * The notes before the call that regenerate replaced (removed) and the notes after it that are new (created):
 * the shared regenerate command removes every note that overlaps a committed range and copies the
 * others unchanged, so a note after the call is new unless it equals one of the notes kept. A note inside a
 * range is replaced even when the generator happens to make an equal one.
 */
void diffNotes(const std::vector<Note>& before, const std::vector<Note>& after,
               const PitchCurveSnapshot& curve, const std::vector<F0FrameRange>& committed,
               std::vector<std::size_t>& removed, std::vector<std::size_t>& created)
{
    // 与提交 owner 同一判定：音符与提交区间按秒严格相交才算被替换，不做帧投影。
    const F0Timeline timeline = F0Timeline::forCurve(curve);
    std::vector<NoteRangeSeconds> committedSeconds;
    committedSeconds.reserve(committed.size());
    for (const auto& range : committed)
        committedSeconds.push_back({timeline.timeAtFrame(range.startFrame),
                                    timeline.timeAtFrame(range.endFrameExclusive)});

    std::vector<const Note*> kept;
    for (std::size_t i = 0; i < before.size(); ++i) {
        const auto& note = before[i];
        const bool overlaps = std::any_of(committedSeconds.begin(), committedSeconds.end(),
                                          [&note](const NoteRangeSeconds& range) {
            return note.endTime > range.startSeconds && note.startTime < range.endSeconds;
        });
        if (overlaps)
            removed.push_back(i);
        else
            kept.push_back(&note);
    }
    for (std::size_t j = 0; j < after.size(); ++j) {
        const auto match = std::find_if(kept.begin(), kept.end(),
                                        [&](const Note* note) { return note != nullptr && sameNote(*note, after[j]); });
        if (match != kept.end())
            *match = nullptr;
        else
            created.push_back(j);
    }
}

/** Lists removed notes (at the revision before) and created notes (at the revision after; for a prediction at
    the current one), at most kMaxListedEntries each; returns {removed, created} omitted counts. removed and
    created hold positions in before and after as stored; the entries carry the content.getNotes index of each
    list (NoteIndex positions), in that order. */
std::pair<std::size_t, std::size_t> listNotes(ControlWriteEnvelope& envelope, const std::string& contentId,
                                              const std::vector<Note>& before, const NoteIndex& beforeIndex,
                                              const std::string& revisionBefore,
                                              const std::vector<Note>& after, const NoteIndex& afterIndex,
                                              const std::string& revisionAfter,
                                              const std::vector<std::size_t>& removedStored,
                                              const std::vector<std::size_t>& createdStored)
{
    auto removed = removedStored;
    auto created = createdStored;
    std::sort(removed.begin(), removed.end(), [&beforeIndex](std::size_t a, std::size_t b) {
        return beforeIndex.positionOf(a) < beforeIndex.positionOf(b);
    });
    std::sort(created.begin(), created.end(), [&afterIndex](std::size_t a, std::size_t b) {
        return afterIndex.positionOf(a) < afterIndex.positionOf(b);
    });
    for (std::size_t i = 0; i < removed.size() && i < kMaxListedEntries; ++i) {
        const auto position = beforeIndex.positionOf(removed[i]);
        envelope.addRemoved("note", controlNoteRefJson(contentId, position, revisionBefore),
                            controlNoteLabelJson(position, before[removed[i]]));
    }
    for (std::size_t i = 0; i < created.size() && i < kMaxListedEntries; ++i) {
        const auto position = afterIndex.positionOf(created[i]);
        envelope.addCreated("note", controlNoteRefJson(contentId, position, revisionAfter),
                            controlNoteLabelJson(position, after[created[i]]));
    }
    return {removed.size() > kMaxListedEntries ? removed.size() - kMaxListedEntries : 0,
            created.size() > kMaxListedEntries ? created.size() - kMaxListedEntries : 0};
}

/** The members of the result besides the envelope. omitted is
    {removed, created}; generator is the params of every mode (null for none) and paramsUsed lists the fields
    that mode used. */
void appendAutoTuneMembers(JsonValue& result, TuneMode mode, const std::optional<DetectedKey>& keyUsed,
                           const std::optional<NoteGeneratorParams>& generator, std::size_t before, std::size_t after,
                           std::pair<std::size_t, std::size_t> omitted, std::size_t omittedChanges = 0)
{
    auto omittedCount = JsonValue::object();
    omittedCount.appendMember("changes", JsonValue::integer(static_cast<std::int64_t>(omittedChanges)));
    omittedCount.appendMember("created", JsonValue::integer(static_cast<std::int64_t>(omitted.second)));
    omittedCount.appendMember("removed", JsonValue::integer(static_cast<std::int64_t>(omitted.first)));
    result.appendMember("omittedCount", std::move(omittedCount));
    result.appendMember("mode", JsonValue::string(modeName(mode)));
    result.appendMember("keyUsed", keyUsed ? keyInputJson(*keyUsed) : JsonValue());
    result.appendMember("paramsUsed", generator ? paramsUsedJson(*generator, mode) : JsonValue());
    auto noteCount = JsonValue::object();
    noteCount.appendMember("before", JsonValue::integer(static_cast<std::int64_t>(before)));
    noteCount.appendMember("after", JsonValue::integer(static_cast<std::int64_t>(after)));
    result.appendMember("noteCount", std::move(noteCount));
}

/** Frame ranges of the requested content ranges on the content's analysis timeline; the whole content without
    ranges. Empty and fully out-of-timeline ranges are left out. */
std::vector<F0FrameRange> frameRanges(const PitchCurveSnapshot& curve, const AutoTuneParams& params)
{
    std::vector<F0FrameRange> out;
    if (params.ranges.empty()) {
        if (curve.size() > 0)
            out.push_back({0, static_cast<int>(curve.size())});
    } else {
        for (const auto& [start, end] : params.ranges) {
            if (const auto range = f0FrameRangeForSeconds(curve, start, end))
                out.push_back(*range);
        }
    }

    return mergeFrameRanges(std::move(out));
}

Result<JsonValue> runRegenerate(ControlOpContext& context, const AutoTuneParams& params, const ControlContentRef& ref,
                                const ControlContentVersions& versions, const DetectedKey& key)
{
    auto& processor = context.processor();
    auto commands = processor.getContentCommands();
    const auto generator = generatorParams(context, params);
    // makeScaleSnapConfig(): the key's scale for the snap, none for chromatic, as the UI maps its scale.
    const auto scaleSnap = makeScaleSnapConfig(key);
    const auto& curve = *ref.snapshot->pitchCurve;
    const auto ranges = frameRanges(curve, params);
    const auto beforeNotes = ref.snapshot->notes;

    ControlWriteEnvelope envelope(context);
    const juce::String description = autoTuneDescription();
    // 未生成任何音符（例如全部请求段为空）时与基线一致：不提交、响应报告 noOp。
    std::vector<F0FrameRange> committed;
    std::vector<Note> afterNotes = beforeNotes;
    std::shared_ptr<const EditableContentSnapshot> afterSnapshot;
    std::string revisionAfter = versions.revision();
    if (params.dryRun) {
        // dryRun 只预测：planner 恰好一次，零 commit/undo/dirty。
        const auto plan = ContentEditCommands::planAutoTuneRanges(*ref.snapshot, ranges, generator, scaleSnap);
        if (plan) {
            committed = plan->writes;
            afterNotes = plan->notes;
        }
        envelope.contentChanged(versions, versions, true);
    } else {
        // The commit's entries are the API's, not the user's.
        UndoOriginScope originScope(processor.getUndoManager(), UndoOrigin::Control);
        auto edit = commands->commitAutoTuneRangesUndoable(ref.key, ranges, generator, scaleSnap, description);
        if (edit.status == ContentAutoTuneRangesCommitResult::Status::CommitFailed)
            return controlOpError("INTERNAL", "", "OpenTune did not commit the generated notes");
        if (edit.status == ContentAutoTuneRangesCommitResult::Status::Committed) {
            // 同一次提交实际使用的规划范围。
            committed = edit.plan->writes;
            afterSnapshot = edit.commit.snapshot;
            afterNotes = afterSnapshot->notes;
            const auto undoId =
                controlUndoId(context.instanceShort(), processor.getUndoManager().entryIdOf(edit.commit.undoAction));
            const std::vector<std::string> names{undoActionName(*edit.commit.undoAction)};
            envelope.setUndoable(undoId, description.toStdString(), names);
            const auto afterVersions = controlContentVersions(ref.contentId, *edit.commit.snapshot);
            revisionAfter = afterVersions.revision();
            envelope.contentChanged(versions, afterVersions, true);
            if (controlRenderInputChanged(versions, afterVersions))
                controlAddReRenderQueued(envelope, {ref.contentId});
        } else {
            envelope.contentChanged(versions, versions, true);
        }
    }

    std::vector<std::size_t> removed;
    std::vector<std::size_t> created;
    diffNotes(beforeNotes, afterNotes, curve, committed, removed, created);
    // Notes that overlap a range but do not lie inside one are dropped, not regenerated: the commit removes
    // every note that overlaps the range and generates only inside it (an OpenTune behaviour).
    auto dropped = JsonValue::array();
    const auto& beforeIndex = *ref.snapshot->noteIndex;
    std::optional<NoteIndex> afterIndex;
    const NoteIndex& afterIndexRef = afterSnapshot != nullptr ? *afterSnapshot->noteIndex
                                                              : afterIndex.emplace(NoteIndex::build(afterNotes));
    const auto byBeforeOrder = [&beforeIndex](std::size_t a, std::size_t b) {
        return beforeIndex.positionOf(a) < beforeIndex.positionOf(b);
    };
    std::sort(removed.begin(), removed.end(), byBeforeOrder);
    for (const auto stored : removed) {
        const auto index = beforeIndex.positionOf(stored);
        const auto& note = beforeNotes[stored];
        const auto noteRange = f0FrameRangeForSeconds(curve, note.startTime, note.endTime);
        const bool inside = noteRange && std::any_of(committed.begin(), committed.end(), [&noteRange](const auto& range) {
            return noteRange->startFrame >= range.startFrame
                   && noteRange->endFrameExclusive <= range.endFrameExclusive;
        });
        if (inside || dropped.size() >= kMaxListedEntries)
            continue;
        auto entry = JsonValue::object();
        auto noteRef = JsonValue::object();
        noteRef.appendMember("index", JsonValue::integer(static_cast<std::int64_t>(index)));
        noteRef.appendMember("atRevision", JsonValue::string(versions.revision()));
        entry.appendMember("note", std::move(noteRef));
        entry.appendMember("startContentSec", controlJsonSeconds(note.startTime));
        entry.appendMember("endContentSec", controlJsonSeconds(note.endTime));
        dropped.append(std::move(entry));
    }

    const auto omitted = listNotes(envelope, ref.contentId, beforeNotes, beforeIndex, versions.revision(), afterNotes,
                                   afterIndexRef, revisionAfter, removed, created);
    if (dropped.size() != 0) {
        auto data = JsonValue::object();
        data.appendMember("notes", std::move(dropped));
        envelope.addWarning("DROPPED_BOUNDARY_NOTES", contentRef(ref.contentId), std::move(data));
    }
    JsonValue result;
    if (params.dryRun) {
        if (!committed.empty())
            controlAddReRenderQueued(envelope, {ref.contentId});
        result = envelope.predicted(context);
    } else {
        result = envelope.committed(context);
    }
    appendAutoTuneMembers(result, TuneMode::Regenerate, key, generator, beforeNotes.size(), afterNotes.size(), omitted);
    return result;
}

Result<JsonValue> runNotesOnly(ControlOpContext& context, const AutoTuneParams& params, const ControlContentRef& ref,
                               const ControlContentVersions& versions)
{
    auto commands = context.processor().getContentCommands();
    const auto generator = generatorParams(context, params);
    const auto beforeNotes = ref.snapshot->notes;
    const auto& beforeIndex = *ref.snapshot->noteIndex;
    std::vector<Note> afterNotes;
    std::shared_ptr<const EditableContentSnapshot> afterSnapshot;
    std::optional<ControlContentVersions> afterVersions;
    if (params.dryRun) {
        auto patch = commands->planGenerateNotesOnly(*ref.snapshot, generator);
        if (!patch)
            return controlOpError("INTERNAL", "", "OpenTune's note generator returned no valid result");
        afterNotes = mergeNotesRange(beforeNotes, patch->affectedRange, patch->afterNotesInRange);
    }
    ControlWriteEnvelope envelope(context);
    std::string revisionAfter = versions.revision();
    if (!params.dryRun) {
        // Replaces all notes through the same command as OpenTune's note-generation entry. A generator that returns
        // no valid result changes nothing.
        UndoOriginScope originScope(context.processor().getUndoManager(), UndoOrigin::Control);
        afterSnapshot = commands->generateNotesOnly(ref.key, generator);
        if (afterSnapshot == nullptr)
            return controlOpError("INTERNAL", "", "OpenTune's note generator returned no valid result");
        afterNotes = afterSnapshot->notes;
        afterVersions = controlContentVersions(ref.contentId, *afterSnapshot);
        revisionAfter = afterVersions->revision();
        envelope.contentChanged(versions, *afterVersions, true);
        if (controlRenderInputChanged(versions, *afterVersions))
            controlAddReRenderQueued(envelope, {ref.contentId});
    }
    std::optional<NoteIndex> dryRunAfterIndex;
    const NoteIndex& afterIndex = afterSnapshot != nullptr ? *afterSnapshot->noteIndex
                                                           : dryRunAfterIndex.emplace(NoteIndex::build(afterNotes));
    // The note-generation command replaces the notes of a range that covers the whole content: every note
    // before is removed, every note after is new.
    std::vector<std::size_t> removed(beforeNotes.size());
    std::vector<std::size_t> created(afterNotes.size());
    std::iota(removed.begin(), removed.end(), std::size_t{0});
    std::iota(created.begin(), created.end(), std::size_t{0});
    const auto omitted = listNotes(envelope, ref.contentId, beforeNotes, beforeIndex, versions.revision(), afterNotes,
                                   afterIndex, revisionAfter, removed, created);
    auto counts = JsonValue::object();
    counts.appendMember("removedCount", JsonValue::integer(static_cast<std::int64_t>(removed.size())));
    counts.appendMember("createdCount", JsonValue::integer(static_cast<std::int64_t>(created.size())));
    envelope.addWarning("REPLACES_ALL_NOTES", contentRef(ref.contentId), std::move(counts));
    JsonValue result;
    if (params.dryRun) {
        envelope.contentChanged(versions, versions, true);
        // The topology commit always advances the notes revision, so the
        // commit reports the content in reRenderQueued: the prediction lists the side effects the commit would have.
        controlAddReRenderQueued(envelope, {ref.contentId});
        result = envelope.predicted(context);
    } else {
        // No request can bring the previous notes back.
        envelope.addWarning("IRREVERSIBLE", contentRef(ref.contentId));
        envelope.setNotUndoable("ui_parity");
        result = envelope.committed(context);
    }
    appendAutoTuneMembers(result, TuneMode::NotesOnly, std::nullopt, generator, beforeNotes.size(), afterNotes.size(),
                          omitted);
    return result;
}

/**
 * Mode snapNotes: SNAP, the AUTO button in the openDyne scheme (PianoRollComponent::applyAutoSnapToAllNotes()),
 * through the shared content planner, with the explicit key. Without ranges it snaps every note, as the button does
 * without a note selection; ranges select the union of notes that overlap them. params gives the correction
 * parameters of this snap (product defaults for the absent ones), the same ones the button takes from its knobs.
 * The complete edit is committed once through the same owner as the button.
 */
Result<JsonValue> runSnapNotes(ControlOpContext& context, const AutoTuneParams& params, const ControlContentRef& ref,
                               const ControlContentVersions& versions, const DetectedKey& key)
{
    auto& processor = context.processor();
    auto commands = processor.getContentCommands();
    const auto generator = generatorParams(context, params);
    // makeScaleSnapConfig(); chromatic (no scale snap) quantizes to semitones, as the button's ScaleSnapConfig{}.
    const auto scaleSnap = makeScaleSnapConfig(key).value_or(ScaleSnapConfig{});
    const auto& curve = *ref.snapshot->pitchCurve;
    const auto beforeNotes = ref.snapshot->notes;
    const auto& beforeIndex = *ref.snapshot->noteIndex;
    std::optional<std::vector<std::size_t>> targets;
    if (!params.ranges.empty()) {
        targets.emplace();
        std::vector<std::size_t> hits;
        for (const auto& [start, end] : params.ranges) {
            if (!f0FrameRangeForSeconds(curve, start, end))
                continue;
            hits.clear();
            beforeIndex.queryRange(start, end, hits);
            for (const auto position : hits)
                targets->push_back(beforeIndex.storageAt(position));
        }
        std::sort(targets->begin(), targets->end());
        targets->erase(std::unique(targets->begin(), targets->end()), targets->end());
    }
    ControlWriteEnvelope envelope(context);
    const juce::String description = snapDescription();
    const auto plan = commands->planAutoSnap(*ref.snapshot, targets, scaleSnap, generator);
    const bool changed = plan.status == ContentAutoSnapPlan::Status::Commit;
    std::vector<Note> afterNotes = plan.notes;
    std::shared_ptr<const EditableContentSnapshot> afterSnapshot;
    std::string revisionAfter = versions.revision();
    std::optional<ControlContentVersions> committedVersions;
    if (!params.dryRun && changed) {
        // The commit's entries are the API's, not the user's.
        UndoOriginScope originScope(processor.getUndoManager(), UndoOrigin::Control);
        auto edit = commands->commitNotesAndSegmentsUndoableInRanges(
            ref.key, plan.notes, plan.correction.segments, plan.correction.writes,
            plan.correction.noteRanges, description);
        if (edit.snapshot == nullptr || edit.undoAction == nullptr)
            return controlOpError("INTERNAL", "", "OpenTune did not commit the snap");
        afterSnapshot = edit.snapshot;
        afterNotes = afterSnapshot->notes;
        committedVersions = controlContentVersions(ref.contentId, *afterSnapshot);
        revisionAfter = committedVersions->revision();
        const auto undoId =
            controlUndoId(context.instanceShort(), processor.getUndoManager().entryIdOf(edit.undoAction));
        const std::vector<std::string> names{undoActionName(*edit.undoAction)};
        envelope.setUndoable(undoId, description.toStdString(), names);
    }
    std::optional<NoteIndex> builtAfterIndex;
    const NoteIndex& afterIndex = afterSnapshot != nullptr ? *afterSnapshot->noteIndex
                                                           : builtAfterIndex.emplace(NoteIndex::build(afterNotes));
    const auto omittedChanges =
        controlListNoteChanges(envelope, ref.contentId, beforeNotes, beforeIndex, afterNotes, afterIndex,
                               revisionAfter, kMaxListedEntries);
    JsonValue result;
    if (params.dryRun) {
        envelope.contentChanged(versions, versions, true);
        if (changed)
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
    appendAutoTuneMembers(result, TuneMode::SnapNotes, key, generator, beforeNotes.size(), afterNotes.size(), {0, 0},
                          omittedChanges);
    return result;
}

Result<JsonValue> runAutoTune(ControlOpContext& context, const AutoTuneParams& params)
{
    auto content = controlResolveContent(context, params.contentId);
    if (!content.ok())
        return content.error();
    const auto& ref = content.value();
    if (auto busy = controlCheckBusy(context))
        return *busy;
    if (params.mode != TuneMode::NotesOnly || !ContentEditCommands::canGenerateNotesOnly(*ref.snapshot)) {
        if (auto notReady = controlCheckContentReady(context, ref))
            return *notReady;
    }
    const auto versions = controlContentVersions(ref.contentId, *ref.snapshot);
    if (auto conflict = controlCheckExpectedTokens(versions, params.expectedRevision, params.expectedKeyRevision))
        return *conflict;
    if (params.mode == TuneMode::NotesOnly)
        return runNotesOnly(context, params, ref, versions);
    // clipKey: the content's own key, guarded by expectedKeyRevision above. A content without a key
    // (content.getDetails reports key null) has none to use: the default value of DetectedKey would be
    // snapped to and reported as keyUsed as if it were the content's key.
    if (params.clipKey && ref.snapshot->detectedKey.origin == Origin::Unset)
        return controlOpError("INVALID_ARGUMENT", "content_key_unset",
                              "key clipKey names the content's own key, but the content has no key; give the key "
                              "explicitly");
    DetectedKey key = params.key.value_or(ref.snapshot->detectedKey);
    if (params.mode == TuneMode::SnapNotes)
        return runSnapNotes(context, params, ref, versions, key);
    return runRegenerate(context, params, ref, versions, key);
}

} // namespace

void registerContentTuneOps(ControlMethodTable& table)
{
    table.add(controlWriteMethod<SetKeyParams>("content.setKey", {"edit.v1"}, parseSetKey, runSetKey));
    table.add(controlWriteMethod<AutoTuneParams>("content.autoTune", {"edit.v1"}, parseAutoTune, runAutoTune));
}

} // namespace OpenTune

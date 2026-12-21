// SPDX-License-Identifier: AGPL-3.0-or-later
#include "WriteEnvelope.h"

#include "JobKinds.h"
#include "Control/ControlJobs.h"
#include "Standalone/StandaloneUiControl.h"
#include "PluginProcessor.h"

#include <algorithm>

namespace OpenTune {

namespace {

JsonValue revisionPair(const std::string* before, const std::string* after)
{
    auto pair = JsonValue::object();
    pair.appendMember("before", before != nullptr ? JsonValue::string(*before) : JsonValue());
    pair.appendMember("after", after != nullptr ? JsonValue::string(*after) : JsonValue());
    return pair;
}

/** The components of a content's versions, by protocol name. */
// clang-format off
const std::pair<const char*, std::string ControlContentVersions::*> kContentComponents[] = {
    {"notes", &ControlContentVersions::notes},
    {"pitch", &ControlContentVersions::pitch},
    {"content", &ControlContentVersions::content},
    {"grid", &ControlContentVersions::grid},
    {"key", &ControlContentVersions::key},
    {"pitchShift", &ControlContentVersions::pitchShift},
};
// clang-format on

bool hasWarning(const JsonValue& warnings, const char* code)
{
    for (std::size_t i = 0; i < warnings.size(); ++i)
        if (const JsonValue* existing = warnings.at(i).find("code"); existing != nullptr && existing->text() == code)
            return true;
    return false;
}

} // namespace

// ---- Checks before a write ------------------------------------------------------------------------

std::optional<Error> controlCheckBusy(ControlOpContext& context, ControlBusyScope scope)
{
    // StandaloneUiControl::queryBusy(): the editor's own flags of gestures, modal dialogs and running
    // operations. The UI has priority: the write is refused rather than queued.
    auto* bridge = context.bridge();
    const auto busy = bridge != nullptr ? bridge->queryBusy() : std::nullopt;
    // OpenTuneAudioProcessor::isExportBusy(): the shared export busy state that the editor's export and
    // export.start keep on the processor. It belongs to the processor, so it is held also without an editor.
    const bool exportBusy = context.processor().isExportBusy();
    auto* jobs = scope == ControlBusyScope::Quit ? context.jobs() : nullptr;
    if (busy && busy->pointerDown)
        return controlOpError("BUSY", "pointer_down", "the user is in the middle of a mouse or pen gesture");
    if (busy && busy->modalOpen && scope != ControlBusyScope::DialogDismiss)
        return controlOpError("BUSY", "modal_open", "a modal dialog is open in OpenTune");
    if (busy && busy->importRunning)
        return controlOpError("BUSY", "import_in_progress", "an import started in the OpenTune UI is running");
    if ((exportBusy || (busy && busy->exportRunning))
        && !controlJobReleasesBusy(jobs, JobBusyBypass::Export))
        return controlOpError("BUSY", "export_in_progress", "an export is running");
    if (busy && busy->operationRunning
        && !controlJobReleasesBusy(jobs, JobBusyBypass::ProjectOperation))
        return controlOpError("BUSY", "project_operation", "a project save or open is running");
    return std::nullopt;
}

// ---- Pieces of a write result ----------------------------------------------------------------------

bool controlProjectDirty(ControlOpContext& context)
{
    auto* bridge = context.bridge();
    if (bridge == nullptr)
        return false;
    const auto info = bridge->projectInfo();
    return info && info->dirty;
}

JsonValue controlRevertRecipe(std::string method, JsonValue params, bool requiresConsent)
{
    auto recipe = JsonValue::object();
    recipe.appendMember("method", JsonValue::string(std::move(method)));
    recipe.appendMember("params", params.isObject() ? std::move(params) : JsonValue::object());
    if (requiresConsent)
        recipe.appendMember("requiresConsent", JsonValue::boolean(true));
    return recipe;
}

JsonValue controlUiSnapshot(ControlOpContext& context, std::string& nullReason)
{
    auto* bridge = context.bridge();
    if (bridge == nullptr) {
        nullReason = "no_editor";
        return JsonValue();
    }
    const auto view = bridge->viewState();
    const auto selected = bridge->selectedPlacementIds();
    if (!view || !selected) {
        nullReason = "unavailable";
        return JsonValue();
    }
    auto json = JsonValue::object();
    json.appendMember("workspace", JsonValue::string(view->workspace == "pianoRoll" ? "pianoRoll" : "arrangement"));
    JsonValue pianoRollContent;
    if (view->pianoRollPlacementId != 0) {
        ControlHandle handle;
        handle.kind = ControlHandleKind::Placement;
        handle.instanceShort = context.instanceShort();
        handle.epoch = controlContentEpoch(context);
        handle.object = view->pianoRollPlacementId;
        const auto placement = controlResolvePlacement(context, handle);
        if (placement.ok())
            pianoRollContent = JsonValue::string(controlContentId(context, placement.value().placement.contentKey));
    }
    json.appendMember("pianoRollContentId", std::move(pianoRollContent));
    const auto* arrangement = context.processor().getStandaloneArrangement();
    const int activeTrack = arrangement != nullptr ? arrangement->getActiveTrackId() : -1;
    json.appendMember("activeTrackId", activeTrack >= 0 ? JsonValue::integer(activeTrack) : JsonValue());
    auto ids = JsonValue::array();
    for (const auto id : *selected)
        if (id != 0)
            ids.append(JsonValue::string(controlPlacementId(context, id)));
    json.appendMember("selectedPlacementIds", std::move(ids));
    bool derived = false;
    json.appendMember("visibleTrackCount", JsonValue::integer(controlVisibleTrackCount(context, derived)));
    return json;
}

// ---- The write envelope ----------------------------------------------------------------------------

ControlWriteEnvelope::ControlWriteEnvelope(ControlOpContext& context)
    : dirtyBefore_(controlProjectDirty(context))
{}

void ControlWriteEnvelope::addChange(std::string entity, JsonValue ref, JsonValue label, JsonValue fields)
{
    auto change = JsonValue::object();
    change.appendMember("entity", JsonValue::string(std::move(entity)));
    change.appendMember("ref", std::move(ref));
    change.appendMember("label", std::move(label));
    change.appendMember("fields", std::move(fields));
    changes_.append(std::move(change));
}

void ControlWriteEnvelope::addCreated(std::string entity, JsonValue ref, JsonValue label)
{
    auto item = JsonValue::object();
    item.appendMember("entity", JsonValue::string(std::move(entity)));
    item.appendMember("ref", std::move(ref));
    item.appendMember("label", std::move(label));
    created_.append(std::move(item));
}

void ControlWriteEnvelope::addRemoved(std::string entity, JsonValue ref, JsonValue label)
{
    auto item = JsonValue::object();
    item.appendMember("entity", JsonValue::string(std::move(entity)));
    item.appendMember("ref", std::move(ref));
    item.appendMember("label", std::move(label));
    removed_.append(std::move(item));
}

void ControlWriteEnvelope::addIdMapEntry(JsonValue entry)
{
    idMap_.append(std::move(entry));
}

void ControlWriteEnvelope::addWarning(std::string code, JsonValue subject, JsonValue data)
{
    auto warning = JsonValue::object();
    warning.appendMember("code", JsonValue::string(std::move(code)));
    warning.appendMember("subject", std::move(subject));
    warning.appendMember("data", std::move(data));
    warnings_.append(std::move(warning));
}

void ControlWriteEnvelope::addSideEffect(std::string name, JsonValue effect)
{
    if (!effect.isObject())
        effect = JsonValue::object();
    if (effect.find("revert") == nullptr)
        effect.appendMember("revert", JsonValue());
    sideEffects_.set(std::move(name), std::move(effect));
}

void ControlWriteEnvelope::watchArrangement(std::string beforeRevision)
{
    if (!arrangementBefore_)
        arrangementBefore_ = std::move(beforeRevision);
}

void ControlWriteEnvelope::watchTrackState(std::string beforeRevision)
{
    if (!trackStateBefore_)
        trackStateBefore_ = std::move(beforeRevision);
}

void ControlWriteEnvelope::contentChanged(std::optional<ControlContentVersions> before,
                                          std::optional<ControlContentVersions> after, bool reportToken)
{
    if (!before && !after)
        return;
    jassert(!before || !after || before->contentId == after->contentId);
    const std::string contentId = before ? before->contentId : after->contentId;
    for (auto& fact : contentFacts_) {
        if (fact.contentId != contentId)
            continue;
        if (after)
            fact.after = std::move(after);
        else if (before && fact.after)
            fact.after.reset();
        if (before && !fact.before)
            fact.before = std::move(before);
        fact.reportToken = fact.reportToken || reportToken;
        return;
    }
    contentFacts_.push_back({contentId, std::move(before), std::move(after), reportToken});
}

void ControlWriteEnvelope::touchPlacement(std::uint64_t placementId)
{
    if (std::find(touchedPlacements_.begin(), touchedPlacements_.end(), placementId) == touchedPlacements_.end())
        touchedPlacements_.push_back(placementId);
}

void ControlWriteEnvelope::setUndoable(std::string undoId, std::string description,
                                       std::vector<std::string> innerActions)
{
    undo_ = JsonValue::object();
    undo_.appendMember("undoable", JsonValue::boolean(true));
    undo_.appendMember("undoId", JsonValue::string(std::move(undoId)));
    undo_.appendMember("description", controlJsonText(description, 200));
    auto actions = JsonValue::array();
    for (auto& action : innerActions)
        actions.append(JsonValue::string(std::move(action)));
    undo_.appendMember("innerActions", std::move(actions));
    undo_.appendMember("steps", JsonValue::integer(1));
    undoSet_ = true;
    undoable_ = true;
    undoReason_.clear();
    revertNull_ = false;
}

void ControlWriteEnvelope::setNotUndoable(std::string reason, JsonValue revert)
{
    undoSet_ = true;
    undoable_ = false;
    undoReason_ = reason;
    revertNull_ = revert.isNull();
    undo_ = JsonValue::object();
    undo_.appendMember("undoable", JsonValue::boolean(false));
    undo_.appendMember("reason", JsonValue::string(std::move(reason)));
    undo_.appendMember("revert", std::move(revert));
}

JsonValue ControlWriteEnvelope::build(ControlOpContext& context, State state, JsonValue jobRef)
{
    // The state after the call, as far as the recorded facts need it. The arrangement revision is the
    // object's own revision; the live placement scan is only for the touched placement tokens, in live order.
    const auto placements = touchedPlacements_.empty() ? std::vector<ControlPlacementRef>{}
                                                       : controlLivePlacements(context);
    const std::string arrangementAfter = controlArrangementRevision(context);
    const std::optional<std::string> trackStateAfter = trackStateBefore_
        ? std::optional<std::string>(controlTrackStateVersion(context))
        : std::nullopt;

    JsonValue diff = JsonValue::object();
    bool anyDiff = false;
    JsonValue arrangementDiff;
    if (state != State::Predicted && arrangementBefore_ && *arrangementBefore_ != arrangementAfter) {
        arrangementDiff = revisionPair(&*arrangementBefore_, &arrangementAfter);
        anyDiff = true;
    }
    diff.appendMember("arrangement", std::move(arrangementDiff));
    JsonValue trackStateDiff;
    if (state != State::Predicted && trackStateBefore_ && trackStateAfter && *trackStateBefore_ != *trackStateAfter) {
        trackStateDiff = revisionPair(&*trackStateBefore_, &*trackStateAfter);
        anyDiff = true;
    }
    diff.appendMember("trackState", std::move(trackStateDiff));
    auto diffContents = JsonValue::array();
    for (const auto& fact : contentFacts_) {
        if (state == State::Predicted)
            break;
        auto changed = JsonValue::object();
        for (const auto& [name, member] : kContentComponents) {
            const std::string* was = fact.before ? &((*fact.before).*member) : nullptr;
            const std::string* now = fact.after ? &((*fact.after).*member) : nullptr;
            if (was == nullptr || now == nullptr || *was != *now)
                changed.appendMember(name, revisionPair(was, now));
        }
        if (changed.size() == 0)
            continue;
        anyDiff = true;
        auto entry = JsonValue::object();
        entry.appendMember("contentId", JsonValue::string(fact.contentId));
        entry.appendMember("changed", std::move(changed));
        diffContents.append(std::move(entry));
    }
    diff.appendMember("contents", std::move(diffContents));

    // A side effect is a change as well: a write that only had side effects is no no-op.
    const bool recorded = changes_.size() != 0 || created_.size() != 0 || removed_.size() != 0 || idMap_.size() != 0
                          || sideEffects_.size() != 0 || effective_;
    // A method hands its work to a job before it changes anything: recorded facts never differ yet.
    jassert(state != State::HandedToJob || !anyDiff);
    const bool noOp = state == State::Committed && !recorded && !anyDiff;

    JsonValue undo;
    if (state == State::Committed) {
        if (noOp && !undoSet_) {
            undo = JsonValue::object();
            undo.appendMember("undoable", JsonValue::boolean(false));
            undo.appendMember("reason", JsonValue::string("no_op"));
            undo.appendMember("revert", JsonValue());
        } else {
            // With changes, or a no-op whose method set its own descriptor.
            jassert(undo_.isObject());
            if (!undo_.isObject())
                setNotUndoable("no_upstream_undo");
            undo = undo_;
            // Changes that are neither undoable nor revertible are marked IRREVERSIBLE, except view state
            // and calls that changed nothing.
            if (!noOp && !undoable_ && revertNull_ && undoReason_ != "not_persisted_state" && undoReason_ != "no_op"
                && !hasWarning(warnings_, "IRREVERSIBLE"))
                addWarning("IRREVERSIBLE");
        }
    }

    auto tokens = JsonValue::object();
    tokens.appendMember("arrangementRevision", JsonValue::string(arrangementAfter));
    auto tokenContents = JsonValue::array();
    for (const auto& fact : contentFacts_)
        if (fact.reportToken && fact.after)
            tokenContents.append(fact.after->tokensJson());
    tokens.appendMember("contents", std::move(tokenContents));
    auto tokenPlacements = JsonValue::array();
    for (const auto& placement : placements) {
        if (std::find(touchedPlacements_.begin(), touchedPlacements_.end(), placement.placement.placementId)
            == touchedPlacements_.end())
            continue;
        auto entry = JsonValue::object();
        entry.appendMember("placementId", JsonValue::string(placement.placementId));
        entry.appendMember("geometryHash", JsonValue::string(controlGeometryHash(placement)));
        tokenPlacements.append(std::move(entry));
    }
    tokens.appendMember("placements", std::move(tokenPlacements));

    const bool dirtyAfter = state == State::Predicted ? dirtyBefore_ : controlProjectDirty(context);
    std::string uiNullReason;
    auto ui = controlUiSnapshot(context, uiNullReason);

    auto envelope = JsonValue::object();
    envelope.appendMember("applied", JsonValue::boolean(state == State::Committed));
    envelope.appendMember("noOp", JsonValue::boolean(noOp));
    envelope.appendMember("dryRun", JsonValue::boolean(state == State::Predicted));
    const bool listsChanges = state != State::HandedToJob && !noOp;
    envelope.appendMember("changes", listsChanges ? changes_ : JsonValue::array());
    envelope.appendMember("created", listsChanges ? created_ : JsonValue::array());
    envelope.appendMember("removed", listsChanges ? removed_ : JsonValue::array());
    envelope.appendMember("idMap", listsChanges ? idMap_ : JsonValue::array());
    envelope.appendMember("revisionDiff", std::move(diff));
    envelope.appendMember("tokens", std::move(tokens));
    envelope.appendMember("undo", std::move(undo));
    auto dirty = JsonValue::object();
    dirty.appendMember("before", JsonValue::boolean(dirtyBefore_));
    dirty.appendMember("after", JsonValue::boolean(dirtyAfter));
    envelope.appendMember("dirty", std::move(dirty));
    envelope.appendMember("ui", std::move(ui));
    envelope.appendMember("sideEffects", state == State::HandedToJob ? JsonValue::object() : sideEffects_);
    envelope.appendMember("warnings", warnings_);
    envelope.appendMember("job", state == State::HandedToJob ? std::move(jobRef) : JsonValue());
    if (!uiNullReason.empty()) {
        auto nullReasons = JsonValue::object();
        nullReasons.appendMember("ui", JsonValue::string(uiNullReason));
        envelope.appendMember("nullReasons", std::move(nullReasons));
    }
    return envelope;
}

JsonValue ControlWriteEnvelope::committed(ControlOpContext& context)
{
    return build(context, State::Committed, JsonValue());
}

JsonValue ControlWriteEnvelope::predicted(ControlOpContext& context)
{
    return build(context, State::Predicted, JsonValue());
}

JsonValue ControlWriteEnvelope::handedToJob(ControlOpContext& context, JsonValue jobRef)
{
    return build(context, State::HandedToJob, std::move(jobRef));
}

} // namespace OpenTune

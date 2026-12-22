// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "OpsSupport.h"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace OpenTune {

// ---- Checks before a write ------------------------------------------------------------------------

/** Which busy conditions a write checks: every condition, every one but modal_open for the method
    whose purpose is closing dialogs (ui.dismiss), or every condition except export/project flags held by
    cancellable control jobs during app.quit (Quit). */
enum class ControlBusyScope {
    Write,
    DialogDismiss,
    Quit
};

/**
 * The busy checks, made on the message thread immediately before a write applies its change: BUSY with
 * pointer_down, modal_open, import_in_progress, export_in_progress or
 * project_operation, in this order, as an error that changed nothing. export_in_progress also while the
 * processor's message-thread export state is busy (an export of the editor or of export.start), with or without
 * an editor.
 * nullopt when the write may go on: without an editor nothing else is busy (no user is working in a
 * window), and the editor's conditions count only when the bridge can tell. Reads, session.* and job.*
 * never call it: they never return BUSY because of the UI.
 */
std::optional<Error> controlCheckBusy(ControlOpContext& context, ControlBusyScope scope = ControlBusyScope::Write);

// ---- Pieces of a write result ----------------------------------------------------------------------

/** The project's unsaved-changes flag as the editor shows it (StandaloneUiControl::projectInfo()); false
    without an editor, which has no project session. */
bool controlProjectDirty(ControlOpContext& context);

/** A revert recipe. params must not carry consent members; requiresConsent says that the client adds
    them after the end user agreed. */
JsonValue controlRevertRecipe(std::string method, JsonValue params, bool requiresConsent = false);

/**
 * The generic UI snapshot: {workspace, pianoRollContentId, activeTrackId,
 * selectedPlacementIds, visibleTrackCount}. null with nullReason no_editor without an editor, or
 * unavailable when the bridge cannot report the view or the selection.
 */
JsonValue controlUiSnapshot(ControlOpContext& context, std::string& nullReason);

// ---- The write envelope ----------------------------------------------------------------------------

/**
 * Builds the result of one write, whatever the method. The operation creates it on the message thread
 * before its change, records the facts the change produced (the affected objects, the world components
 * it watched) together with the undo descriptor, side effects and warnings, and ends with exactly one of
 * committed(), predicted() or handedToJob(). revisionDiff and tokens come from the recorded facts: the
 * envelope never captures or compares the world revision vector on a write path.
 *
 * - committed(): applied. noOp when nothing was recorded (changes, created, removed, idMap or side
 *   effects), no fact differs and the write was not marked effective; the undo descriptor is then the one
 *   the method set, or {undoable: false, reason: no_op, revert: null} when it set none; a step of
 *   edit.undo that changes nothing keeps its own descriptor. A change that is neither undoable nor
 *   revertible gets the warning IRREVERSIBLE, unless its reason is not_persisted_state (view state) or
 *   no_op (the method itself changed nothing).
 * - predicted(): dryRun; revisionDiff empty, tokens from the recorded facts (their after side is the
 *   current state), dirty unchanged, undo null.
 * - handedToJob(): the work was handed to a job; the job's result carries the envelope of what it commits.
 *   changes, created, removed, idMap and sideEffects are empty in this state, so the method records only
 *   facts that do not differ. Debug builds assert that revisionDiff is empty.
 *
 * The result says what the server observed: tokens are read after the commit (the arrangement revision from
 * the arrangement's own revision, touched placements from the live arrangement), dirty after is the editor's
 * flag after the call, ui is the snapshot after the call.
 *
 * Threading: message thread; the instance may outlive one request (a job keeps it across its steps), so
 * every call takes the context of the current step.
 */
class ControlWriteEnvelope
{
public:
    /** Captures the dirty flag before the write. */
    explicit ControlWriteEnvelope(ControlOpContext& context);

    /** A changed entity: entity name, entityRef, label (string or null) and fields, a map of
        member name to {before, after, unit}. */
    void addChange(std::string entity, JsonValue ref, JsonValue label, JsonValue fields);
    /** An entity created or removed: {entity, ref, label}. */
    void addCreated(std::string entity, JsonValue ref, JsonValue label);
    void addRemoved(std::string entity, JsonValue ref, JsonValue label);
    /** An identity change {entity, relation, from[], to[]}. */
    void addIdMapEntry(JsonValue entry);
    /** A warning: code, an entityRef or null, an object or null. */
    void addWarning(std::string code, JsonValue subject = JsonValue(), JsonValue data = JsonValue());
    /** A side effect that happened; effect is an object with at least revert. */
    void addSideEffect(std::string name, JsonValue effect);

    /** The write had an effect that none of the records above describes (a project save wrote a file): the result is
        no no-op even when nothing else was recorded and none of the recorded facts differ. */
    void markEffective() noexcept { effective_ = true; }

    /** The arrangement revision the write started from; revisionDiff reports the pair when the revision
        after the write differs. Call before the change, with the revision read there. */
    void watchArrangement(std::string beforeRevision);
    /** The trackState version the write started from, as watchArrangement. */
    void watchTrackState(std::string beforeRevision);

    /** A content the write changed, or whose token it reports: the content's versions before and after
        the write, either side empty for a created or removed content. Equal sides report only the token.
        reportToken false leaves the token out of tokens.contents for a write that does not list it. */
    void contentChanged(std::optional<ControlContentVersions> before, std::optional<ControlContentVersions> after,
                        bool reportToken = true);
    /** A live placement whose geometry token is reported after the write. Call in the order the result lists
        them (live arrangement order); the envelope reads no placement from the arrangement itself. */
    void touchPlacement(const ControlPlacementRef& placement);

    /** The change is one entry of OpenTune's undo history. */
    void setUndoable(std::string undoId, std::string description, std::vector<std::string> innerActions);
    /** The change has no undo entry: an undo reason and a revert recipe (controlRevertRecipe), or null
        when no request of this instance can restore the state. */
    void setNotUndoable(std::string reason, JsonValue revert = JsonValue());

    /** The envelope of a committed write. */
    JsonValue committed(ControlOpContext& context);
    /** The envelope of a prediction (dryRun). */
    JsonValue predicted(ControlOpContext& context);
    /** The envelope of a call that handed its work to the job jobRef ({jobId, kind, state}). */
    JsonValue handedToJob(ControlOpContext& context, JsonValue jobRef);

private:
    enum class State {
        Committed,
        Predicted,
        HandedToJob
    };

    struct ContentFact
    {
        std::string contentId;
        std::optional<ControlContentVersions> before;
        std::optional<ControlContentVersions> after;
        bool reportToken = true;
    };

    JsonValue build(ControlOpContext& context, State state, JsonValue jobRef);

    struct PlacementToken
    {
        std::string placementId;
        std::string geometryHash;
    };

    std::optional<std::string> arrangementBefore_;
    std::optional<std::string> trackStateBefore_;
    std::vector<ContentFact> contentFacts_;
    std::vector<PlacementToken> placementTokens_;
    bool dirtyBefore_ = false;
    JsonValue changes_ = JsonValue::array();
    JsonValue created_ = JsonValue::array();
    JsonValue removed_ = JsonValue::array();
    JsonValue idMap_ = JsonValue::array();
    JsonValue warnings_ = JsonValue::array();
    JsonValue sideEffects_ = JsonValue::object();
    bool effective_ = false;
    JsonValue undo_;
    /** setUndoable() or setNotUndoable() was called. */
    bool undoSet_ = false;
    bool undoable_ = false;
    std::string undoReason_;
    bool revertNull_ = true;
};

} // namespace OpenTune

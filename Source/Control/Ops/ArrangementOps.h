// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "OpsRegistry.h"

namespace OpenTune {

/**
 * The clip methods of capability arrangement.v1, on the message thread, through OpenTune's arrangement, its
 * processor functions for clips and the undo actions of its arrangement view (Utils/PlacementActions.h).
 *
 * - arrangement.edit applies a list of ops to clips that exist when the call
 *   starts. The in-place ops follow the arrangement view: move (a drag, MultiMovePlacementAction), trim (an edge drag,
 *   TrimPlacementAction; the start edge computes the new clipIn through the content's time grid as the drag does),
 *   setGain (GainChangeAction) and setFade (FadeChangeAction). Every op is checked against a model of the arrangement
 *   first, so that a call that fails changes nothing; the ops then run in order as one undo entry of the product
 *   command (performPlacementEdit). UI and API use the same plans, commands and undo actions for
 *   move, trim, gain, fade, split, merge and delete. Retired placements and contents remain available while their actions
 *   are in history, so undo and redo restore the original identities. Delete needs confirm. With dryRun nothing changes
 *   and the result predicts the in-place changes; for split and merge it names the clips that would be replaced, not the
 *   new ones.
 * - arrangement.copy copies clips as pasting (mode window,
 *   OpenTuneAudioProcessor::copyContentRange()) and duplicating (mode full, cloneContent()) do: every copy gets a new
 *   content and keeps the gain and fades of its source. No undo entry, as in the UI (ui_parity); the revert recipe
 *   deletes the copies with arrangement.edit and needs the end user's consent.
 *
 * Both methods check the handles (NOT_FOUND), the busy state, the expected
 * arrangement revision (REVISION_CONFLICT(arrangement_changed)), then their own validation. The product commands
 * themselves show the track a clip is moved or copied to (TRACK_AUTO_REVEALED reports the tracks they revealed).
 * After a change the project is
 * marked as changed and the editor redraws the arrangement (StandaloneUiControl::onStructureChanged()).
 */
void registerArrangementOps(ControlMethodTable& table);

} // namespace OpenTune

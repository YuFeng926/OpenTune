// SPDX-License-Identifier: AGPL-3.0-or-later
import { z, obj, opaque, revision, sec, bool, key, tuneKey, tuningParams, contentRange, outputRange, tool } from './common.js';
const select = z.union([
  obj({ indices: z.array(z.number().int()) }),
  obj({ range: contentRange }), obj({ all: z.literal(true) }),
]);
const noteOp = z.discriminatedUnion('op', [
  obj({ op: z.literal('setTargetPitch'), select, targetMidi: z.number() }),
  obj({ op: z.literal('shiftCents'), select, deltaCents: z.number() }),
  obj({ op: z.literal('snapToScale'), select, key: tuneKey }),
  obj({ op: z.literal('setParams'), select, ...tuningParams, pitchDriftScale: z.number().optional() }),
]);
export const contentTools = [
  tool('content.setKey', 'edit.v1', obj({ contentId: opaque, key, expectedKeyRevision: revision.optional() }),
    'Set content key/scale after reading current content. Returns the owner’s dirty, history and revert semantics.'),
  tool('content.autoTune', 'edit.v1', obj({
    contentId: opaque, mode: z.enum(['regenerate', 'snapNotes', 'notesOnly']), expectedRevision: revision,
    ranges: z.array(contentRange).optional(),
    key: tuneKey.optional(), expectedKeyRevision: revision.optional(),
    params: obj({ ...tuningParams, noteSplitCents: z.number().optional() }).optional(), dryRun: bool,
  }),
  'Auto-tune existing analyzed content using a current expectedRevision. Ranges use content seconds. clipKey requires expectedKeyRevision. params gives retuneSpeed/vibratoDepth/vibratoRateHz, plus noteSplitCents for regenerate and notesOnly (snapNotes takes no noteSplitCents). dryRun previews the same owner operation.'),
  tool('content.editNotes', 'edit.v1', obj({ contentId: opaque, expectedRevision: revision,
    expectedKeyRevision: revision.optional(), ops: z.array(noteOp), dryRun: bool,
  }),
  'Edit target pitch, cents, scale snap or tuning parameters of existing notes. Read notes/revision first; indices refer to that revision. Ranges use content seconds. snapToScale snaps the selected notes to its key alone; give it correction parameters with a setParams op on the same selection in the same ops list. dryRun previews; commit uses the same revision.'),
  tool('content.setPitchShift', 'edit.v1', obj({ contentId: opaque,
    pitchShift: obj({ semitones: z.number().int(), cents: z.number().int() }),
  }), 'Set whole-content pitch shift. This API takes no expectedRevision; returns actual changes and undo state.'),
  tool('content.shiftTiming', 'timing.v1', obj({ contentId: opaque, expectedGridRevision: revision,
    range: z.union([contentRange, outputRange]), deltaSec: z.number(), dryRun: bool,
  }), 'Shift an existing seeded time grid by deltaSec within a content- or output-clock range. Read grid revision first. dryRun previews; result reports clamping.'),
  tool('content.editTimeGrid', 'timing.v1', obj({ contentId: opaque, op: z.enum(['seed', 'moveHandles']),
    expectedGridRevision: revision.optional(), moves: z.array(obj({ handleId: opaque, outputSec: sec })).optional(), dryRun: bool,
  }),
  'Seed a time grid as a job, or move existing handles to absolute output seconds. Read handles and grid revision first. Only moveHandles accepts dryRun.'),
  ...['undo', 'redo'].map(action => tool(`edit.${action}`, 'history.v1', obj({ expectedUndoId: opaque.optional(), force: bool }),
  `${action === 'undo' ? 'Undo' : 'Redo'} through the product owner. Read edit_get_history first and pass expectedUndoId. force explicitly bypasses the identity check.`)),
];

// SPDX-License-Identifier: AGPL-3.0-or-later
import { z, obj, opaque, revision, track, sec, bool, tool } from './common.js';
const placement = { placementId: opaque };
const op = z.discriminatedUnion('op', [
  obj({ op: z.literal('move'), ...placement, toTrackId: track.optional(), startTimelineSec: sec.optional() }),
  obj({ op: z.literal('trim'), ...placement, edge: z.enum(['start', 'end']), toTimelineSec: sec }),
  obj({ op: z.literal('setGain'), ...placement, gainDb: z.number().optional(), gainLinear: z.number().optional() }),
  obj({ op: z.literal('setFade'), ...placement, fadeInSec: sec.optional(), fadeOutSec: sec.optional() }),
  obj({ op: z.literal('split'), ...placement, atTimelineSec: sec }),
  obj({ op: z.literal('merge'), leadingPlacementId: opaque, trailingPlacementId: opaque }),
  obj({ op: z.literal('delete'), placementIds: z.array(opaque) }),
]);
export const arrangementTools = [
  tool('transport.control', 'transport.v1', obj({
    action: z.enum(['play', 'pause', 'stop', 'seek', 'playFromLastStart', 'pauseAtLastStart']), positionTimelineSec: sec.optional(),
  }),
  'Control playback through the editor. seek requires an absolute timeline position; other actions take no position.', { destructive: false }),
  tool('transport.setTempo', 'transport.v1', obj({ bpm: z.number().optional(),
    timeSignature: obj({ numerator: z.number().int(), denominator: z.union([z.literal(1), z.literal(2), z.literal(4), z.literal(8), z.literal(16), z.literal(32), z.literal(64)]) }).optional(),
  }), 'Set project BPM and/or time signature through the editor; returns owner changes and revert information.'),
  tool('transport.setLoop', 'transport.v1', obj({ enabled: z.boolean() }), 'Set loop enabled state through the editor.', { destructive: false, idempotent: true }),
  tool('arrangement.edit', 'arrangement.v1', obj({ expectedArrangementRevision: revision, ops: z.array(op), dryRun: bool, confirm: bool }),
  'Edit placements using current arrangement revision. Positions use absolute timeline seconds. Fade fields are durations. split/merge/delete must be the sole op. Only delete accepts confirm, and committing delete requires confirm true. dryRun previews the owner operation.'),
  tool('arrangement.copy', 'arrangement.v1', obj({ sources: z.array(obj(placement)),
    mode: z.enum(['window', 'full']), toTrackId: track, startTimelineSec: sec, expectedArrangementRevision: revision,
  }), 'Copy placement windows or full contents to a track at an absolute timeline start. Read current arrangement revision first.', { destructive: false }),
  tool('track.set', 'tracks.v1', obj({ tracks: z.array(obj({ trackId: track, muted: bool, solo: bool,
    volumeDb: z.number().optional(), volumeLinear: z.number().optional(), colour: z.string().optional(),
  })) }),
  'Set mute, solo, volume and/or colour on existing tracks. Read track IDs first. This API takes no revision parameter.'),
  tool('track.add', 'tracks.v1', obj({ count: z.number().int().optional() }), 'Add tracks through the editor; count defaults to 1.', { destructive: false }),
  tool('track.duplicate', 'tracks.v1', obj({ trackId: track, mode: z.enum(['clone', 'share']).optional() }),
    'Duplicate a track. clone (default) copies content; share reuses content.', { destructive: false }),
  tool('track.delete', 'tracks.v1', obj({ trackId: track, expectedArrangementRevision: revision, confirm: bool }),
    'Delete a track and its placements with current arrangement revision and explicit confirm. Inspect the returned undo/revert semantics.'),
];

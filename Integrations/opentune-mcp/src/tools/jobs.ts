// SPDX-License-Identifier: AGPL-3.0-or-later
import { z, obj, opaque, track, sec, bool, filePath, tool } from './common.js';
const jobId = opaque;
export const jobTools = [
  tool('job.get', 'jobs.v1', obj({ jobId }),
    'Read one task snapshot at once. Check job.state: succeeded, failed or cancelled is terminal; read again while the task runs. Each call reads the current state without waiting, so the caller decides when to read next.', { read: true }),
  tool('job.cancel', 'jobs.v1', obj({ jobId }), 'Request cancellation of a cancellable task. cancelRequested is acknowledgement; read job_get for its final state. Saves are non-cancellable.', { idempotent: true }),
  tool('import.start', 'import.v1', obj({ items: z.array(obj({ path: filePath })),
    layout: z.enum(['single', 'sequential', 'separateTracks']), trackId: track.optional(), newTrack: bool,
    startTimelineSec: sec.optional(), generateNotes: bool, focus: bool,
    idempotencyKey: z.string().optional(),
  }),
  'Start a local audio import job at absolute timeline seconds. Read session_info limits first. Defaults: newTrack false, generateNotes false, focus true. Optional idempotencyKey follows API retention rules.', { destructive: false, open: true }),
  tool('export.start', 'export.v1', obj({ kind: z.enum(['clip', 'track', 'master']),
    target: z.union([obj({ placementId: opaque }), obj({ trackId: track })]).optional(),
    path: filePath, ifExists: z.enum(['error', 'rename', 'overwrite']).optional(), allowDry: bool,
  }),
  'Export WAV to an absolute local path as a job. ifExists defaults to error; allowDry defaults to false. Inspect the final job state and result before using the file.', { open: true }),
];

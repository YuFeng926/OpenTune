// SPDX-License-Identifier: AGPL-3.0-or-later
import { z } from 'zod';
export { z };
export const obj = z.strictObject;
export const opaque = z.string().describe('Opaque value from OpenTune; pass unchanged.');
export const revision = opaque;
export const sec = z.number().describe('Absolute seconds in the field’s named clock; preserve the API value.');
export const track = z.number().int();
export const bool = z.boolean().optional();
export const filePath = z.string().describe('Absolute local path on the OpenTune machine.');
export const contentRange = obj({ startContentSec: sec, endContentSec: sec });
export const timelineRange = obj({ startTimelineSec: sec, endTimelineSec: sec });
export const outputRange = obj({ startOutputSec: sec, endOutputSec: sec });
export const key = obj({ root: z.number().int(), scale: z.enum([
  'major', 'minor', 'chromatic', 'harmonicMinor', 'dorian', 'mixolydian', 'pentatonicMajor', 'pentatonicMinor',
]) });
export const tuneKey = z.union([key, z.literal('clipKey')]);
export const tuningParams = {
  retuneSpeed: z.number().optional(), vibratoDepth: z.number().optional(),
  vibratoRateHz: z.number().optional(),
};

export interface ToolDefinition {
  name: string; method: string; capability: string; description: string;
  schema: z.ZodObject;
  annotations: { readOnlyHint: boolean; destructiveHint: boolean; idempotentHint: boolean; openWorldHint: boolean };
}
export function tool(method: string, capability: string, schema: z.ZodObject, description: string,
  hints: { read?: boolean; destructive?: boolean; idempotent?: boolean; open?: boolean } = {}): ToolDefinition {
  return {
    name: method.replaceAll('.', '_').replace(/[A-Z]/g, c => `_${c.toLowerCase()}`), method, capability,
    description: `${description} OTCP: ${method}.`,
    schema: schema.safeExtend({ instanceId: opaque.describe('Target instanceId from instances_list.') }),
    annotations: {
      readOnlyHint: hints.read ?? false, destructiveHint: hints.destructive ?? !hints.read,
      idempotentHint: hints.idempotent ?? hints.read ?? false, openWorldHint: hints.open ?? false,
    },
  };
}

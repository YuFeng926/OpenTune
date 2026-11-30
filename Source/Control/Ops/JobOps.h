// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

namespace OpenTune {

class ControlMethodTable;

/** Registers job.get and job.cancel (capability jobs.v1). Both are ordinary methods on the message thread:
    job.get returns the snapshot of a job at once, job.cancel requests cancellation and returns the snapshot
    of its state at once. Neither waits for the job. */
void registerJobOps(ControlMethodTable& table);

} // namespace OpenTune

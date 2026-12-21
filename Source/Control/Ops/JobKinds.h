// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include <cstddef>

namespace OpenTune {

class ControlJobs;

/** The job kinds of the control API: every job kind is registered here once, with its protocol name,
    cancellability and busy semantics; the rest of the API reads this registry instead of naming kinds. */
enum class JobKind : std::size_t
{
    Import = 0,
    Export,
    ProjectSave,
    ProjectCopy,
    ProjectOpen,
    PrefsApply,
    TimeGridSeed,
    Count
};

/** The group of a job kind for the BUSY reasons of app.quit; the order is the priority order of the
    reasons when several jobs are active (import_in_progress, export_in_progress, project_operation,
    job_in_progress). */
enum class JobBusyGroup
{
    Import,
    Export,
    Project,
    Other
};

/** A shared editor busy condition that a cancellable active control job of a kind releases during
    app.quit and its preflight. */
enum class JobBusyBypass
{
    None,
    Export,
    ProjectOperation
};

struct JobKindDefinition
{
    JobKind kind;
    const char* protocolName;
    bool cancellable;
    JobBusyGroup busyGroup;
    JobBusyBypass busyBypass;
};

inline constexpr std::size_t kJobKindCount = static_cast<std::size_t>(JobKind::Count);

/** The registered definition of a job kind (a static table; no allocation). */
const JobKindDefinition& jobKindDefinition(JobKind kind);

/** The BUSY reason of an active non-cancellable job of the group. */
const char* jobBusyReason(JobBusyGroup group);

/** The BUSY reason of the registry's active non-cancellable jobs in priority order, or nullptr when
    there is none. Message thread. */
const char* controlQuitBusyReason(const ControlJobs* jobs);

/** True when a cancellable active job releases the shared busy condition; false without a registry. */
bool controlJobReleasesBusy(const ControlJobs* jobs, JobBusyBypass bypass);

} // namespace OpenTune

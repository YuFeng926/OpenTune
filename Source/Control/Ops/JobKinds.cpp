// SPDX-License-Identifier: AGPL-3.0-or-later
#include "JobKinds.h"

#include "Control/ControlJobs.h"

#include <array>

namespace OpenTune {

namespace {

// The registration table, indexed by JobKind. Adding a kind adds one enumerator to JobKinds.h and one row
// here; the quit priority and the shared busy bypasses of its group come from the row as well.
// clang-format off
constexpr std::array<JobKindDefinition, kJobKindCount> kJobKinds = {{
    {JobKind::Import,       "import",       true,  JobBusyGroup::Import,  JobBusyBypass::None},
    {JobKind::Export,       "export",       true,  JobBusyGroup::Export,  JobBusyBypass::Export},
    {JobKind::ProjectSave,  "projectSave",  false, JobBusyGroup::Project, JobBusyBypass::None},
    {JobKind::ProjectCopy,  "projectCopy",  false, JobBusyGroup::Project, JobBusyBypass::None},
    {JobKind::ProjectOpen,  "projectOpen",  true,  JobBusyGroup::Project, JobBusyBypass::ProjectOperation},
    {JobKind::PrefsApply,   "prefsApply",   false, JobBusyGroup::Other,   JobBusyBypass::None},
    {JobKind::TimeGridSeed, "timeGridSeed", true,  JobBusyGroup::Other,   JobBusyBypass::None},
}};
// clang-format on

constexpr JobBusyGroup kBusyGroupOrder[] = {JobBusyGroup::Import, JobBusyGroup::Export, JobBusyGroup::Project,
                                            JobBusyGroup::Other};

std::size_t indexOf(JobKind kind)
{
    return static_cast<std::size_t>(kind);
}

} // namespace

const JobKindDefinition& jobKindDefinition(JobKind kind)
{
    return kJobKinds[indexOf(kind)];
}

const char* jobBusyReason(JobBusyGroup group)
{
    switch (group) {
        case JobBusyGroup::Import:
            return "import_in_progress";
        case JobBusyGroup::Export:
            return "export_in_progress";
        case JobBusyGroup::Project:
            return "project_operation";
        case JobBusyGroup::Other:
            break;
    }
    return "job_in_progress";
}

const char* controlQuitBusyReason(const ControlJobs* jobs)
{
    if (jobs == nullptr)
        return nullptr;
    for (const auto group : kBusyGroupOrder)
        for (const auto& definition : kJobKinds)
            if (definition.busyGroup == group && jobs->hasNonCancellableActiveKind(definition.protocolName))
                return jobBusyReason(group);
    return nullptr;
}

bool controlJobReleasesBusy(const ControlJobs* jobs, JobBusyBypass bypass)
{
    if (jobs == nullptr || bypass == JobBusyBypass::None)
        return false;
    for (const auto& definition : kJobKinds)
        if (definition.busyBypass == bypass && jobs->hasCancellableActiveKind(definition.protocolName))
            return true;
    return false;
}

} // namespace OpenTune

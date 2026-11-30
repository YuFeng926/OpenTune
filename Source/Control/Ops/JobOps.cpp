// SPDX-License-Identifier: AGPL-3.0-or-later
#include "JobOps.h"

#include "OpsSupport.h"

#include "Control/ControlJobs.h"

namespace OpenTune {

namespace {

/** A jobId has the form j:<8 lowercase hex>:<seq without leading zero>. */
bool isJobId(const std::string& text)
{
    if (text.size() < 12 || text.compare(0, 2, "j:") != 0 || text[10] != ':')
        return false;
    for (std::size_t i = 2; i < 10; ++i)
        if (!((text[i] >= '0' && text[i] <= '9') || (text[i] >= 'a' && text[i] <= 'f')))
            return false;
    if (text[11] == '0')
        return false;
    for (std::size_t i = 11; i < text.size(); ++i)
        if (text[i] < '0' || text[i] > '9')
            return false;
    return true;
}

bool readJobId(ControlParamReader& reader, std::string& out)
{
    const JsonValue* value = reader.member("jobId");
    if (value == nullptr)
        return reader.fail("jobId is required");
    if (!value->isString() || !isJobId(value->text()))
        return reader.fail("jobId does not have the form of a job id");
    out = value->text();
    return true;
}

Error jobNotFound()
{
    return controlOpError("NOT_FOUND", "job_not_found", "no job with this id is retained by this instance");
}

Error shuttingDown()
{
    return controlOpError("SHUTTING_DOWN", "", "the control API is stopping");
}

// ---- job.get --------------------------------------------------------------------------------------

struct JobGetParams
{
    std::string jobId;
};

bool parseJobGet(const JsonValue& params, JobGetParams& out, std::string& why)
{
    // Any other member, waitMs included, is invalid: the snapshot is returned at once, and the client
    // decides when to read it again.
    ControlParamReader reader(params);
    if (!reader.onlyMembers({"jobId"}) || !readJobId(reader, out.jobId)) {
        why = reader.why();
        return false;
    }
    return true;
}

Result<JsonValue> runJobGet(ControlOpContext& context, const JobGetParams& params)
{
    auto* jobs = context.jobs();
    if (jobs == nullptr)
        return controlOpError("INTERNAL", "", "the jobs registry is not available");
    JsonValue job;
    const auto lookup = jobs->get(params.jobId, job);
    if (lookup == ControlJobs::Lookup::Stopped)
        return shuttingDown();
    if (lookup == ControlJobs::Lookup::NotFound)
        return jobNotFound();
    auto result = JsonValue::object();
    result.appendMember("job", std::move(job));
    return result;
}

// ---- job.cancel -----------------------------------------------------------------------------------

struct JobCancelParams
{
    std::string jobId;
};

bool parseJobCancel(const JsonValue& params, JobCancelParams& out, std::string& why)
{
    ControlParamReader reader(params);
    if (!reader.onlyMembers({"jobId"}) || !readJobId(reader, out.jobId)) {
        why = reader.why();
        return false;
    }
    return true;
}

Result<JsonValue> runJobCancel(ControlOpContext& context, const JobCancelParams& params)
{
    auto* jobs = context.jobs();
    if (jobs == nullptr)
        return controlOpError("INTERNAL", "", "the jobs registry is not available");
    JsonValue job;
    bool requested = false;
    switch (jobs->cancel(params.jobId, job)) {
        case ControlJobs::Cancel::NotFound:
            return jobNotFound();
        case ControlJobs::Cancel::Stopped:
            return shuttingDown();
        case ControlJobs::Cancel::NotCancellable:
            return controlOpError("UNSUPPORTED", "job_not_cancellable",
                                  "the job cannot be cancelled now; it continues unchanged");
        case ControlJobs::Cancel::Terminal:
            break;
        case ControlJobs::Cancel::Requested:
        case ControlJobs::Cancel::AlreadyRequested:
            requested = true;
            break;
    }
    auto result = JsonValue::object();
    result.appendMember("cancelRequested", JsonValue::boolean(requested));
    result.appendMember("job", std::move(job));
    return result;
}

} // namespace

void registerJobOps(ControlMethodTable& table)
{
    table.add(controlReadMethod<JobGetParams>("job.get", parseJobGet, runJobGet));
    table.add(controlWriteMethod<JobCancelParams>("job.cancel", parseJobCancel, runJobCancel));
}

} // namespace OpenTune

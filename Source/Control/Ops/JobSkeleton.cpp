// SPDX-License-Identifier: AGPL-3.0-or-later
#include "JobSkeleton.h"

#include "JobKinds.h"

#include <string>

namespace OpenTune {

namespace {

struct IdempotentMatch
{
    std::string jobId;
    std::optional<Error> error;
};

IdempotentMatch findIdempotentJob(const ControlJobs& jobs, const JobKindDefinition& kind,
                                  const ControlJobIdempotencyPolicy& policy)
{
    IdempotentMatch match;
    switch (policy.mode) {
        case ControlJobIdempotency::RetainedKey: {
            std::string existingDigest;
            const auto existing = jobs.findByKey(kind.protocolName, policy.key, existingDigest);
            if (existing.empty())
                return match;
            if (existingDigest != policy.digest) {
                match.error = controlOpError("INVALID_ARGUMENT", "idempotency_key_reused",
                                             "the idempotencyKey names a retained import job with other params");
                return match;
            }
            match.jobId = existing;
            return match;
        }
        case ControlJobIdempotency::ActiveDigest:
            match.jobId = jobs.findActiveByDigest(kind.protocolName, policy.digest);
            return match;
        case ControlJobIdempotency::None:
            break;
    }
    return match;
}

Error startRefusalError(const std::string& refusal)
{
    return refusal == "job_limit" ? controlOpError("BUSY", "job_limit", "every retained job is still active")
                                  : controlOpError("SHUTTING_DOWN", "", "the control API is stopping");
}

JsonValue handedToJobResult(ControlOpContext& context, const ControlJobs& jobs, const std::string& jobId,
                            ControlJobTask* task, const JsonValue& extraFields)
{
    ControlWriteEnvelope envelope(context);
    if (task != nullptr)
        task->recordHandedFacts(context, envelope);
    auto result = envelope.handedToJob(context, jobs.jobRef(jobId));
    if (extraFields.isObject())
        for (std::size_t i = 0; i < extraFields.size(); ++i)
            result.appendMember(extraFields.keyAt(i), extraFields.at(i));
    return result;
}

} // namespace

Result<JsonValue> controlStartJob(ControlOpContext& context, ControlJobStart start)
{
    auto* jobs = context.jobs();
    if (jobs == nullptr)
        return controlOpError("INTERNAL", "", "the jobs registry is not available");

    const auto& kind = jobKindDefinition(start.kind);
    const auto idempotent = findIdempotentJob(*jobs, kind, start.idempotency);
    if (idempotent.error)
        return *idempotent.error;
    if (!idempotent.jobId.empty())
        return handedToJobResult(context, *jobs, idempotent.jobId, nullptr, start.handedFields);

    auto prepared = start.prepare(context);
    if (!prepared.ok())
        return prepared.error();
    auto task = std::move(prepared).value();

    std::string key;
    std::string digest;
    if (start.idempotency.mode == ControlJobIdempotency::RetainedKey) {
        key = start.idempotency.key;
        digest = start.idempotency.digest;
    } else if (start.idempotency.mode == ControlJobIdempotency::ActiveDigest) {
        digest = start.idempotency.digest;
    }
    const auto started = jobs->start(
        kind.protocolName, kind.cancellable,
        [task](ControlJobStep& step) {
            ControlJobRun run(step);
            task->step(run);
        },
        key, digest);
    if (started.jobId.empty())
        return startRefusalError(started.refusal);

    task->begin();
    return handedToJobResult(context, *jobs, started.jobId, task.get(), start.handedFields);
}

} // namespace OpenTune

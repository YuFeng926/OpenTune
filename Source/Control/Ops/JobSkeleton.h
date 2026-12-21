// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "JobKinds.h"
#include "OpsRegistry.h"
#include "WriteEnvelope.h"

#include "Control/ControlJobs.h"

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace OpenTune {

/**
 * The result of a job that ended through ControlJobRun: the write envelope of what it committed first, then
 * the job's own fields in the order they were appended. A result without an envelope (or any field) encodes
 * as null, which is what a job that committed nothing reports.
 */
class ControlJobResult
{
public:
    ControlJobResult() = default;
    /** A result that starts with the committed write envelope. */
    explicit ControlJobResult(JsonValue envelope) : envelope_(std::move(envelope)) {}

    /** Appends a job-specific field after the envelope's fields. */
    ControlJobResult& append(std::string name, JsonValue value)
    {
        fields_.emplace_back(std::move(name), std::move(value));
        return *this;
    }

    /** Encodes the result: the envelope's members first, the job's fields after; null when empty. */
    JsonValue encode() &&
    {
        if (envelope_.isObject()) {
            for (auto& field : fields_)
                envelope_.appendMember(std::move(field.first), std::move(field.second));
            return std::move(envelope_);
        }
        if (fields_.empty())
            return JsonValue();
        auto object = JsonValue::object();
        for (auto& field : fields_)
            object.appendMember(std::move(field.first), std::move(field.second));
        return object;
    }

private:
    JsonValue envelope_;
    std::vector<std::pair<std::string, JsonValue>> fields_;
};

/**
 * The terminal channel of one job step: wraps the registry's ControlJobStep and is the only way a step ends
 * its job, with succeed(), fail() (which may carry the work committed before the failure) or cancel() with
 * the partial result and whether anything was committed. Message thread, valid only during the step.
 */
class ControlJobRun
{
public:
    explicit ControlJobRun(ControlJobStep& step) : step_(step) {}

    bool cancelRequested() const { return step_.cancelRequested(); }
    bool endCancellability() { return step_.endCancellability(); }
    void setProgress(std::optional<double> fraction, const char* phase, std::optional<int> itemsDone,
                     std::optional<int> itemsTotal)
    {
        step_.setProgress(fraction, phase, itemsDone, itemsTotal);
    }
    std::function<void()> wakeCallback() const { return step_.wakeCallback(); }

    void succeed(ControlJobResult result) { step_.succeed(std::move(result).encode()); }
    void fail(ControlJobError error, ControlJobResult result = {})
    {
        step_.fail(std::move(error), std::move(result).encode());
    }
    void cancel(ControlJobResult result = {}, bool changedState = false)
    {
        step_.cancel(std::move(result).encode(), changedState);
    }

private:
    ControlJobStep& step_;
};

/** The work of a job started through the skeleton. Every call is message thread only. */
class ControlJobTask
{
public:
    virtual ~ControlJobTask() = default;
    /** Runs once, after the registry accepted the job (never when start was refused). */
    virtual void begin() {}
    /** Records into the handedToJob envelope the token facts of the start result (Seed reports the
        content's versions); the envelope is fresh otherwise. */
    virtual void recordHandedFacts(ControlOpContext&, ControlWriteEnvelope&) {}
    /** Runs for each wake of the job until it ends through the terminal channel. */
    virtual void step(ControlJobRun& run) = 0;
};

/** How a repeated request meets a job started earlier. */
enum class ControlJobIdempotency
{
    None,
    /** The retained job (active or terminal) of the kind with the same key: findByKey(). A different params
        digest with the same key is INVALID_ARGUMENT(idempotency_key_reused). An empty key never matches. */
    RetainedKey,
    /** The active (not terminal) job of the kind with the same params digest: findActiveByDigest(). An empty
        digest never matches. */
    ActiveDigest
};

/** The idempotency policy of one start entry: the two policies the jobs use, or none. */
struct ControlJobIdempotencyPolicy
{
    ControlJobIdempotency mode = ControlJobIdempotency::None;
    std::string key;
    std::string digest;
};

/** One job to start through the skeleton's single entry. */
struct ControlJobStart
{
    JobKind kind = JobKind::Import;
    ControlJobIdempotencyPolicy idempotency;
    /** Members appended, in order, after the envelope in the handedToJob result (Seed's clamped fields); an
        idempotency hit returns the same shape. */
    JsonValue handedFields;
    /** The method's checks and product precheck/construction, on the message thread after the idempotency
        lookup and before the job is registered. Its error is the method's error. */
    std::function<Result<std::shared_ptr<ControlJobTask>>(ControlOpContext&)> prepare;
};

/**
 * Starts a control job. This is the single start entry: it checks the registry, answers an idempotent repeat
 * with the job retained or active (before prepare's checks), runs prepare, registers the job with
 * ControlJobs::start using the kind's registered protocol name and cancellability, calls begin() and returns
 * the handedToJob envelope with the extra handed fields. The refusal errors (job_limit, stopping) and the
 * missing registry error are encoded here once.
 */
Result<JsonValue> controlStartJob(ControlOpContext& context, ControlJobStart start);

} // namespace OpenTune

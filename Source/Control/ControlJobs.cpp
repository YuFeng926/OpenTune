// SPDX-License-Identifier: AGPL-3.0-or-later
#include "ControlJobs.h"

#include <juce_events/juce_events.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <limits>
#include <utility>

namespace OpenTune {

namespace {

using SteadyClock = std::chrono::steady_clock;

constexpr const char* kQueued = "queued";
constexpr const char* kRunning = "running";
constexpr const char* kSucceeded = "succeeded";
constexpr const char* kFailed = "failed";
constexpr const char* kCancelled = "cancelled";

/** Printable ASCII, at most kControlMaxDetailBytes (errorData.detail). */
std::string printableDetail(const std::string& text)
{
    std::string out;
    for (const char c : text)
        if (c >= 0x20 && c <= 0x7e && out.size() < kControlMaxDetailBytes)
            out.push_back(c);
    return out;
}

/** A fraction in [0, 1] with four decimals, written independently of the C locale. */
JsonValue fractionJson(double value)
{
    const auto scaled = static_cast<long long>(std::llround(std::clamp(value, 0.0, 1.0) * 10000.0));
    if (scaled >= 10000)
        return JsonValue::integer(1);
    if (scaled <= 0)
        return JsonValue::integer(0);
    std::string digits = std::to_string(scaled);
    digits.insert(0, 4 - digits.size(), '0');
    while (digits.back() == '0')
        digits.pop_back();
    return JsonValue::number("0." + digits, static_cast<double>(scaled) / 10000.0);
}

/** The sequence number of a job id of the form j:<8 lowercase hex>:<seq>, or 0. */
std::uint64_t sequenceOf(const std::string& jobId)
{
    if (jobId.size() < 12 || jobId.compare(0, 2, "j:") != 0 || jobId[10] != ':')
        return 0;
    std::uint64_t seq = 0;
    for (std::size_t i = 11; i < jobId.size(); ++i) {
        const char c = jobId[i];
        if (c < '0' || c > '9' || (i == 11 && c == '0'))
            return 0;
        const auto digit = static_cast<std::uint64_t>(c - '0');
        if (seq > (std::numeric_limits<std::uint64_t>::max() - digit) / 10)
            return 0;
        seq = seq * 10 + digit;
    }
    return seq;
}

bool isTerminalState(const std::string& state)
{
    return state == kSucceeded || state == kFailed || state == kCancelled;
}

} // namespace

JsonValue controlErrorObjectJson(const ControlJobError& error)
{
    auto data = JsonValue::object();
    data.appendMember("kind", JsonValue::string(error.kind));
    if (!error.reason.empty())
        data.appendMember("reason", JsonValue::string(error.reason));
    data.appendMember("retryable", JsonValue::boolean(controlErrorRetryable(error.kind, error.reason)));
    data.appendMember("detail", JsonValue::string(printableDetail(error.detail)));
    data.appendMember("executed", JsonValue::boolean(error.executed));
    auto object = JsonValue::object();
    object.appendMember("code", JsonValue::integer(controlErrorCode(error.kind, error.reason)));
    object.appendMember("message", JsonValue::string(error.kind));
    object.appendMember("data", std::move(data));
    return object;
}

/** One job. Every member is owned by the message thread; work is called and released there too. */
struct ControlJobs::Job
{
    std::uint64_t seq = 0;
    std::string jobId;
    std::string kind;
    std::string state = kQueued;
    /** Created cancellable and not yet past its point of no return. */
    bool cancellable = false;
    bool cancelRequested = false;
    std::int64_t createdAtMs = 0;
    std::int64_t updatedAtMs = 0;
    std::int64_t finishedAtMs = -1;
    /** Monotonic time of the end, for retention. */
    std::int64_t finishedSteadyMs = 0;
    std::optional<double> fraction;
    std::string phase;
    std::optional<int> itemsDone;
    std::optional<int> itemsTotal;
    JsonValue result;
    std::optional<ControlJobError> error;
    std::string idempotencyKey;
    std::string paramsDigest;
    std::shared_ptr<ControlJobWork> work;

    bool terminal() const { return isTerminalState(state); }
};

/** The wake entry of the registry, shared with the callbacks other threads retain. */
struct ControlJobs::WakeState : std::enable_shared_from_this<WakeState>
{
    explicit WakeState(ControlJobs& jobsIn, ControlMessageThread::Handle messageThreadIn)
        : owner(&jobsIn), messageThread(std::move(messageThreadIn))
    {}

    void requestWake()
    {
        if (juce::MessageManager::existsAndIsCurrentThread()) {
            if (owner != nullptr)
                owner->wakeOnOwner();
            return;
        }
        if (wakeQueued.exchange(true))
            return;

        const std::weak_ptr<WakeState> weak = shared_from_this();
        const auto clearQueued = [weak] {
            if (const auto state = weak.lock())
                state->wakeQueued = false;
        };
        messageThread.post([weak] {
            if (const auto state = weak.lock()) {
                state->wakeQueued = false;
                if (state->owner != nullptr)
                    state->owner->wakeOnOwner();
            }
        }, clearQueued);
    }

    ControlJobs* owner;
    ControlMessageThread::Handle messageThread;
    std::atomic<bool> wakeQueued{false};
};

// ---- ControlJobStep -----------------------------------------------------------------------------

bool ControlJobStep::cancelRequested() const
{
    jassert(juce::MessageManager::existsAndIsCurrentThread());
    const auto it = jobs_.jobs_.find(seq_);
    return it != jobs_.jobs_.end() && it->second->cancelRequested;
}

bool ControlJobStep::endCancellability()
{
    jassert(juce::MessageManager::existsAndIsCurrentThread());
    const auto it = jobs_.jobs_.find(seq_);
    if (it == jobs_.jobs_.end() || it->second->cancelRequested)
        return false;
    it->second->cancellable = false;
    it->second->updatedAtMs = jobs_.now();
    return true;
}

void ControlJobStep::setProgress(std::optional<double> fraction, const char* phase, std::optional<int> itemsDone,
                                 std::optional<int> itemsTotal)
{
    jassert(juce::MessageManager::existsAndIsCurrentThread());
    const auto it = jobs_.jobs_.find(seq_);
    if (it == jobs_.jobs_.end() || it->second->terminal())
        return;
    auto& job = *it->second;
    job.fraction = fraction;
    job.phase = phase != nullptr ? phase : "";
    job.itemsDone = itemsDone;
    job.itemsTotal = itemsTotal;
    job.updatedAtMs = jobs_.now();
}

void ControlJobStep::succeed(JsonValue result)
{
    jassert(juce::MessageManager::existsAndIsCurrentThread());
    const auto it = jobs_.jobs_.find(seq_);
    if (finished_ || it == jobs_.jobs_.end())
        return;
    jobs_.finish(*it->second, kSucceeded, std::nullopt,
                 result.isObject() ? std::move(result) : JsonValue::object());
    finished_ = true;
}

void ControlJobStep::fail(ControlJobError error, JsonValue result)
{
    jassert(juce::MessageManager::existsAndIsCurrentThread());
    const auto it = jobs_.jobs_.find(seq_);
    if (finished_ || it == jobs_.jobs_.end())
        return;
    jobs_.finish(*it->second, kFailed, std::move(error), std::move(result));
    finished_ = true;
}

void ControlJobStep::cancel(JsonValue result, bool changedState)
{
    jassert(juce::MessageManager::existsAndIsCurrentThread());
    const auto it = jobs_.jobs_.find(seq_);
    if (finished_ || it == jobs_.jobs_.end())
        return;
    jobs_.finish(
        *it->second, kCancelled,
        ControlJobError{"CANCELLED", "cancelled_by_request", "cancellation was requested for the job", changedState},
        std::move(result));
    finished_ = true;
}

std::function<void()> ControlJobStep::wakeCallback() const
{
    return jobs_.wakeCallback();
}

// ---- ControlJobs --------------------------------------------------------------------------------

ControlJobs::ControlJobs(const ControlLimits& limits, ControlMessageThread::Handle messageThread)
    : limits_(limits)
    , wakeState_(std::make_shared<WakeState>(*this, messageThread))
{
    jassert(juce::MessageManager::existsAndIsCurrentThread());
}

ControlJobs::~ControlJobs()
{
    jassert(juce::MessageManager::existsAndIsCurrentThread());
    wakeState_->owner = nullptr;
    stop();
}

void ControlJobs::setInstanceShort(std::string instanceShort)
{
    jassert(juce::MessageManager::existsAndIsCurrentThread());
    instanceShort_ = std::move(instanceShort);
}

std::int64_t ControlJobs::now() const
{
    return static_cast<std::int64_t>(juce::Time::currentTimeMillis());
}

std::int64_t ControlJobs::steadyNow() const
{
    return static_cast<std::int64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(SteadyClock::now().time_since_epoch()).count());
}

bool ControlJobs::expired(const Job& job, std::int64_t steadyNowMs) const
{
    return job.terminal() && job.finishedSteadyMs + limits_.jobRetentionMs <= steadyNowMs;
}

ControlJobs::Started ControlJobs::start(const std::string& kind, bool cancellable, ControlJobWork work,
                                        const std::string& idempotencyKey, const std::string& paramsDigest)
{
    jassert(juce::MessageManager::existsAndIsCurrentThread());
    Started started;
    if (stopped_) {
        started.refusal = "stopping";
        return started;
    }
    const auto nowMs = now();
    evict(steadyNow());
    if (static_cast<int>(jobs_.size()) >= limits_.jobRetentionCount) {
        started.refusal = "job_limit";
        return started;
    }
    auto job = std::make_unique<Job>();
    job->seq = nextSeq_++;
    job->jobId = "j:" + instanceShort_ + ":" + std::to_string(job->seq);
    job->kind = kind;
    job->cancellable = cancellable;
    job->createdAtMs = nowMs;
    job->updatedAtMs = nowMs;
    job->idempotencyKey = idempotencyKey;
    job->paramsDigest = paramsDigest;
    job->work = std::make_shared<ControlJobWork>(std::move(work));
    started.jobId = job->jobId;
    jobs_.emplace(job->seq, std::move(job));
    wakeOnOwner();
    return started;
}

void ControlJobs::wake() noexcept
{
    wakeOnOwner();
}

void ControlJobs::wakeOnOwner() noexcept
{
    jassert(juce::MessageManager::existsAndIsCurrentThread());
    if (!stopped_)
        triggerAsyncUpdate();
}

std::function<void()> ControlJobs::wakeCallback() const
{
    const std::weak_ptr<WakeState> weak = wakeState_;
    return [weak] {
        if (const auto state = weak.lock())
            state->requestWake();
    };
}

std::string ControlJobs::findByKey(const std::string& kind, const std::string& idempotencyKey,
                                   std::string& paramsDigest) const
{
    jassert(juce::MessageManager::existsAndIsCurrentThread());
    // Retention decides what is still there; a job evicted by age is evicted at the next start().
    const auto steadyNowMs = steadyNow();
    for (const auto& [seq, job] : jobs_) {
        if (!expired(*job, steadyNowMs) && !job->idempotencyKey.empty() && job->kind == kind
            && job->idempotencyKey == idempotencyKey) {
            paramsDigest = job->paramsDigest;
            return job->jobId;
        }
    }
    return {};
}

std::string ControlJobs::findActiveByDigest(const std::string& kind, const std::string& paramsDigest) const
{
    jassert(juce::MessageManager::existsAndIsCurrentThread());
    for (const auto& [seq, job] : jobs_)
        if (!job->terminal() && job->kind == kind && !paramsDigest.empty() && job->paramsDigest == paramsDigest)
            return job->jobId;
    return {};
}

void ControlJobs::evict(std::int64_t steadyNowMs)
{
    // Terminal jobs older than the retention time first, then, while the registry is full, the
    // terminal jobs that finished first (on a tie the lower sequence number, the first in the map).
    // Jobs that are not terminal stay.
    for (auto it = jobs_.begin(); it != jobs_.end();) {
        if (expired(*it->second, steadyNowMs))
            it = jobs_.erase(it);
        else
            ++it;
    }
    while (static_cast<int>(jobs_.size()) >= limits_.jobRetentionCount) {
        auto oldest = jobs_.end();
        for (auto it = jobs_.begin(); it != jobs_.end(); ++it)
            if (it->second->terminal()
                && (oldest == jobs_.end() || it->second->finishedSteadyMs < oldest->second->finishedSteadyMs))
                oldest = it;
        if (oldest == jobs_.end())
            return;
        jobs_.erase(oldest);
    }
}

ControlJobs::Job* ControlJobs::find(const std::string& jobId) const
{
    const auto it = jobs_.find(sequenceOf(jobId));
    if (it == jobs_.end() || it->second->jobId != jobId)
        return nullptr;
    // A job retained beyond its time is gone for every reader.
    if (expired(*it->second, steadyNow()))
        return nullptr;
    return it->second.get();
}

JsonValue ControlJobs::jobJson(const Job& job) const
{
    auto progress = JsonValue::object();
    progress.appendMember("fraction", job.fraction ? fractionJson(*job.fraction) : JsonValue());
    progress.appendMember("phase", job.phase.empty() ? JsonValue() : JsonValue::string(job.phase));
    progress.appendMember("itemsDone", job.itemsDone ? JsonValue::integer(*job.itemsDone) : JsonValue());
    progress.appendMember("itemsTotal", job.itemsTotal ? JsonValue::integer(*job.itemsTotal) : JsonValue());

    auto json = JsonValue::object();
    json.appendMember("jobId", JsonValue::string(job.jobId));
    json.appendMember("kind", JsonValue::string(job.kind));
    json.appendMember("state", JsonValue::string(job.state));
    json.appendMember("cancellable", JsonValue::boolean(job.cancellable && !job.cancelRequested && !job.terminal()));
    json.appendMember("createdAtMs", JsonValue::integer(job.createdAtMs));
    json.appendMember("updatedAtMs", JsonValue::integer(job.updatedAtMs));
    json.appendMember("finishedAtMs", job.finishedAtMs >= 0 ? JsonValue::integer(job.finishedAtMs) : JsonValue());
    json.appendMember("progress", std::move(progress));
    json.appendMember("result", job.terminal() ? job.result : JsonValue());
    json.appendMember("error", job.error ? controlErrorObjectJson(*job.error) : JsonValue());
    return json;
}

void ControlJobs::finish(Job& job, const char* state, std::optional<ControlJobError> error, JsonValue result)
{
    job.state = state;
    job.error = std::move(error);
    job.result = std::move(result);
    job.cancellable = false;
    job.finishedAtMs = now();
    job.finishedSteadyMs = steadyNow();
    job.updatedAtMs = job.finishedAtMs;
}

ControlJobs::Lookup ControlJobs::get(const std::string& jobId, JsonValue& job) const
{
    jassert(juce::MessageManager::existsAndIsCurrentThread());
    if (stopped_)
        return Lookup::Stopped;
    const Job* found = find(jobId);
    if (found == nullptr)
        return Lookup::NotFound;
    job = jobJson(*found);
    return Lookup::Found;
}

JsonValue ControlJobs::jobRef(const std::string& jobId) const
{
    jassert(juce::MessageManager::existsAndIsCurrentThread());
    const Job* found = find(jobId);
    if (found == nullptr)
        return JsonValue();
    auto ref = JsonValue::object();
    ref.appendMember("jobId", JsonValue::string(found->jobId));
    ref.appendMember("kind", JsonValue::string(found->kind));
    ref.appendMember("state", JsonValue::string(found->state));
    return ref;
}

ControlJobs::Cancel ControlJobs::requestCancel(Job& job)
{
    if (job.terminal())
        return Cancel::Terminal;
    if (job.cancelRequested)
        return Cancel::AlreadyRequested;
    if (!job.cancellable)
        return Cancel::NotCancellable;
    job.cancelRequested = true;
    job.updatedAtMs = now();
    return Cancel::Requested;
}

ControlJobs::Cancel ControlJobs::cancel(const std::string& jobId, JsonValue& job)
{
    jassert(juce::MessageManager::existsAndIsCurrentThread());
    if (stopped_)
        return Cancel::Stopped;
    Job* found = find(jobId);
    if (found == nullptr)
        return Cancel::NotFound;
    const auto outcome = requestCancel(*found);
    job = jobJson(*found);
    if (outcome == Cancel::Requested)
        wakeOnOwner();
    return outcome;
}

void ControlJobs::cancelActive()
{
    jassert(juce::MessageManager::existsAndIsCurrentThread());
    if (stopped_)
        return;

    std::vector<std::pair<std::uint64_t, std::shared_ptr<ControlJobWork>>> cancellations;
    for (auto& [seq, job] : jobs_) {
        if (job->terminal())
            continue;
        if (job->cancellable && !job->cancelRequested)
            requestCancel(*job);
        if (job->cancelRequested)
            cancellations.emplace_back(seq, job->work);
    }
    for (auto& [seq, work] : cancellations)
        runJobStep(seq, std::move(work));
}

void ControlJobs::stop()
{
    jassert(juce::MessageManager::existsAndIsCurrentThread());
    if (stopped_)
        return;
    stopped_ = true;

    std::vector<std::shared_ptr<ControlJobWork>> works;
    for (auto& [seq, job] : jobs_) {
        (void)seq;
        if (job->work != nullptr)
            works.push_back(std::move(job->work));
    }
    cancelPendingUpdate();
    // The works are destroyed here, after the registry settled; their destructors join their threads.
    works.clear();
}

std::vector<std::string> ControlJobs::nonCancellableActiveKinds() const
{
    jassert(juce::MessageManager::existsAndIsCurrentThread());
    std::vector<std::string> kinds;
    for (const auto& [seq, job] : jobs_)
        if (!job->terminal() && !job->cancellable)
            kinds.push_back(job->kind);
    return kinds;
}

bool ControlJobs::hasCancellableActiveKind(std::string_view kind) const
{
    jassert(juce::MessageManager::existsAndIsCurrentThread());
    for (const auto& [seq, job] : jobs_)
        if (!job->terminal() && job->cancellable && job->kind == kind)
            return true;
    return false;
}

void ControlJobs::handleAsyncUpdate()
{
    tick();
}

void ControlJobs::tick()
{
    if (stopped_)
        return;

    std::vector<std::pair<std::uint64_t, std::shared_ptr<ControlJobWork>>> active;
    for (auto& [seq, job] : jobs_)
        if (!job->terminal() && job->work != nullptr)
            active.emplace_back(seq, job->work);
    for (auto& [seq, work] : active)
        runJobStep(seq, std::move(work));
}

void ControlJobs::runJobStep(std::uint64_t seq, std::shared_ptr<ControlJobWork> work)
{
    if (stopped_)
        return;
    const auto current = jobs_.find(seq);
    if (current == jobs_.end() || current->second->terminal())
        return;
    if (current->second->state == kQueued) {
        current->second->state = kRunning;
        current->second->updatedAtMs = now();
    }

    ControlJobStep step(*this, seq);
    try {
        (*work)(step);
    } catch (...) {
        if (!step.finished())
            step.fail({"INTERNAL", "", "the job failed", true});
    }
    if (step.finished()) {
        const auto it = jobs_.find(seq);
        if (it != jobs_.end())
            it->second->work.reset();
    }
}

} // namespace OpenTune

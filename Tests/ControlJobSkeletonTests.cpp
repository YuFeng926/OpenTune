// SPDX-License-Identifier: AGPL-3.0-or-later
#include "Control/ControlJobs.h"
#include "Control/ControlJson.h"
#include "Control/ContentHandles.h"
#include "Control/Ops/JobKinds.h"
#include "Control/Ops/JobSkeleton.h"
#include "Control/Ops/OpsRegistry.h"
#include "Control/Ops/OpsSupport.h"
#include "PluginProcessor.h"
#include "ProcessorFixture.h"
#include "TestAssert.h"

#include <juce_core/juce_core.h>
#include <juce_events/juce_events.h>

#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace OpenTune;
using OpenTune::TestSupport::ProcessorFixture;

namespace {

constexpr const char* kInstanceId = "0123456789abcdef0123456789abcdef";

ControlInstanceFacts makeFacts(const ControlLimits& limits)
{
    ControlInstanceFacts facts;
    facts.instanceId = kInstanceId;
    facts.limits = limits;
    return facts;
}

// ControlJobs advances only through the JUCE message queue: start() posts its AsyncUpdater tick before this
// queued stop, so one dispatch loop runs every pending job step and then ends on the stop message.
void runPendingJobSteps()
{
    auto* messages = juce::MessageManager::getInstance();
    messages->callAsync([] { juce::MessageManager::getInstance()->stopDispatchLoop(); });
    messages->runDispatchLoop();
}

std::vector<std::string> keysOf(const JsonValue& value)
{
    std::vector<std::string> keys;
    if (!value.isObject())
        return keys;
    for (std::size_t i = 0; i < value.size(); ++i)
        keys.push_back(value.keyAt(i));
    return keys;
}

bool hasKeyOrder(const JsonValue& value, const std::vector<std::string>& expected)
{
    return keysOf(value) == expected;
}

bool hasString(const JsonValue* member, std::string_view expected)
{
    return member != nullptr && member->isString() && member->text() == expected;
}

bool hasBoolean(const JsonValue* member, bool expected)
{
    return member != nullptr && member->isBoolean() && member->asBoolean() == expected;
}

// The write-envelope members shared by every handedToJob result produced without an editor, in order.
std::vector<std::string> handedEnvelopeKeys()
{
    return {"applied", "noOp", "dryRun", "changes", "created", "removed", "idMap", "revisionDiff",
            "tokens",  "undo", "dirty", "ui",    "sideEffects", "warnings", "job", "nullReasons"};
}

enum class TaskOutcome {
    StayActive,
    SucceedEmpty,
    SucceedWithFields,
    FailPartial,
    CancelPartial
};

struct TaskState
{
    int prepareCalls = 0;
    int beginCalls = 0;
    int stepCalls = 0;
    int handedFactCalls = 0;
    bool prepareSawNoJob = false;
    bool beginSawJob = false;
    std::string beginJobId;
};

// The lookup a task makes in begin(): the job must already be registered when begin() runs.
struct BeginLookup
{
    const ControlJobs* jobs = nullptr;
    JobKind kind = JobKind::Import;
    std::string key;
    std::string digest;
};

class TestTask final : public ControlJobTask
{
public:
    TestTask(std::shared_ptr<TaskState> state, TaskOutcome outcome)
        : state_(std::move(state))
        , outcome_(outcome)
    {
    }

    BeginLookup lookup;
    std::string handedContentId;

    void begin() override
    {
        ++state_->beginCalls;
        if (lookup.jobs == nullptr)
            return;
        const std::string kind = jobKindDefinition(lookup.kind).protocolName;
        if (!lookup.key.empty()) {
            std::string storedDigest;
            state_->beginJobId = lookup.jobs->findByKey(kind, lookup.key, storedDigest);
        } else if (!lookup.digest.empty()) {
            state_->beginJobId = lookup.jobs->findActiveByDigest(kind, lookup.digest);
        }
        state_->beginSawJob = !state_->beginJobId.empty();
    }

    void recordHandedFacts(ControlOpContext&, ControlWriteEnvelope& envelope) override
    {
        ++state_->handedFactCalls;
        if (handedContentId.empty())
            return;
        ControlContentVersions versions;
        versions.contentId = handedContentId;
        versions.notes = "n1";
        versions.pitch = "p1";
        versions.content = "c1";
        versions.grid = "g1";
        versions.key = "k1";
        versions.pitchShift = "s1";
        envelope.contentChanged(versions, versions, true);
    }

    void step(ControlJobRun& run) override
    {
        ++state_->stepCalls;
        switch (outcome_) {
            case TaskOutcome::StayActive:
                run.setProgress(0.5, "working", 1, 2);
                return;
            case TaskOutcome::SucceedEmpty:
                run.succeed(ControlJobResult());
                return;
            case TaskOutcome::SucceedWithFields: {
                ControlJobResult result(stubEnvelope());
                result.append("alpha", JsonValue::integer(1));
                result.append("beta", JsonValue::string("two"));
                run.succeed(std::move(result));
                return;
            }
            case TaskOutcome::FailPartial: {
                ControlJobResult result(stubEnvelope());
                result.append("items", JsonValue::array());
                result.append("counts", JsonValue::integer(0));
                run.fail({"NOT_FOUND", "unknown_handle", "the work was removed before it finished", false},
                         std::move(result));
                return;
            }
            case TaskOutcome::CancelPartial: {
                ControlJobResult result(stubEnvelope());
                result.append("kept", JsonValue::integer(4));
                run.cancel(std::move(result), true);
                return;
            }
        }
    }

private:
    static JsonValue stubEnvelope()
    {
        JsonValue envelope = JsonValue::object();
        envelope.appendMember("applied", JsonValue::boolean(true));
        envelope.appendMember("noOp", JsonValue::boolean(false));
        return envelope;
    }

    std::shared_ptr<TaskState> state_;
    TaskOutcome outcome_;
};

std::unique_ptr<ControlJobs> makeJobs(const ControlLimits& limits)
{
    // An empty ControlMessageThread::Handle is safe here: every registry call and wake runs on this message
    // thread (WakeState calls the owner directly on the message thread and never posts to its handle).
    auto jobs = std::make_unique<ControlJobs>(limits, ControlMessageThread::Handle{});
    jobs->setInstanceShort(controlInstanceShort(kInstanceId));
    return jobs;
}

void testJobKindRegistryDefinitions()
{
    struct Expected
    {
        JobKind kind;
        const char* protocolName;
        bool cancellable;
        JobBusyGroup busyGroup;
        JobBusyBypass busyBypass;
    };
    const Expected expected[] = {
        {JobKind::Import, "import", true, JobBusyGroup::Import, JobBusyBypass::None},
        {JobKind::Export, "export", true, JobBusyGroup::Export, JobBusyBypass::Export},
        {JobKind::ProjectSave, "projectSave", false, JobBusyGroup::Project, JobBusyBypass::None},
        {JobKind::ProjectCopy, "projectCopy", false, JobBusyGroup::Project, JobBusyBypass::None},
        {JobKind::ProjectOpen, "projectOpen", true, JobBusyGroup::Project, JobBusyBypass::ProjectOperation},
        {JobKind::PrefsApply, "prefsApply", false, JobBusyGroup::Other, JobBusyBypass::None},
        {JobKind::TimeGridSeed, "timeGridSeed", true, JobBusyGroup::Other, JobBusyBypass::None},
    };
    if (!check(kJobKindCount == 7, "the registry has seven job kinds"))
        return;
    for (std::size_t i = 0; i < kJobKindCount; ++i) {
        const JobKind kind = static_cast<JobKind>(i);
        const auto& definition = jobKindDefinition(kind);
        check(definition.kind == kind, "a registry row is indexed by its own kind");
        check(std::string_view(definition.protocolName) == expected[i].protocolName,
              "the registry row has the registered protocol name");
        check(definition.cancellable == expected[i].cancellable, "the registry row has the registered cancellability");
        check(definition.busyGroup == expected[i].busyGroup, "the registry row has the registered busy group");
        check(definition.busyBypass == expected[i].busyBypass, "the registry row has the registered busy bypass");
    }
    for (std::size_t i = 0; i < kJobKindCount; ++i)
        for (std::size_t j = i + 1; j < kJobKindCount; ++j)
            check(std::string_view(jobKindDefinition(static_cast<JobKind>(i)).protocolName)
                      != jobKindDefinition(static_cast<JobKind>(j)).protocolName,
                  "the protocol names of the job kinds are unique");

    check(std::string_view(jobBusyReason(JobBusyGroup::Import)) == "import_in_progress",
          "the Import busy group maps to import_in_progress");
    check(std::string_view(jobBusyReason(JobBusyGroup::Export)) == "export_in_progress",
          "the Export busy group maps to export_in_progress");
    check(std::string_view(jobBusyReason(JobBusyGroup::Project)) == "project_operation",
          "the Project busy group maps to project_operation");
    check(std::string_view(jobBusyReason(JobBusyGroup::Other)) == "job_in_progress",
          "the Other busy group maps to job_in_progress");

    check(controlQuitBusyReason(nullptr) == nullptr, "without a registry app.quit has no job busy reason");
    check(!controlJobReleasesBusy(nullptr, JobBusyBypass::Export), "without a registry export busy is not released");
    check(!controlJobReleasesBusy(nullptr, JobBusyBypass::ProjectOperation),
          "without a registry project busy is not released");
    check(!controlJobReleasesBusy(nullptr, JobBusyBypass::None), "None is never a released busy condition");
}

void testQuitBusyPriorityAndSharedBusyBypass()
{
    juce::ScopedJuceInitialiser_GUI gui;
    auto jobsHolder = makeJobs(ControlLimits{});
    auto& jobs = *jobsHolder;
    const auto startActive = [&jobs](JobKind kind, bool cancellable, ControlJobWork work = {}) {
        return jobs.start(jobKindDefinition(kind).protocolName, cancellable,
                          work ? std::move(work) : ControlJobWork([](ControlJobStep&) {}));
    };

    check(controlQuitBusyReason(&jobs) == nullptr, "no active job gives no quit busy reason");
    check(!controlJobReleasesBusy(&jobs, JobBusyBypass::None), "None bypass is never released");

    check(!startActive(JobKind::Export, true,
                       [](ControlJobStep& step) { step.endCancellability(); })
               .jobId.empty(),
          "a cancellable export job starts");
    check(controlJobReleasesBusy(&jobs, JobBusyBypass::Export), "a cancellable export job releases export busy");
    check(!controlJobReleasesBusy(&jobs, JobBusyBypass::ProjectOperation),
          "an export job does not release project busy");
    check(controlQuitBusyReason(&jobs) == nullptr, "a cancellable export job does not block app.quit");

    check(!startActive(JobKind::ProjectOpen, true).jobId.empty(), "a cancellable projectOpen job starts");
    check(controlJobReleasesBusy(&jobs, JobBusyBypass::ProjectOperation),
          "a cancellable projectOpen job releases project busy");
    check(controlQuitBusyReason(&jobs) == nullptr, "cancellable jobs give no quit busy reason");

    check(!startActive(JobKind::PrefsApply, false).jobId.empty(), "a non-cancellable prefsApply job starts");
    check(std::string_view(controlQuitBusyReason(&jobs)) == "job_in_progress",
          "the Other group maps to job_in_progress");
    check(!startActive(JobKind::TimeGridSeed, false).jobId.empty(), "a non-cancellable timeGridSeed job starts");
    check(std::string_view(controlQuitBusyReason(&jobs)) == "job_in_progress",
          "every Other group kind maps to job_in_progress");
    check(!startActive(JobKind::ProjectSave, false).jobId.empty(), "a projectSave job starts");
    check(std::string_view(controlQuitBusyReason(&jobs)) == "project_operation",
          "the Project group outranks job_in_progress");
    check(!startActive(JobKind::ProjectCopy, false).jobId.empty(), "a projectCopy job starts");
    check(std::string_view(controlQuitBusyReason(&jobs)) == "project_operation",
          "every Project group kind maps to project_operation");
    check(!startActive(JobKind::Export, false).jobId.empty(), "a non-cancellable export job starts");
    check(std::string_view(controlQuitBusyReason(&jobs)) == "export_in_progress",
          "the Export group outranks project_operation");
    check(!startActive(JobKind::Import, false).jobId.empty(), "a non-cancellable import job starts");
    check(std::string_view(controlQuitBusyReason(&jobs)) == "import_in_progress",
          "the Import group outranks export_in_progress");

    runPendingJobSteps();
    check(jobs.hasNonCancellableActiveKind("export"),
          "an export job past endCancellability is a non-cancellable active job");
    check(!jobs.hasCancellableActiveKind("export"),
          "an export job past endCancellability no longer counts as cancellable");
    check(!controlJobReleasesBusy(&jobs, JobBusyBypass::Export),
          "endCancellability stops the export job from releasing export busy");
    check(controlJobReleasesBusy(&jobs, JobBusyBypass::ProjectOperation),
          "the cancellable projectOpen job still releases project busy");
    check(std::string_view(controlQuitBusyReason(&jobs)) == "import_in_progress",
          "the quit busy reason priority holds after the job steps ran");
}

void testControlJobResultEncoding()
{
    check(ControlJobResult().encode().isNull(), "an empty job result encodes as null");

    JsonValue envelope = JsonValue::object();
    envelope.appendMember("applied", JsonValue::boolean(true));
    envelope.appendMember("noOp", JsonValue::boolean(false));
    ControlJobResult withEnvelope(std::move(envelope));
    withEnvelope.append("alpha", JsonValue::integer(1)).append("beta", JsonValue::string("x"));
    const JsonValue encoded = std::move(withEnvelope).encode();
    check(encoded.isObject()
              && hasKeyOrder(encoded, {"applied", "noOp", "alpha", "beta"}),
          "a job result encodes envelope members first, then appended fields in call order");
    check(hasBoolean(encoded.find("applied"), true), "the envelope members keep their values");
    check(hasBoolean(encoded.find("noOp"), false), "the envelope members keep their values after appending");
    check(encoded.find("alpha") != nullptr && encoded.find("alpha")->asDouble() == 1.0,
          "appended numeric fields keep their values");
    check(hasString(encoded.find("beta"), "x"), "appended string fields keep their values");

    ControlJobResult fieldsOnly;
    fieldsOnly.append("first", JsonValue::boolean(true)).append("second", JsonValue::integer(2));
    const JsonValue encodedFields = std::move(fieldsOnly).encode();
    check(hasKeyOrder(encodedFields, {"first", "second"}),
          "a result without an envelope encodes its fields in call order");
}

void testStartOrderingAndRefusals()
{
    ProcessorFixture fixture;
    auto& processor = fixture.processor;
    ControlLimits limits;
    limits.jobRetentionCount = 1;
    const auto facts = makeFacts(limits);
    auto jobsHolder = makeJobs(limits);
    auto& jobs = *jobsHolder;
    ControlOpContext context(processor, nullptr, facts, &jobs);

    auto state = std::make_shared<TaskState>();
    auto task = std::make_shared<TestTask>(state, TaskOutcome::StayActive);
    task->lookup = BeginLookup{&jobs, JobKind::Import, "order-key", "order-digest"};
    ControlJobStart first;
    first.kind = JobKind::Import;
    first.idempotency = {ControlJobIdempotency::RetainedKey, "order-key", "order-digest"};
    first.prepare = [&](ControlOpContext&) -> Result<std::shared_ptr<ControlJobTask>> {
        ++state->prepareCalls;
        std::string storedDigest;
        state->prepareSawNoJob = jobs.findByKey("import", "order-key", storedDigest).empty();
        return std::shared_ptr<ControlJobTask>(task);
    };
    const auto firstResult = controlStartJob(context, std::move(first));
    if (!check(firstResult.ok(), "a fresh RetainedKey job starts"))
        return;
    const JsonValue* firstJob = firstResult.value().find("job");
    const JsonValue* firstId = firstJob != nullptr ? firstJob->find("jobId") : nullptr;
    if (!check(firstId != nullptr && firstId->isString(), "the handed result carries the job ref"))
        return;
    const std::string jobId = firstId->text();
    check(state->prepareCalls == 1 && state->beginCalls == 1, "prepare and begin run once for a fresh start");
    check(state->prepareSawNoJob, "prepare runs before jobs->start registers the job");
    check(state->beginSawJob && state->beginJobId == jobId, "begin sees the job id only after registration");

    ControlJobStart repeat;
    repeat.kind = JobKind::Import;
    repeat.idempotency = {ControlJobIdempotency::RetainedKey, "order-key", "order-digest"};
    repeat.prepare = [&](ControlOpContext&) -> Result<std::shared_ptr<ControlJobTask>> {
        ++state->prepareCalls;
        return controlOpError("INVALID_ARGUMENT", "prepare_should_not_run", "prepare ran on an idempotent repeat");
    };
    const auto repeatResult = controlStartJob(context, std::move(repeat));
    if (check(repeatResult.ok(), "an idempotent repeat succeeds")) {
        const JsonValue* repeatJob = repeatResult.value().find("job");
        const JsonValue* repeatId = repeatJob != nullptr ? repeatJob->find("jobId") : nullptr;
        check(hasString(repeatId, jobId), "an idempotent repeat returns the retained job id");
    }
    check(state->prepareCalls == 1 && state->beginCalls == 1,
          "an idempotent repeat runs neither prepare nor begin");

    auto secondState = std::make_shared<TaskState>();
    auto secondTask = std::make_shared<TestTask>(secondState, TaskOutcome::StayActive);
    ControlJobStart second;
    second.kind = JobKind::Import;
    second.idempotency = {ControlJobIdempotency::RetainedKey, "second-key", "second-digest"};
    second.prepare = [&](ControlOpContext&) -> Result<std::shared_ptr<ControlJobTask>> {
        ++secondState->prepareCalls;
        return std::shared_ptr<ControlJobTask>(secondTask);
    };
    const auto limitResult = controlStartJob(context, std::move(second));
    if (check(!limitResult.ok(), "a job beyond the retention limit is refused")) {
        const auto mapped = controlMapError(limitResult.error());
        check(mapped.kind == "BUSY" && mapped.reason == "job_limit", "job_limit is BUSY(job_limit)");
        check(mapped.detail == "every retained job is still active", "job_limit carries its fixed detail");
        check(mapped.executed.has_value() && !*mapped.executed, "the job_limit refusal reports executed false");
    }
    check(secondState->prepareCalls == 1 && secondState->beginCalls == 0,
          "prepare runs before jobs->start and begin never runs for a refused job");
    std::string storedDigest;
    check(jobs.findByKey("import", "second-key", storedDigest).empty(), "a refused job is not registered");

    jobs.stop();
    auto thirdState = std::make_shared<TaskState>();
    auto thirdTask = std::make_shared<TestTask>(thirdState, TaskOutcome::StayActive);
    ControlJobStart third;
    third.kind = JobKind::Import;
    third.idempotency = {ControlJobIdempotency::RetainedKey, "third-key", "third-digest"};
    third.prepare = [&](ControlOpContext&) -> Result<std::shared_ptr<ControlJobTask>> {
        ++thirdState->prepareCalls;
        return std::shared_ptr<ControlJobTask>(thirdTask);
    };
    const auto stoppedResult = controlStartJob(context, std::move(third));
    if (check(!stoppedResult.ok(), "starting on a stopped registry is refused")) {
        const auto mapped = controlMapError(stoppedResult.error());
        check(mapped.kind == "SHUTTING_DOWN" && mapped.reason.empty(), "the stopping refusal is SHUTTING_DOWN");
        check(mapped.detail == "the control API is stopping", "the stopping refusal carries its fixed detail");
        check(mapped.executed.has_value() && !*mapped.executed, "the stopping refusal reports executed false");
    }
    check(thirdState->prepareCalls == 1 && thirdState->beginCalls == 0,
          "begin never runs when the registry refuses because it is stopping");
}

void testControlStartJobEntryErrors()
{
    ProcessorFixture fixture;
    auto& processor = fixture.processor;
    const auto limits = ControlLimits{};
    const auto facts = makeFacts(limits);

    {
        ControlOpContext noJobsContext(processor, nullptr, facts, nullptr);
        int prepareCalls = 0;
        ControlJobStart start;
        start.kind = JobKind::Import;
        start.prepare = [&](ControlOpContext&) -> Result<std::shared_ptr<ControlJobTask>> {
            ++prepareCalls;
            return std::shared_ptr<ControlJobTask>(
                std::make_shared<TestTask>(std::make_shared<TaskState>(), TaskOutcome::StayActive));
        };
        const auto result = controlStartJob(noJobsContext, std::move(start));
        if (check(!result.ok(), "a context without a jobs registry cannot start a job")) {
            const auto mapped = controlMapError(result.error());
            check(mapped.kind == "INTERNAL" && mapped.reason.empty(), "a missing registry is INTERNAL");
            check(mapped.detail == "the jobs registry is not available", "a missing registry carries its fixed detail");
            check(mapped.executed.has_value() && !*mapped.executed, "a missing registry reports executed false");
        }
        check(prepareCalls == 0, "a missing registry is refused before prepare");
    }

    ControlJobs jobs(limits, ControlMessageThread::Handle{});
    jobs.setInstanceShort(controlInstanceShort(kInstanceId));
    ControlOpContext context(processor, nullptr, facts, &jobs);

    auto state = std::make_shared<TaskState>();
    ControlJobStart failing;
    failing.kind = JobKind::Import;
    failing.idempotency = {ControlJobIdempotency::RetainedKey, "failing-key", "failing-digest"};
    failing.prepare = [&](ControlOpContext&) -> Result<std::shared_ptr<ControlJobTask>> {
        ++state->prepareCalls;
        return controlOpError("INVALID_ARGUMENT", "bad_request", "the params are not accepted");
    };
    const auto failed = controlStartJob(context, std::move(failing));
    if (check(!failed.ok(), "a prepare error is returned as the method error")) {
        const auto mapped = controlMapError(failed.error());
        check(mapped.kind == "INVALID_ARGUMENT" && mapped.reason == "bad_request",
              "a prepare error keeps its kind and reason");
        check(mapped.detail == "the params are not accepted", "a prepare error keeps its detail");
        check(mapped.executed.has_value() && !*mapped.executed, "a prepare error reports executed false");
    }
    check(state->prepareCalls == 1 && state->beginCalls == 0, "a prepare error runs no begin");
    std::string storedDigest;
    check(jobs.findByKey("import", "failing-key", storedDigest).empty(), "a prepare error registers no job");

    auto okState = std::make_shared<TaskState>();
    ControlJobStart okStart;
    okStart.kind = JobKind::ProjectSave;
    okStart.prepare = [&](ControlOpContext&) -> Result<std::shared_ptr<ControlJobTask>> {
        ++okState->prepareCalls;
        return std::shared_ptr<ControlJobTask>(
            std::make_shared<TestTask>(okState, TaskOutcome::StayActive));
    };
    const auto okResult = controlStartJob(context, std::move(okStart));
    if (check(okResult.ok(), "a job starts after a failed prepare")) {
        const JsonValue* job = okResult.value().find("job");
        const JsonValue* id = job != nullptr ? job->find("jobId") : nullptr;
        check(hasString(id, "j:" + controlInstanceShort(kInstanceId) + ":1"),
              "a failed prepare consumes no job id");
        JsonValue snapshot;
        if (id != nullptr && jobs.get(id->text(), snapshot) == ControlJobs::Lookup::Found) {
            check(hasString(snapshot.find("kind"), "projectSave"), "the job is registered under the kind's name");
            check(hasString(snapshot.find("state"), "queued"), "the fresh job is queued");
            check(hasBoolean(snapshot.find("cancellable"), false),
                  "the job is registered with the kind's cancellability");
        }
    }
}

void testHandedToJobResultShape()
{
    ProcessorFixture fixture;
    auto& processor = fixture.processor;
    const auto limits = ControlLimits{};
    const auto facts = makeFacts(limits);
    auto jobsHolder = makeJobs(limits);
    auto& jobs = *jobsHolder;
    ControlOpContext context(processor, nullptr, facts, &jobs);

    auto state = std::make_shared<TaskState>();
    auto task = std::make_shared<TestTask>(state, TaskOutcome::StayActive);
    task->handedContentId = "c:01234567:0:7";
    ControlJobStart start;
    start.kind = JobKind::TimeGridSeed;
    JsonValue fields = JsonValue::object();
    fields.appendMember("clamped", JsonValue::boolean(true));
    fields.appendMember("extra", JsonValue::integer(2));
    start.handedFields = std::move(fields);
    start.prepare = [&](ControlOpContext&) -> Result<std::shared_ptr<ControlJobTask>> {
        ++state->prepareCalls;
        return std::shared_ptr<ControlJobTask>(task);
    };
    const auto result = controlStartJob(context, std::move(start));
    if (!check(result.ok(), "a Seed start returns the handedToJob result"))
        return;
    const auto& value = result.value();
    auto expectedKeys = handedEnvelopeKeys();
    expectedKeys.push_back("clamped");
    expectedKeys.push_back("extra");
    check(hasKeyOrder(value, expectedKeys),
          "handedToJob encodes the envelope first, the job ref inside it, and handedFields after in order");
    check(state->handedFactCalls == 1, "recordHandedFacts runs once on a fresh start");

    const JsonValue* tokens = value.find("tokens");
    const JsonValue* contents = tokens != nullptr ? tokens->find("contents") : nullptr;
    if (check(contents != nullptr && contents->isArray() && contents->size() == 1,
              "recordHandedFacts adds the content token to handedToJob")) {
        check(hasString(contents->at(0).find("contentId"), "c:01234567:0:7"),
              "the content token names the recorded content");
    }
    check(hasBoolean(value.find("applied"), false), "a handedToJob result is not applied");
    check(hasBoolean(value.find("dryRun"), false), "a handedToJob result is not a dry run");
    check(value.find("undo") != nullptr && value.find("undo")->isNull(), "a handedToJob result has undo null");

    const JsonValue* job = value.find("job");
    check(job != nullptr && hasKeyOrder(*job, {"jobId", "kind", "state"}), "the job ref has its shape");
    if (job == nullptr)
        return;
    const JsonValue* id = job->find("jobId");
    check(id != nullptr && id->isString() && !id->text().empty(), "the job ref carries the job id");
    check(hasString(job->find("kind"), "timeGridSeed"), "the job ref names the kind's protocol name");
    check(hasString(job->find("state"), "queued"), "a fresh job is queued when it is handed out");

    JsonValue snapshot;
    const auto lookup = id != nullptr ? jobs.get(id->text(), snapshot) : ControlJobs::Lookup::NotFound;
    if (check(lookup == ControlJobs::Lookup::Found, "the handed job is registered")) {
        check(hasBoolean(snapshot.find("cancellable"), true),
              "the job is registered with the kind's cancellability");
    }
}

void testControlJobRunOutcomes()
{
    ProcessorFixture fixture;
    auto& processor = fixture.processor;
    const auto limits = ControlLimits{};
    const auto facts = makeFacts(limits);
    auto jobsHolder = makeJobs(limits);
    auto& jobs = *jobsHolder;
    ControlOpContext context(processor, nullptr, facts, &jobs);

    const auto startOutcome = [&](TaskOutcome outcome, std::shared_ptr<TaskState>& outState) {
        auto state = std::make_shared<TaskState>();
        outState = state;
        auto task = std::make_shared<TestTask>(state, outcome);
        ControlJobStart start;
        start.kind = JobKind::PrefsApply;
        start.prepare = [state, task](ControlOpContext&) -> Result<std::shared_ptr<ControlJobTask>> {
            ++state->prepareCalls;
            return std::shared_ptr<ControlJobTask>(task);
        };
        const auto result = controlStartJob(context, std::move(start));
        if (!result.ok())
            return std::string();
        const JsonValue* job = result.value().find("job");
        const JsonValue* id = job != nullptr ? job->find("jobId") : nullptr;
        return id != nullptr ? id->text() : std::string();
    };
    std::shared_ptr<TaskState> failedState;
    std::shared_ptr<TaskState> emptyState;
    std::shared_ptr<TaskState> cancelledState;
    std::shared_ptr<TaskState> fieldsState;
    const std::string failedId = startOutcome(TaskOutcome::FailPartial, failedState);
    const std::string emptyId = startOutcome(TaskOutcome::SucceedEmpty, emptyState);
    const std::string cancelledId = startOutcome(TaskOutcome::CancelPartial, cancelledState);
    const std::string fieldsId = startOutcome(TaskOutcome::SucceedWithFields, fieldsState);
    if (!check(!failedId.empty() && !emptyId.empty() && !cancelledId.empty() && !fieldsId.empty(),
               "four jobs start through the skeleton"))
        return;
    check(failedState->beginCalls == 1 && emptyState->beginCalls == 1 && cancelledState->beginCalls == 1
              && fieldsState->beginCalls == 1,
          "begin runs once for every started job");

    runPendingJobSteps();
    check(failedState->stepCalls == 1 && emptyState->stepCalls == 1 && cancelledState->stepCalls == 1
              && fieldsState->stepCalls == 1,
          "every job step ran once through the registry");

    JsonValue job;
    if (check(jobs.get(failedId, job) == ControlJobs::Lookup::Found, "the failed job is retained")) {
        check(hasString(job.find("state"), "failed"), "fail() ends the job failed");
        const JsonValue* result = job.find("result");
        check(result != nullptr && hasKeyOrder(*result, {"applied", "noOp", "items", "counts"}),
              "a failed job keeps its partial result in envelope-then-appended order");
        check(result != nullptr && result->find("items") != nullptr && result->find("items")->isArray(),
              "the partial result keeps its appended fields");
        const JsonValue* error = job.find("error");
        const JsonValue* data = error != nullptr ? error->find("data") : nullptr;
        check(data != nullptr && hasString(data->find("kind"), "NOT_FOUND")
                  && hasString(data->find("reason"), "unknown_handle"),
              "fail() maps the kind and reason of the job error");
        check(data != nullptr && hasString(data->find("detail"), "the work was removed before it finished"),
              "fail() keeps the job error detail");
        check(data != nullptr && hasBoolean(data->find("executed"), false), "fail() keeps executed false");
    }

    if (check(jobs.get(emptyId, job) == ControlJobs::Lookup::Found, "the empty-result job is retained")) {
        check(hasString(job.find("state"), "succeeded"), "succeed() ends the job succeeded");
        const JsonValue* result = job.find("result");
        check(result != nullptr && result->isObject() && result->size() == 0,
              "an empty success result is the empty object");
        check(job.find("error") != nullptr && job.find("error")->isNull(), "a succeeded job has a null error");
    }

    if (check(jobs.get(cancelledId, job) == ControlJobs::Lookup::Found, "the cancelled job is retained")) {
        check(hasString(job.find("state"), "cancelled"), "cancel() ends the job cancelled");
        const JsonValue* result = job.find("result");
        check(result != nullptr && hasKeyOrder(*result, {"applied", "noOp", "kept"}),
              "a cancelled job keeps its partial result in envelope-then-appended order");
        check(result != nullptr && result->find("kept") != nullptr && result->find("kept")->asDouble() == 4.0,
              "the cancelled result keeps its appended field");
        const JsonValue* error = job.find("error");
        const JsonValue* data = error != nullptr ? error->find("data") : nullptr;
        check(data != nullptr && hasString(data->find("kind"), "CANCELLED")
                  && hasString(data->find("reason"), "cancelled_by_request"),
              "cancel() reports CANCELLED(cancelled_by_request)");
        check(data != nullptr && hasBoolean(data->find("executed"), true),
              "cancel() reports changedState as executed");
    }

    if (check(jobs.get(fieldsId, job) == ControlJobs::Lookup::Found, "the fields job is retained")) {
        check(hasString(job.find("state"), "succeeded"), "the fields job succeeded");
        const JsonValue* result = job.find("result");
        check(result != nullptr && hasKeyOrder(*result, {"applied", "noOp", "alpha", "beta"}),
              "succeed() encodes the envelope first and appended fields in order");
    }
}

void testRetainedKeyIdempotency()
{
    ProcessorFixture fixture;
    auto& processor = fixture.processor;
    const auto limits = ControlLimits{};
    const auto facts = makeFacts(limits);
    auto jobsHolder = makeJobs(limits);
    auto& jobs = *jobsHolder;
    ControlOpContext context(processor, nullptr, facts, &jobs);

    auto state = std::make_shared<TaskState>();
    auto task = std::make_shared<TestTask>(state, TaskOutcome::SucceedEmpty);
    task->lookup = BeginLookup{&jobs, JobKind::Import, "retained-key", "retained-digest"};
    ControlJobStart first;
    first.kind = JobKind::Import;
    first.idempotency = {ControlJobIdempotency::RetainedKey, "retained-key", "retained-digest"};
    first.prepare = [&](ControlOpContext&) -> Result<std::shared_ptr<ControlJobTask>> {
        ++state->prepareCalls;
        std::string storedDigest;
        state->prepareSawNoJob = jobs.findByKey("import", "retained-key", storedDigest).empty();
        return std::shared_ptr<ControlJobTask>(task);
    };
    const auto firstResult = controlStartJob(context, std::move(first));
    if (!check(firstResult.ok(), "a fresh retained-key job starts"))
        return;
    const JsonValue* firstJob = firstResult.value().find("job");
    const JsonValue* firstId = firstJob != nullptr ? firstJob->find("jobId") : nullptr;
    if (!check(firstId != nullptr && firstId->isString(), "the fresh job has an id"))
        return;
    const std::string jobId = firstId->text();

    const auto repeatStart = [&](const std::string& digest, std::shared_ptr<TaskState> repeatState) {
        ControlJobStart start;
        start.kind = JobKind::Import;
        start.idempotency = {ControlJobIdempotency::RetainedKey, "retained-key", digest};
        start.prepare = [repeatState](ControlOpContext&) -> Result<std::shared_ptr<ControlJobTask>> {
            ++repeatState->prepareCalls;
            return controlOpError("INVALID_ARGUMENT", "prepare_should_not_run", "prepare ran on an idempotent repeat");
        };
        return controlStartJob(context, std::move(start));
    };
    const auto whileActive = repeatStart("retained-digest", state);
    if (check(whileActive.ok(), "a repeat with the same key and digest while active succeeds")) {
        const JsonValue* job = whileActive.value().find("job");
        const JsonValue* id = job != nullptr ? job->find("jobId") : nullptr;
        check(hasString(id, jobId), "a repeat while active returns the same retained job");
        check(job != nullptr && hasString(job->find("state"), "queued"), "the retained job snapshot is returned");
    }
    check(state->prepareCalls == 1 && state->beginCalls == 1,
          "an active retained-key repeat runs neither prepare nor begin");

    const auto otherDigest = repeatStart("other-digest", state);
    if (check(!otherDigest.ok(), "a repeat with the same key and another digest is refused")) {
        const auto mapped = controlMapError(otherDigest.error());
        check(mapped.kind == "INVALID_ARGUMENT" && mapped.reason == "idempotency_key_reused",
              "a reused key with another digest is INVALID_ARGUMENT(idempotency_key_reused)");
        check(mapped.executed.has_value() && !*mapped.executed, "the reused-key error reports executed false");
    }
    check(state->prepareCalls == 1, "a rejected reused key runs no prepare");

    // An empty key never matches: two starts with the same digest create two jobs.
    auto emptyStateA = std::make_shared<TaskState>();
    auto emptyStateB = std::make_shared<TaskState>();
    const auto makeEmptyKeyStart = [&](std::shared_ptr<TaskState> emptyState) {
        ControlJobStart start;
        start.kind = JobKind::Import;
        start.idempotency = {ControlJobIdempotency::RetainedKey, "", "retained-digest"};
        start.prepare = [emptyState](ControlOpContext&) -> Result<std::shared_ptr<ControlJobTask>> {
            ++emptyState->prepareCalls;
            return std::shared_ptr<ControlJobTask>(
                std::make_shared<TestTask>(emptyState, TaskOutcome::SucceedEmpty));
        };
        return controlStartJob(context, std::move(start));
    };
    const auto emptyA = makeEmptyKeyStart(emptyStateA);
    const auto emptyB = makeEmptyKeyStart(emptyStateB);
    std::string emptyJobA;
    std::string emptyJobB;
    if (check(emptyA.ok() && emptyB.ok(), "starts with an empty key succeed"))
    {
        const JsonValue* jobA = emptyA.value().find("job");
        const JsonValue* jobB = emptyB.value().find("job");
        const JsonValue* idA = jobA != nullptr ? jobA->find("jobId") : nullptr;
        const JsonValue* idB = jobB != nullptr ? jobB->find("jobId") : nullptr;
        emptyJobA = idA != nullptr ? idA->text() : "";
        emptyJobB = idB != nullptr ? idB->text() : "";
        check(!emptyJobA.empty() && !emptyJobB.empty() && emptyJobA != emptyJobB && emptyJobA != jobId,
              "an empty key never matches a retained job");
    }
    check(emptyStateA->prepareCalls == 1 && emptyStateB->prepareCalls == 1,
          "empty-key starts always run prepare");

    runPendingJobSteps();

    JsonValue snapshot;
    if (check(jobs.get(jobId, snapshot) == ControlJobs::Lookup::Found, "the job is retained after its step")) {
        check(hasString(snapshot.find("state"), "succeeded"), "the job reached a terminal state");
    }

    const auto afterTerminal = repeatStart("retained-digest", state);
    if (check(afterTerminal.ok(), "a repeat after the job is terminal succeeds")) {
        const JsonValue* job = afterTerminal.value().find("job");
        const JsonValue* id = job != nullptr ? job->find("jobId") : nullptr;
        check(hasString(id, jobId), "a terminal retained job still answers with the same job id");
        check(job != nullptr && hasString(job->find("state"), "succeeded"),
              "the terminal retained job snapshot reports its terminal state");
    }
    check(state->prepareCalls == 1 && state->beginCalls == 1,
          "a terminal retained-key repeat runs neither prepare nor begin");

    const auto afterTerminalOtherDigest = repeatStart("other-digest", state);
    if (check(!afterTerminalOtherDigest.ok(), "a terminal job still rejects another digest for its key")) {
        const auto mapped = controlMapError(afterTerminalOtherDigest.error());
        check(mapped.kind == "INVALID_ARGUMENT" && mapped.reason == "idempotency_key_reused",
              "a terminal job rejects a reused key with another digest");
    }

    auto emptyAfterState = std::make_shared<TaskState>();
    const auto emptyAfterTerminal = makeEmptyKeyStart(emptyAfterState);
    if (check(emptyAfterTerminal.ok(), "an empty-key start after a terminal job succeeds")) {
        const JsonValue* job = emptyAfterTerminal.value().find("job");
        const JsonValue* id = job != nullptr ? job->find("jobId") : nullptr;
        check(id != nullptr && id->isString() && !id->text().empty() && id->text() != jobId,
              "an empty key does not match a terminal retained job");
    }
    check(emptyAfterState->prepareCalls == 1, "an empty-key start after a terminal job runs prepare");
}

void testActiveDigestIdempotency()
{
    ProcessorFixture fixture;
    auto& processor = fixture.processor;
    const auto limits = ControlLimits{};
    const auto facts = makeFacts(limits);
    auto jobsHolder = makeJobs(limits);
    auto& jobs = *jobsHolder;
    ControlOpContext context(processor, nullptr, facts, &jobs);

    const auto startDigest = [&](JobKind kind, const std::string& digest, std::shared_ptr<TaskState> taskState,
                                 std::shared_ptr<TestTask> taskToRun, bool repeatWithFailingPrepare = false) {
        ControlJobStart start;
        start.kind = kind;
        start.idempotency = {ControlJobIdempotency::ActiveDigest, std::string(), digest};
        if (repeatWithFailingPrepare) {
            start.prepare = [taskState](ControlOpContext&) -> Result<std::shared_ptr<ControlJobTask>> {
                ++taskState->prepareCalls;
                return controlOpError("INVALID_ARGUMENT", "prepare_should_not_run",
                                      "prepare ran on an idempotent repeat");
            };
        } else {
            start.prepare = [taskState, taskToRun](ControlOpContext&) -> Result<std::shared_ptr<ControlJobTask>> {
                ++taskState->prepareCalls;
                return std::shared_ptr<ControlJobTask>(taskToRun);
            };
        }
        return controlStartJob(context, std::move(start));
    };
    const auto jobIdOf = [](const Result<JsonValue>& result) {
        if (!result.ok())
            return std::string();
        const JsonValue* job = result.value().find("job");
        const JsonValue* id = job != nullptr ? job->find("jobId") : nullptr;
        return id != nullptr ? id->text() : std::string();
    };

    auto stateA = std::make_shared<TaskState>();
    auto taskA = std::make_shared<TestTask>(stateA, TaskOutcome::SucceedEmpty);
    taskA->lookup = BeginLookup{&jobs, JobKind::Export, "", "export-digest"};
    const auto first = startDigest(JobKind::Export, "export-digest", stateA, taskA);
    if (!check(first.ok(), "a fresh ActiveDigest job starts"))
        return;
    const std::string jobIdA = jobIdOf(first);
    check(stateA->beginSawJob && stateA->beginJobId == jobIdA,
          "begin sees the active job id only after registration");

    const auto repeated = startDigest(JobKind::Export, "export-digest", stateA, taskA, true);
    check(repeated.ok() && jobIdOf(repeated) == jobIdA,
          "the same kind and digest answers with the active job before prepare");
    check(stateA->prepareCalls == 1 && stateA->beginCalls == 1,
          "an active-digest repeat runs neither prepare nor begin");

    auto stateB = std::make_shared<TaskState>();
    auto taskB = std::make_shared<TestTask>(stateB, TaskOutcome::SucceedEmpty);
    const auto otherDigest = startDigest(JobKind::Export, "export-other", stateB, taskB);
    check(otherDigest.ok() && !jobIdOf(otherDigest).empty() && jobIdOf(otherDigest) != jobIdA,
          "another digest of the same kind starts a new job");

    auto stateSeed = std::make_shared<TaskState>();
    auto taskSeed = std::make_shared<TestTask>(stateSeed, TaskOutcome::SucceedEmpty);
    const auto otherKind = startDigest(JobKind::TimeGridSeed, "export-digest", stateSeed, taskSeed);
    check(otherKind.ok() && !jobIdOf(otherKind).empty() && jobIdOf(otherKind) != jobIdA,
          "the same digest of another kind starts a new job");

    runPendingJobSteps();

    auto stateTerminal = std::make_shared<TaskState>();
    auto taskTerminal = std::make_shared<TestTask>(stateTerminal, TaskOutcome::SucceedEmpty);
    taskTerminal->lookup = BeginLookup{&jobs, JobKind::Export, "", "export-digest"};
    const auto afterTerminal = startDigest(JobKind::Export, "export-digest", stateTerminal, taskTerminal);
    const std::string jobIdTerminal = jobIdOf(afterTerminal);
    check(afterTerminal.ok() && !jobIdTerminal.empty() && jobIdTerminal != jobIdA,
          "a terminal job no longer matches the active digest");
    check(stateTerminal->prepareCalls == 1 && stateTerminal->beginCalls == 1,
          "the new job runs prepare and begin once");
    check(stateTerminal->beginSawJob && stateTerminal->beginJobId == jobIdTerminal,
          "the new active job is visible to its task's begin");

    auto stateEmptyA = std::make_shared<TaskState>();
    auto taskEmptyA = std::make_shared<TestTask>(stateEmptyA, TaskOutcome::SucceedEmpty);
    const auto emptyDigestA = startDigest(JobKind::Export, "", stateEmptyA, taskEmptyA);
    auto stateEmptyB = std::make_shared<TaskState>();
    auto taskEmptyB = std::make_shared<TestTask>(stateEmptyB, TaskOutcome::SucceedEmpty);
    const auto emptyDigestB = startDigest(JobKind::Export, "", stateEmptyB, taskEmptyB);
    check(emptyDigestA.ok() && emptyDigestB.ok() && !jobIdOf(emptyDigestA).empty()
              && !jobIdOf(emptyDigestB).empty() && jobIdOf(emptyDigestA) != jobIdOf(emptyDigestB),
          "an empty digest never matches, even while the first empty-digest job is active");
    check(stateEmptyA->prepareCalls == 1 && stateEmptyB->prepareCalls == 1,
          "empty-digest starts always run prepare");
}

void testImportJobResultAndRetainedKey()
{
    ProcessorFixture fixture;
    auto& processor = fixture.processor;
    const auto limits = ControlLimits{};
    const auto facts = makeFacts(limits);
    auto jobsHolder = makeJobs(limits);
    auto& jobs = *jobsHolder;
    ControlOpContext context(processor, nullptr, facts, &jobs);

    ControlMethodTable table;
    registerControlMethods(table);
    const ControlMethod* method = table.find("import.start");
    if (!check(method != nullptr, "import.start is registered"))
        return;

    const juce::File missing =
        juce::File::getSpecialLocation(juce::File::tempDirectory)
            .getChildFile("OpenTuneControlJobSkeletonTests-missing.wav");
    missing.deleteFile();
    if (!check(!missing.exists(), "the missing test file does not exist"))
        return;
    const std::string path = missing.getFullPathName().toRawUTF8();

    const auto makeParams = [](const std::string& idempotencyKey, const std::string& filePath) {
        JsonValue item = JsonValue::object();
        item.appendMember("path", JsonValue::string(filePath));
        JsonValue items = JsonValue::array();
        items.append(std::move(item));
        JsonValue params = JsonValue::object();
        params.appendMember("items", std::move(items));
        params.appendMember("layout", JsonValue::string("single"));
        if (!idempotencyKey.empty())
            params.appendMember("idempotencyKey", JsonValue::string(idempotencyKey));
        return params;
    };
    const auto runImport = [&](const JsonValue& params) {
        std::shared_ptr<const void> parsed;
        std::string why;
        if (!method->parse(params, parsed, why))
            return Result<JsonValue>(Error(ErrorCode::InvalidParameter, why));
        return method->run(context, parsed.get());
    };

    const auto first = runImport(makeParams("import-key", path));
    if (!check(first.ok(), "import.start starts a job for a missing file"))
        return;
    auto expectedKeys = handedEnvelopeKeys();
    check(hasKeyOrder(first.value(), expectedKeys),
          "import.start returns the handedToJob envelope with its job ref last");
    const JsonValue* firstJob = first.value().find("job");
    const JsonValue* firstId = firstJob != nullptr ? firstJob->find("jobId") : nullptr;
    if (!check(firstId != nullptr && firstId->isString(), "import.start returns the job id"))
        return;
    check(hasString(firstJob->find("kind"), "import"), "the import job ref names the registered kind");
    check(hasString(firstJob->find("state"), "queued"), "a fresh import job is queued when handed out");
    const std::string jobId = firstId->text();

    const auto repeat = runImport(makeParams("import-key", path));
    if (check(repeat.ok(), "a repeated import.start with the same key answers with the retained job")) {
        const JsonValue* job = repeat.value().find("job");
        const JsonValue* id = job != nullptr ? job->find("jobId") : nullptr;
        check(hasString(id, jobId), "the repeated import.start returns the same job id");
        check(hasKeyOrder(repeat.value(), expectedKeys), "the idempotent repeat returns the handedToJob shape");
    }
    const auto reused = runImport(makeParams("import-key", path + ".other.wav"));
    if (check(!reused.ok(), "a repeated import key with other params is refused")) {
        const auto mapped = controlMapError(reused.error());
        check(mapped.kind == "INVALID_ARGUMENT" && mapped.reason == "idempotency_key_reused",
              "import.start maps a reused key to INVALID_ARGUMENT(idempotency_key_reused)");
        check(mapped.executed.has_value() && !*mapped.executed, "the reused-key error reports executed false");
    }

    runPendingJobSteps();

    JsonValue snapshot;
    if (check(jobs.get(jobId, snapshot) == ControlJobs::Lookup::Found, "the import job is retained")) {
        check(hasString(snapshot.find("state"), "succeeded"), "the import job succeeded with its per-item failure");
        const JsonValue* result = snapshot.find("result");
        auto expectedResultKeys = handedEnvelopeKeys();
        expectedResultKeys.push_back("items");
        expectedResultKeys.push_back("counts");
        expectedResultKeys.push_back("revealedTracks");
        if (check(result != nullptr && hasKeyOrder(*result, expectedResultKeys),
                  "the import result encodes the envelope first, then items, counts and revealedTracks"))
        {
            check(hasBoolean(result->find("applied"), true), "the failed import committed nothing and is applied");
            check(hasBoolean(result->find("noOp"), true), "an import that committed nothing is a no-op");
            const JsonValue* undo = result->find("undo");
            check(undo != nullptr && hasBoolean(undo->find("undoable"), false)
                      && hasString(undo->find("reason"), "no_op"),
                  "a no-op import has the no_op undo descriptor");
            check(result->find("job") != nullptr && result->find("job")->isNull(),
                  "the job's own result has a null job member");
            const JsonValue* items = result->find("items");
            if (check(items != nullptr && items->isArray() && items->size() == 1,
                      "the import result lists the failed item")) {
                const JsonValue& item = items->at(0);
                check(hasString(item.find("path"), path), "the failed item keeps its path");
                check(hasBoolean(item.find("imported"), false) && hasBoolean(item.find("trimmed"), false),
                      "the failed item is neither imported nor trimmed");
                const JsonValue* error = item.find("error");
                const JsonValue* data = error != nullptr ? error->find("data") : nullptr;
                check(data != nullptr && hasString(data->find("kind"), "NOT_FOUND")
                          && hasString(data->find("reason"), "file_not_found"),
                      "the missing file maps to NOT_FOUND(file_not_found)");
                check(data != nullptr && hasString(data->find("detail"), "the file does not exist"),
                      "the missing file item keeps the product error detail");
                check(data != nullptr && hasBoolean(data->find("executed"), false),
                      "the failed item reports executed false");
            }
            const JsonValue* counts = result->find("counts");
            if (check(counts != nullptr && counts->isObject(), "the import result carries counts")) {
                check(counts->find("requested") != nullptr && counts->find("requested")->asDouble() == 1.0
                          && counts->find("imported") != nullptr && counts->find("imported")->asDouble() == 0.0
                          && counts->find("failed") != nullptr && counts->find("failed")->asDouble() == 1.0
                          && counts->find("trimmed") != nullptr && counts->find("trimmed")->asDouble() == 0.0,
                      "the counts report one requested item that failed");
            }
            const JsonValue* revealed = result->find("revealedTracks");
            check(revealed != nullptr && revealed->isArray() && revealed->size() == 0,
                  "a failed import reveals no track");
        }
    }

    const auto afterTerminal = runImport(makeParams("import-key", path));
    if (check(afterTerminal.ok(), "a repeated import.start after the job is terminal succeeds")) {
        const JsonValue* job = afterTerminal.value().find("job");
        const JsonValue* id = job != nullptr ? job->find("jobId") : nullptr;
        check(hasString(id, jobId), "a terminal retained import job answers with the same job id");
        check(job != nullptr && hasString(job->find("state"), "succeeded"),
              "the terminal import job snapshot reports its state");
    }
    const auto afterTerminalReuse = runImport(makeParams("import-key", path + ".other.wav"));
    check(!afterTerminalReuse.ok()
              && controlMapError(afterTerminalReuse.error()).reason == "idempotency_key_reused",
          "a terminal import job still rejects a reused key with other params");
}

void testExportPrepareFailure()
{
    ProcessorFixture fixture;
    auto& processor = fixture.processor;
    const auto limits = ControlLimits{};
    const auto facts = makeFacts(limits);
    auto jobsHolder = makeJobs(limits);
    auto& jobs = *jobsHolder;
    ControlOpContext context(processor, nullptr, facts, &jobs);

    ControlMethodTable table;
    registerControlMethods(table);
    const ControlMethod* method = table.find("export.start");
    if (!check(method != nullptr, "export.start is registered"))
        return;

    const juce::File destination =
        juce::File::getSpecialLocation(juce::File::tempDirectory)
            .getChildFile("OpenTuneControlJobSkeletonTests-export.wav");
    destination.deleteFile();
    JsonValue params = JsonValue::object();
    params.appendMember("kind", JsonValue::string("master"));
    params.appendMember("path", JsonValue::string(destination.getFullPathName().toRawUTF8()));
    std::shared_ptr<const void> parsed;
    std::string why;
    if (!check(method->parse(params, parsed, why), "export.start accepts the params"))
        return;

    const auto result = method->run(context, parsed.get());
    if (check(!result.ok(), "export.start with an empty arrangement is refused at prepare")) {
        const auto mapped = controlMapError(result.error());
        check(mapped.kind == "INVALID_ARGUMENT" && mapped.reason == "nothing_to_export",
              "an empty export maps to INVALID_ARGUMENT(nothing_to_export)");
        check(mapped.detail == "the export holds no clip with audio", "the export refusal keeps its detail");
        check(mapped.executed.has_value() && !*mapped.executed, "the export prepare refusal reports executed false");
    }
    check(!processor.isExportBusy(), "a failed export prepare releases the export admission");
    check(!jobs.hasCancellableActiveKind("export") && !jobs.hasNonCancellableActiveKind("export"),
          "a refused export registers no job");
}

} // namespace

int main()
{
    testJobKindRegistryDefinitions();
    testQuitBusyPriorityAndSharedBusyBypass();
    testControlJobResultEncoding();
    testStartOrderingAndRefusals();
    testControlStartJobEntryErrors();
    testHandedToJobResultShape();
    testControlJobRunOutcomes();
    testRetainedKeyIdempotency();
    testActiveDigestIdempotency();
    testImportJobResultAndRetainedKey();
    testExportPrepareFailure();
    if (failures == 0)
        std::printf("ControlJobSkeleton tests passed.\n");
    return failures == 0 ? 0 : 1;
}

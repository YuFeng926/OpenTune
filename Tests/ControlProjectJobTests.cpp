// SPDX-License-Identifier: AGPL-3.0-or-later
#include "TestAssert.h"
#include "ProcessorFixture.h"

#include "Control/ContentHandles.h"
#include "Control/ControlJobs.h"
#include "Control/ControlJson.h"
#include "Control/ControlMessageThread.h"
#include "Control/ControlProtocol.h"
#include "Control/Ops/ExportOps.h"
#include "Control/Ops/OpsRegistry.h"
#include "Standalone/StandaloneMediaOperations.h"
#include "Standalone/StandaloneUiControl.h"
#include "Utils/AppPreferences.h"
#include "Utils/ProjectPersistence.h"
#include "Utils/ProjectSession.h"

#include <juce_core/juce_core.h>
#include <juce_events/juce_events.h>

#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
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

// ControlJobs advances only through the JUCE message queue: start() and worker wake callbacks post their
// AsyncUpdater tick before this queued stop, so one dispatch loop runs every pending job step and then ends
// on the stop message.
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

bool hasNumber(const JsonValue* member, double expected)
{
    return member != nullptr && member->isNumber()
        && OpenTune::TestSupport::nearlyEqual(member->asDouble(), expected, 1.0e-9);
}

// The write-envelope members of every handedToJob or committed result, in order.
std::vector<std::string> envelopeKeys()
{
    return {"applied", "noOp", "dryRun", "changes", "created", "removed", "idMap", "revisionDiff",
            "tokens",  "undo", "dirty", "ui",    "sideEffects", "warnings", "job", "nullReasons"};
}

const JsonValue* warningWithCode(const JsonValue& result, std::string_view code)
{
    const JsonValue* warnings = result.find("warnings");
    if (warnings == nullptr || !warnings->isArray())
        return nullptr;
    for (std::size_t i = 0; i < warnings->size(); ++i) {
        const JsonValue& warning = warnings->at(i);
        if (hasString(warning.find("code"), code))
            return &warning;
    }
    return nullptr;
}

std::string utf8PathOf(const juce::File& file)
{
    return file.getFullPathName().toStdString();
}

JsonValue pathParams(const std::string& path)
{
    JsonValue params = JsonValue::object();
    params.appendMember("path", JsonValue::string(path));
    return params;
}

JsonValue openParams(const std::string& path, bool discardUnsaved)
{
    JsonValue params = pathParams(path);
    params.appendMember("discardUnsaved", JsonValue::boolean(discardUnsaved));
    return params;
}

Result<JsonValue> callMethod(const ControlMethod* method, ControlOpContext& context, const JsonValue& params)
{
    if (method == nullptr)
        return Result<JsonValue>(Error(ErrorCode::InvalidParameter, "the method is not registered"));
    std::shared_ptr<const void> parsed;
    std::string why;
    if (!method->parse(params, parsed, why))
        return Result<JsonValue>(Error(ErrorCode::InvalidParameter, why));
    return method->run(context, parsed.get());
}

bool checkHandedProjectJobStart(const Result<JsonValue>& started, const char* kind, std::string& jobId)
{
    if (!check(started.ok(), "the project method starts a job"))
        return false;
    const JsonValue& value = started.value();
    check(hasKeyOrder(value, envelopeKeys()), "the handed project job result is the handedToJob envelope");
    check(hasBoolean(value.find("applied"), false), "a handed project job result is not applied");
    check(hasBoolean(value.find("noOp"), false), "a handed project job result is not a no-op");
    check(hasBoolean(value.find("dryRun"), false), "a handed project job result is not a dry run");
    check(value.find("undo") != nullptr && value.find("undo")->isNull(), "the handed project job result has undo null");
    const JsonValue* job = value.find("job");
    if (!check(job != nullptr && hasKeyOrder(*job, {"jobId", "kind", "state"}),
               "the handed project job result carries the job ref"))
        return false;
    check(hasString(job->find("kind"), kind), "the job ref names the project job kind");
    check(hasString(job->find("state"), "queued"), "a fresh project job is queued when it is handed out");
    const JsonValue* id = job->find("jobId");
    if (!check(id != nullptr && id->isString() && !id->text().empty(), "the job ref carries the job id"))
        return false;
    jobId = id->text();
    return true;
}

struct TempWorkspace
{
    TempWorkspace()
        : directory(juce::File::getCurrentWorkingDirectory()
                        .getChildFile("OpenTuneControlProjectJob-" + juce::Uuid().toString()))
    {
        directory.createDirectory();
    }

    ~TempWorkspace() { directory.deleteRecursively(); }

    AppPreferences::StorageOptions storageOptions() const
    {
        AppPreferences::StorageOptions options;
        options.applicationName = "OpenTuneControlProjectJobTests";
        options.settingsDirectory = directory;
        options.fileName = "app-preferences.settings";
        return options;
    }

    juce::File directory;
};

/**
 * Single-thread pool whose only thread is occupied by a gate job until open() is called. Any project job
 * queued in the meantime cannot run, which makes the in-flight state deterministic without sleeps.
 */
class GatedWorkerPool
{
public:
    GatedWorkerPool()
    {
        pool_.addJob([this] {
            std::unique_lock<std::mutex> lock(mutex_);
            held_ = true;
            condition_.notify_all();
            condition_.wait(lock, [this] { return opened_; });
        });

        std::unique_lock<std::mutex> lock(mutex_);
        condition_.wait(lock, [this] { return held_; });
    }

    ~GatedWorkerPool() { open(); }

    juce::ThreadPool& pool() noexcept { return pool_; }

    void open()
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            opened_ = true;
        }
        condition_.notify_all();
    }

    /** Opens the gate and waits until all work queued before this call (and the sentinel behind it) ran. */
    void openAndWaitForQueuedWork()
    {
        struct Sentinel
        {
            std::mutex mutex;
            std::condition_variable condition;
            bool signaled = false;
        };
        auto sentinel = std::make_shared<Sentinel>();
        pool_.addJob([sentinel] {
            std::lock_guard<std::mutex> lock(sentinel->mutex);
            sentinel->signaled = true;
            sentinel->condition.notify_all();
        });
        open();
        std::unique_lock<std::mutex> lock(sentinel->mutex);
        sentinel->condition.wait(lock, [&sentinel] { return sentinel->signaled; });
    }

private:
    std::mutex mutex_;
    std::condition_variable condition_;
    bool held_ = false;
    bool opened_ = false;
    juce::ThreadPool pool_{1};
};

/** The editor bridge as the project jobs see it: a real project session, worker pool and hook counters. */
class TestBridge final : public StandaloneUiControl
{
public:
    TestBridge(OpenTuneAudioProcessor& processor, const AppPreferences::StorageOptions& preferencesOptions,
               juce::ThreadPool& pool)
        : preferences_(preferencesOptions)
        , session_(processor, preferences_)
        , pool_(pool)
    {
    }

    ProjectSession& session() noexcept { return session_; }

    std::optional<StandaloneUiControl::ProjectInfo> projectInfo() const override
    {
        StandaloneUiControl::ProjectInfo info;
        if (session_.hasProjectPath())
            info.projectPath = session_.getCurrentProjectFile().getFullPathName().toStdString();
        info.dirty = session_.isDirty();
        return info;
    }

    std::optional<StandaloneUiControl::BusyState> queryBusy() const override
    {
        StandaloneUiControl::BusyState state;
        state.operationRunning = operationRunning_;
        return state;
    }

    ProjectSession* projectSession() override { return &session_; }
    juce::ThreadPool* projectWorkerPool() override { return &pool_; }
    void settlePendingProjectEdits() override { ++settleCalls; }
    void onProjectSaved() override { ++savedCalls; }
    void onProjectReloaded() override { ++reloadedCalls; }

    void setProjectOperationRunning(bool running) override
    {
        operationRunning_ = running;
        if (running)
            ++runningSetCalls;
        else
            ++runningClearCalls;
        busyHistory.push_back(running);
    }

    void resetCounts()
    {
        settleCalls = 0;
        savedCalls = 0;
        reloadedCalls = 0;
        runningSetCalls = 0;
        runningClearCalls = 0;
        busyHistory.clear();
    }

    bool operationRunning() const noexcept { return operationRunning_; }

    int settleCalls = 0;
    int savedCalls = 0;
    int reloadedCalls = 0;
    int runningSetCalls = 0;
    int runningClearCalls = 0;
    std::vector<bool> busyHistory;

private:
    AppPreferences preferences_;
    ProjectSession session_;
    juce::ThreadPool& pool_;
    bool operationRunning_ = false;
};

bool bridgeBusy(TestBridge& bridge)
{
    const auto busy = bridge.queryBusy();
    return busy.has_value() && busy->operationRunning;
}

struct JobHarness
{
    ProcessorFixture fixture;
    TempWorkspace workspace;
    ControlMessageThread messageThread;
    GatedWorkerPool workers;
    ControlLimits limits;
    TestBridge bridge;
    ControlJobs jobs;
    ControlInstanceFacts facts;
    StandaloneUiControl* currentBridge = nullptr;
    ControlMethodTable table;

    JobHarness()
        : bridge(fixture.processor, workspace.storageOptions(), workers.pool())
        , jobs(limits, messageThread.handle())
    {
        jobs.setInstanceShort(controlInstanceShort(kInstanceId));
        facts = makeFacts(limits);
        currentBridge = &bridge;
        registerControlMethods(table);
    }

    ~JobHarness()
    {
        jobs.stop();
        messageThread.stop();
    }

    ControlOpContext makeContext()
    {
        return ControlOpContext(fixture.processor, currentBridge, facts, &jobs,
                                [this] { return currentBridge; });
    }

    const ControlMethod* method(const char* name) const { return table.find(name); }
};

/** Writes an empty project and makes it the session's clean current file, without a Control job. */
bool seedSavedProject(JobHarness& harness, const juce::File& target)
{
    if (!ProjectPersistence().writeProjectFile(ProjectSnapshot{}, target))
        return false;
    auto& session = harness.bridge.session();
    session.markDirty();
    auto task = session.prepareSave(target, ProjectSession::SaveTask::Mode::Save);
    session.commitSave(target, ProjectSession::SaveTask::Mode::Save, task.dirtyGeneration);
    return session.hasProjectPath() && session.getCurrentProjectFile() == target && !session.isDirty();
}

void checkJobFailedWithInternal(const JsonValue& snapshot)
{
    check(hasString(snapshot.find("state"), "failed"), "the detached project job ends failed");
    const JsonValue* error = snapshot.find("error");
    const JsonValue* data = error != nullptr ? error->find("data") : nullptr;
    check(data != nullptr && hasString(data->find("kind"), "INTERNAL"),
          "the detached project job fails with INTERNAL");
    check(data != nullptr && (data->find("reason") == nullptr || hasString(data->find("reason"), "")),
          "the detached project job failure carries no reason");
    check(data != nullptr && hasString(data->find("detail"), "the editor's project session is gone"),
          "the detached project job failure names the gone session");
    check(data != nullptr && hasBoolean(data->find("executed"), false),
          "the detached project job failure reports executed false");
}

void testExportSuccessResultFieldOrder()
{
    ProcessorFixture fixture;
    const auto limits = ControlLimits{};
    const auto facts = makeFacts(limits);
    ControlOpContext context(fixture.processor, nullptr, facts, nullptr);

    StandaloneMediaOperations::ExportWavInfo info;
    info.channelCount = 2;
    info.sampleRateHz = 48000.0;
    info.frameCount = 96000;
    info.sampleFormat = "float32";
    JsonValue contents = JsonValue::array();
    contents.append(JsonValue::object());
    JsonValue dryContents = JsonValue::array();
    JsonValue processing = JsonValue::object();
    processing.appendMember("bpm", JsonValue::integer(120));

    ControlJobResult result = controlExportSuccessResult(
        context, "/tmp/open-tune-export.wav", info, 1.25, std::move(contents), std::move(dryContents), std::move(processing));
    const JsonValue encoded = std::move(result).encode();

    auto expectedKeys = envelopeKeys();
    expectedKeys.push_back("path");
    expectedKeys.push_back("sampleRateHz");
    expectedKeys.push_back("channelCount");
    expectedKeys.push_back("sampleFormat");
    expectedKeys.push_back("durationSec");
    expectedKeys.push_back("startTimelineSec");
    expectedKeys.push_back("contents");
    expectedKeys.push_back("dryContents");
    expectedKeys.push_back("processing");
    if (!check(hasKeyOrder(encoded, expectedKeys),
               "the export success result encodes the envelope first, then the export fields in protocol order"))
        return;

    check(hasBoolean(encoded.find("applied"), true), "the export success result is applied");
    check(hasBoolean(encoded.find("noOp"), false), "the export success result is not a no-op");
    check(hasBoolean(encoded.find("dryRun"), false), "the export success result is not a dry run");
    check(encoded.find("job") != nullptr && encoded.find("job")->isNull(),
          "the export success result has a null job member");
    const JsonValue* nullReasons = encoded.find("nullReasons");
    check(nullReasons != nullptr && hasString(nullReasons->find("ui"), "no_editor"),
          "without an editor the export success result reports ui null with no_editor");
    const JsonValue* undo = encoded.find("undo");
    check(undo != nullptr && hasBoolean(undo->find("undoable"), false)
              && hasString(undo->find("reason"), "no_upstream_undo")
              && undo->find("revert") != nullptr && undo->find("revert")->isNull(),
          "the export success result has the no_upstream_undo undo descriptor");
    const JsonValue* irreversible = warningWithCode(encoded, "IRREVERSIBLE");
    if (check(irreversible != nullptr, "the export success result carries the IRREVERSIBLE warning")) {
        const JsonValue* subject = irreversible->find("subject");
        check(subject != nullptr && subject->isNull(), "the export IRREVERSIBLE warning has no subject");
    }
    check(hasString(encoded.find("path"), "/tmp/open-tune-export.wav"), "the export report keeps the output path");
    check(hasNumber(encoded.find("sampleRateHz"), 48000.0), "the export report keeps the sample rate");
    check(hasNumber(encoded.find("channelCount"), 2.0), "the export report keeps the channel count");
    check(hasString(encoded.find("sampleFormat"), "float32"), "the export report keeps the sample format");
    check(hasNumber(encoded.find("durationSec"), 2.0), "the export report derives durationSec from frames and rate");
    check(hasNumber(encoded.find("startTimelineSec"), 1.25), "the export report keeps the start timeline position");
    const JsonValue* reportContents = encoded.find("contents");
    check(reportContents != nullptr && reportContents->isArray() && reportContents->size() == 1,
          "the export report keeps contents");
    const JsonValue* reportDryContents = encoded.find("dryContents");
    check(reportDryContents != nullptr && reportDryContents->isArray() && reportDryContents->size() == 0,
          "the export report keeps dryContents");
    const JsonValue* reportProcessing = encoded.find("processing");
    check(reportProcessing != nullptr && reportProcessing->isObject()
              && hasNumber(reportProcessing->find("bpm"), 120.0),
          "the export report keeps processing");
}

void testSaveAsCommitsThroughJob()
{
    JobHarness harness;
    auto& bridge = harness.bridge;
    bridge.session().markDirty();

    const juce::File target = harness.workspace.directory.getChildFile("saved.otproj");
    const auto* method = harness.method("project.saveAs");
    if (!check(method != nullptr, "project.saveAs is registered"))
        return;
    auto context = harness.makeContext();
    const auto started = callMethod(method, context, pathParams(utf8PathOf(target)));
    std::string jobId;
    if (!checkHandedProjectJobStart(started, "projectSave", jobId))
        return;

    check(bridge.settleCalls == 1, "project.saveAs settles pending edits once before snapshotting");
    check(bridge.operationRunning() && bridgeBusy(bridge), "project.saveAs sets the project operation busy flag");
    check(bridge.runningSetCalls == 1 && bridge.runningClearCalls == 0,
          "project.saveAs begins the busy flag once and has not released it yet");
    check(bridge.savedCalls == 0 && bridge.reloadedCalls == 0, "project.saveAs has not completed yet");
    JsonValue queuedSnapshot;
    if (check(harness.jobs.get(jobId, queuedSnapshot) == ControlJobs::Lookup::Found, "the saveAs job is registered")) {
        check(hasString(queuedSnapshot.find("kind"), "projectSave"), "the saveAs job has the projectSave kind");
        check(hasString(queuedSnapshot.find("state"), "queued"), "the fresh saveAs job is queued");
        check(hasBoolean(queuedSnapshot.find("cancellable"), false), "a projectSave job is not cancellable");
    }
    check(!target.existsAsFile(), "the worker cannot write the target while the pool is held");

    harness.workers.openAndWaitForQueuedWork();
    check(target.existsAsFile(), "the worker writes the target project file");
    runPendingJobSteps();

    JsonValue snapshot;
    if (check(harness.jobs.get(jobId, snapshot) == ControlJobs::Lookup::Found, "the saveAs job is retained")) {
        check(hasString(snapshot.find("state"), "succeeded"), "the saveAs job succeeds");
        check(snapshot.find("error") != nullptr && snapshot.find("error")->isNull(),
              "a succeeded saveAs job has a null error");
        const JsonValue* result = snapshot.find("result");
        auto expectedKeys = envelopeKeys();
        expectedKeys.push_back("path");
        expectedKeys.push_back("sizeBytes");
        if (check(result != nullptr && hasKeyOrder(*result, expectedKeys),
                  "the saveAs result encodes the envelope first, then path and sizeBytes")) {
            check(hasBoolean(result->find("applied"), true), "the committed saveAs result is applied");
            check(hasBoolean(result->find("noOp"), false), "the committed saveAs result is not a no-op");
            check(hasBoolean(result->find("dryRun"), false), "the committed saveAs result is not a dry run");
            check(result->find("job") != nullptr && result->find("job")->isNull(),
                  "the saveAs job's own result has a null job member");
            check(hasString(result->find("path"), utf8PathOf(target)), "the saveAs result reports the written file");
            check(result->find("sizeBytes") != nullptr
                      && hasNumber(result->find("sizeBytes"), static_cast<double>(target.getSize())),
                  "the saveAs result reports the written file size");
            const JsonValue* dirty = result->find("dirty");
            check(dirty != nullptr && hasBoolean(dirty->find("before"), true)
                      && hasBoolean(dirty->find("after"), false),
                  "the saveAs result records the cleared dirty flag");
            const JsonValue* changes = result->find("changes");
            if (check(changes != nullptr && changes->isArray() && changes->size() == 1,
                      "the saveAs result records the project path change")) {
                const JsonValue& change = changes->at(0);
                check(hasString(change.find("entity"), "project"), "the path change is a project change");
                const JsonValue* fields = change.find("fields");
                const JsonValue* pathField = fields != nullptr ? fields->find("path") : nullptr;
                check(pathField != nullptr && pathField->find("before") != nullptr
                          && pathField->find("before")->isNull()
                          && hasString(pathField->find("after"), utf8PathOf(target)),
                      "the path change goes from null to the saved file");
            }
            const JsonValue* irreversible = warningWithCode(*result, "IRREVERSIBLE");
            if (check(irreversible != nullptr, "the saveAs result carries the IRREVERSIBLE warning")) {
                const JsonValue* subject = irreversible->find("subject");
                check(subject != nullptr && subject->isObject()
                          && hasString(subject->find("singleton"), "project"),
                      "the saveAs IRREVERSIBLE warning has the project subject");
            }
            check(warningWithCode(*result, "NOT_SAVED_IN_PROJECT") != nullptr,
                  "the saveAs result warns about state the project file does not hold");
            const JsonValue* undo = result->find("undo");
            check(undo != nullptr && hasBoolean(undo->find("undoable"), false)
                      && hasString(undo->find("reason"), "no_upstream_undo")
                      && undo->find("revert") != nullptr && undo->find("revert")->isNull(),
                  "the saveAs result is not undoable and has no revert recipe");
        }
    }

    check(bridge.session().hasProjectPath() && bridge.session().getCurrentProjectFile() == target,
          "the session takes the saved file as its project path");
    check(!bridge.session().isDirty(), "the session is clean after the save");
    check(bridge.savedCalls == 1, "project.saveAs notifies onProjectSaved once");
    check(bridge.reloadedCalls == 0, "project.saveAs does not notify onProjectReloaded");
    check(bridge.settleCalls == 1, "project.saveAs settles pending edits only once");
    check(!bridge.operationRunning() && !bridgeBusy(bridge), "the project operation busy flag is released");
    check(bridge.runningSetCalls == 1 && bridge.runningClearCalls == 1,
          "project.saveAs clears the busy flag once after setting it once");
    check(bridge.busyHistory == std::vector<bool>{true, false},
          "the busy flag goes true on begin and false on completion");
}

void testSaveCommitsThroughJob()
{
    JobHarness harness;
    auto& bridge = harness.bridge;
    const juce::File projectFile = harness.workspace.directory.getChildFile("existing.otproj");
    if (!check(seedSavedProject(harness, projectFile), "the seeded project is current"))
        return;

    bridge.resetCounts();
    bridge.session().markDirty();
    const auto* method = harness.method("project.save");
    if (!check(method != nullptr, "project.save is registered"))
        return;
    auto context = harness.makeContext();
    const auto started = callMethod(method, context, JsonValue::object());
    std::string jobId;
    if (!checkHandedProjectJobStart(started, "projectSave", jobId))
        return;
    check(bridge.settleCalls == 1, "project.save settles pending edits once before snapshotting");
    check(bridge.operationRunning() && bridgeBusy(bridge), "project.save sets the project operation busy flag");
    check(bridge.runningSetCalls == 1 && bridge.runningClearCalls == 0,
          "project.save has not cleared the busy flag yet");
    check(bridge.savedCalls == 0 && bridge.reloadedCalls == 0, "project.save has not completed yet");
    JsonValue queuedSnapshot;
    if (check(harness.jobs.get(jobId, queuedSnapshot) == ControlJobs::Lookup::Found, "the save job is registered")) {
        check(hasString(queuedSnapshot.find("kind"), "projectSave"), "the save job has the projectSave kind");
        check(hasString(queuedSnapshot.find("state"), "queued"), "the fresh save job is queued");
        check(hasBoolean(queuedSnapshot.find("cancellable"), false), "a projectSave job is not cancellable");
    }

    harness.workers.openAndWaitForQueuedWork();
    runPendingJobSteps();

    JsonValue snapshot;
    if (check(harness.jobs.get(jobId, snapshot) == ControlJobs::Lookup::Found, "the save job is retained")) {
        check(hasString(snapshot.find("state"), "succeeded"), "the save job succeeds");
        const JsonValue* result = snapshot.find("result");
        auto expectedKeys = envelopeKeys();
        expectedKeys.push_back("path");
        expectedKeys.push_back("sizeBytes");
        if (check(result != nullptr && hasKeyOrder(*result, expectedKeys),
                  "the save result encodes the envelope first, then path and sizeBytes")) {
            check(hasBoolean(result->find("applied"), true), "the committed save result is applied");
            check(hasBoolean(result->find("noOp"), false), "the committed save result is not a no-op");
            check(result->find("job") != nullptr && result->find("job")->isNull(),
                  "the save job's own result has a null job member");
            check(hasString(result->find("path"), utf8PathOf(projectFile)),
                  "project.save reports the unchanged project path");
            check(hasNumber(result->find("sizeBytes"), static_cast<double>(projectFile.getSize())),
                  "the save result reports the written file size");
            const JsonValue* changes = result->find("changes");
            check(changes != nullptr && changes->isArray() && changes->size() == 0,
                  "saving to the session's own path records no path change");
            const JsonValue* dirty = result->find("dirty");
            check(dirty != nullptr && hasBoolean(dirty->find("before"), true)
                      && hasBoolean(dirty->find("after"), false),
                  "the save result records the cleared dirty flag");
            const JsonValue* irreversible = warningWithCode(*result, "IRREVERSIBLE");
            if (check(irreversible != nullptr, "the save result carries the IRREVERSIBLE warning")) {
                const JsonValue* subject = irreversible->find("subject");
                check(subject != nullptr && subject->isObject()
                          && hasString(subject->find("singleton"), "project"),
                      "the save IRREVERSIBLE warning has the project subject");
            }
            check(warningWithCode(*result, "NOT_SAVED_IN_PROJECT") != nullptr,
                  "the save result warns about state the project file does not hold");
        }
    }

    check(bridge.session().hasProjectPath() && bridge.session().getCurrentProjectFile() == projectFile,
          "project.save leaves the project path unchanged");
    check(!bridge.session().isDirty(), "the session is clean after the save");
    check(bridge.savedCalls == 1, "project.save notifies onProjectSaved once");
    check(bridge.reloadedCalls == 0, "project.save does not notify onProjectReloaded");
    check(bridge.settleCalls == 1, "project.save settles pending edits only once");
    check(!bridge.operationRunning() && !bridgeBusy(bridge), "the project operation busy flag is released");
    check(bridge.runningSetCalls == 1 && bridge.runningClearCalls == 1,
          "project.save clears the busy flag once after setting it once");
    check(bridge.busyHistory == std::vector<bool>{true, false},
          "the busy flag goes true on begin and false on completion");
}

void testSaveCopyKeepsSessionAndSkipsSavedHook()
{
    JobHarness harness;
    auto& bridge = harness.bridge;
    const juce::File projectFile = harness.workspace.directory.getChildFile("source.otproj");
    if (!check(seedSavedProject(harness, projectFile), "the seeded project is current"))
        return;

    bridge.resetCounts();
    bridge.session().markDirty();
    const juce::File copyTarget = harness.workspace.directory.getChildFile("copy.otproj");
    const auto* method = harness.method("project.saveCopy");
    if (!check(method != nullptr, "project.saveCopy is registered"))
        return;
    auto context = harness.makeContext();
    const auto started = callMethod(method, context, pathParams(utf8PathOf(copyTarget)));
    std::string jobId;
    if (!checkHandedProjectJobStart(started, "projectCopy", jobId))
        return;
    check(bridge.settleCalls == 1, "project.saveCopy settles pending edits once before snapshotting");
    check(bridge.operationRunning() && bridgeBusy(bridge), "project.saveCopy sets the project operation busy flag");
    check(bridge.runningSetCalls == 1 && bridge.runningClearCalls == 0,
          "project.saveCopy has not cleared the busy flag yet");
    check(bridge.savedCalls == 0 && bridge.reloadedCalls == 0, "project.saveCopy has not completed yet");
    JsonValue queuedSnapshot;
    if (check(harness.jobs.get(jobId, queuedSnapshot) == ControlJobs::Lookup::Found, "the copy job is registered")) {
        check(hasString(queuedSnapshot.find("kind"), "projectCopy"), "the copy job has the projectCopy kind");
        check(hasString(queuedSnapshot.find("state"), "queued"), "the fresh copy job is queued");
        check(hasBoolean(queuedSnapshot.find("cancellable"), false), "a projectCopy job is not cancellable");
    }

    harness.workers.openAndWaitForQueuedWork();
    check(copyTarget.existsAsFile(), "the worker writes the copy target");
    runPendingJobSteps();

    JsonValue snapshot;
    if (check(harness.jobs.get(jobId, snapshot) == ControlJobs::Lookup::Found, "the copy job is retained")) {
        check(hasString(snapshot.find("state"), "succeeded"), "the copy job succeeds");
        const JsonValue* result = snapshot.find("result");
        auto expectedKeys = envelopeKeys();
        expectedKeys.push_back("path");
        expectedKeys.push_back("sizeBytes");
        expectedKeys.push_back("projectPath");
        expectedKeys.push_back("projectDirty");
        if (check(result != nullptr && hasKeyOrder(*result, expectedKeys),
                  "the copy result encodes the envelope first, then path, sizeBytes, projectPath and projectDirty")) {
            check(hasBoolean(result->find("applied"), true), "the committed copy result is applied");
            check(hasBoolean(result->find("noOp"), false), "the committed copy result is not a no-op");
            check(result->find("job") != nullptr && result->find("job")->isNull(),
                  "the copy job's own result has a null job member");
            check(hasString(result->find("path"), utf8PathOf(copyTarget)), "the copy result reports the written copy");
            check(hasNumber(result->find("sizeBytes"), static_cast<double>(copyTarget.getSize())),
                  "the copy result reports the written copy size");
            check(hasString(result->find("projectPath"), utf8PathOf(projectFile)),
                  "the copy result reports the unchanged project path");
            check(hasBoolean(result->find("projectDirty"), true),
                  "the copy result reports the unchanged dirty flag");
            const JsonValue* changes = result->find("changes");
            check(changes != nullptr && changes->isArray() && changes->size() == 0,
                  "a copy changes no project state and records no change");
            const JsonValue* dirty = result->find("dirty");
            check(dirty != nullptr && hasBoolean(dirty->find("before"), true)
                      && hasBoolean(dirty->find("after"), true),
                  "the copy result keeps the dirty flag true before and after");
            const JsonValue* irreversible = warningWithCode(*result, "IRREVERSIBLE");
            if (check(irreversible != nullptr, "a copy carries the IRREVERSIBLE warning")) {
                const JsonValue* subject = irreversible->find("subject");
                check(subject != nullptr && subject->isNull(), "the copy IRREVERSIBLE warning has no subject");
            }
            const JsonValue* notSaved = warningWithCode(*result, "NOT_SAVED_IN_PROJECT");
            check(notSaved != nullptr && notSaved->find("subject") != nullptr
                      && notSaved->find("subject")->isNull(),
                  "the copy warns without a subject about state the project file does not hold");
            const JsonValue* undo = result->find("undo");
            check(undo != nullptr && hasBoolean(undo->find("undoable"), false)
                      && hasString(undo->find("reason"), "no_upstream_undo")
                      && undo->find("revert") != nullptr && undo->find("revert")->isNull(),
                  "the copy result is not undoable and has no revert recipe");
        }
    }

    check(bridge.session().hasProjectPath() && bridge.session().getCurrentProjectFile() == projectFile,
          "project.saveCopy leaves the project path unchanged");
    check(bridge.session().isDirty(), "project.saveCopy leaves the dirty flag unchanged");
    check(bridge.savedCalls == 0, "project.saveCopy does not notify onProjectSaved");
    check(bridge.reloadedCalls == 0, "project.saveCopy does not notify onProjectReloaded");
    check(bridge.settleCalls == 1, "project.saveCopy settles pending edits only once");
    check(!bridge.operationRunning() && !bridgeBusy(bridge), "the project operation busy flag is released");
    check(bridge.runningSetCalls == 1 && bridge.runningClearCalls == 1,
          "project.saveCopy clears the busy flag once after setting it once");
    check(bridge.busyHistory == std::vector<bool>{true, false},
          "the busy flag goes true on begin and false on completion");
}

void testOpenCommitsThroughJob()
{
    JobHarness harness;
    auto& bridge = harness.bridge;
    const juce::File previousFile = harness.workspace.directory.getChildFile("previous.otproj");
    if (!check(seedSavedProject(harness, previousFile), "the seeded project is current"))
        return;

    bridge.resetCounts();
    const juce::File target = harness.workspace.directory.getChildFile("opened.otproj");
    if (!check(ProjectPersistence().writeProjectFile(ProjectSnapshot{}, target) && target.existsAsFile(),
               "the target project file is written"))
        return;

    const auto* method = harness.method("project.open");
    if (!check(method != nullptr, "project.open is registered"))
        return;
    auto context = harness.makeContext();
    const auto started = callMethod(method, context, openParams(utf8PathOf(target), false));
    std::string jobId;
    if (!checkHandedProjectJobStart(started, "projectOpen", jobId))
        return;
    check(bridge.settleCalls == 1, "project.open settles pending edits once before admission");
    check(bridge.operationRunning() && bridgeBusy(bridge), "project.open sets the project operation busy flag");
    check(bridge.runningSetCalls == 1 && bridge.runningClearCalls == 0,
          "project.open has not cleared the busy flag yet");
    check(bridge.savedCalls == 0 && bridge.reloadedCalls == 0, "project.open has not completed yet");
    JsonValue queuedSnapshot;
    if (check(harness.jobs.get(jobId, queuedSnapshot) == ControlJobs::Lookup::Found, "the open job is registered")) {
        check(hasString(queuedSnapshot.find("kind"), "projectOpen"), "the open job has the projectOpen kind");
        check(hasString(queuedSnapshot.find("state"), "queued"), "the fresh open job is queued");
        check(hasBoolean(queuedSnapshot.find("cancellable"), true), "a projectOpen job is cancellable");
    }

    harness.workers.openAndWaitForQueuedWork();
    runPendingJobSteps();

    JsonValue snapshot;
    if (check(harness.jobs.get(jobId, snapshot) == ControlJobs::Lookup::Found, "the open job is retained")) {
        check(hasString(snapshot.find("state"), "succeeded"), "the open job succeeds");
        const JsonValue* result = snapshot.find("result");
        auto expectedKeys = envelopeKeys();
        expectedKeys.push_back("path");
        expectedKeys.push_back("previous");
        expectedKeys.push_back("restored");
        expectedKeys.push_back("skipped");
        expectedKeys.push_back("historyCleared");
        expectedKeys.push_back("omittedCount");
        if (check(result != nullptr && hasKeyOrder(*result, expectedKeys),
                  "the open result encodes the envelope first, then path, previous, restored, skipped, "
                  "historyCleared and omittedCount")) {
            check(hasBoolean(result->find("applied"), true), "the committed open result is applied");
            check(hasBoolean(result->find("noOp"), false), "the committed open result is not a no-op");
            check(result->find("job") != nullptr && result->find("job")->isNull(),
                  "the open job's own result has a null job member");
            check(hasString(result->find("path"), utf8PathOf(target)), "the open result reports the opened file");
            const JsonValue* changes = result->find("changes");
            if (check(changes != nullptr && changes->isArray() && changes->size() == 1,
                      "the open result records the project path change")) {
                const JsonValue& change = changes->at(0);
                check(hasString(change.find("entity"), "project"), "the open path change is a project change");
                const JsonValue* fields = change.find("fields");
                const JsonValue* pathField = fields != nullptr ? fields->find("path") : nullptr;
                check(pathField != nullptr && hasString(pathField->find("before"), utf8PathOf(previousFile))
                          && hasString(pathField->find("after"), utf8PathOf(target)),
                      "the open path change goes from the previous file to the opened file");
            }
            const JsonValue* previous = result->find("previous");
            if (check(previous != nullptr && hasKeyOrder(*previous, {"path", "dirty", "discarded"}),
                      "the previous member has its encoded shape")) {
                check(hasString(previous->find("path"), utf8PathOf(previousFile)),
                      "previous.path is the replaced project file");
                check(hasBoolean(previous->find("dirty"), false), "previous.dirty was false");
                check(hasBoolean(previous->find("discarded"), false), "previous.discarded was false");
            }
            const JsonValue* restored = result->find("restored");
            if (check(restored != nullptr
                          && hasKeyOrder(*restored, {"placementCount", "contentCount", "visibleTrackCount"}),
                      "the restored member has its encoded shape")) {
                check(hasNumber(restored->find("placementCount"), 0.0), "the empty project restores no placements");
                check(hasNumber(restored->find("contentCount"), 0.0), "the empty project restores no contents");
                const JsonValue* visible = restored->find("visibleTrackCount");
                check(visible != nullptr && visible->isNumber() && visible->asDouble() >= 1.0,
                      "the restored visibleTrackCount is a positive number");
            }
            const JsonValue* skipped = result->find("skipped");
            if (check(skipped != nullptr && hasKeyOrder(*skipped, {"media", "placementCount"}),
                      "the skipped member has its encoded shape")) {
                const JsonValue* media = skipped->find("media");
                check(media != nullptr && media->isArray() && media->size() == 0,
                      "the empty project skips no media");
                check(hasNumber(skipped->find("placementCount"), 0.0),
                      "the empty project skips no placements");
            }
            const JsonValue* cleared = result->find("historyCleared");
            if (check(cleared != nullptr && hasKeyOrder(*cleared, {"undoCount", "redoCount"}),
                      "the historyCleared member has its encoded shape")) {
                const JsonValue* undoCount = cleared->find("undoCount");
                const JsonValue* redoCount = cleared->find("redoCount");
                check(undoCount != nullptr && undoCount->isNumber() && undoCount->asDouble() >= 0.0,
                      "historyCleared.undoCount is a non-negative number");
                check(redoCount != nullptr && redoCount->isNumber() && redoCount->asDouble() >= 0.0,
                      "historyCleared.redoCount is a non-negative number");
            }
            const JsonValue* omitted = result->find("omittedCount");
            if (check(omitted != nullptr && hasKeyOrder(*omitted, {"created", "removed"}),
                      "the omittedCount member has its encoded shape")) {
                check(hasNumber(omitted->find("created"), 0.0), "the empty project omits no created entries");
                check(hasNumber(omitted->find("removed"), 0.0), "the empty project omits no removed entries");
            }
            const JsonValue* undo = result->find("undo");
            if (check(undo != nullptr && hasBoolean(undo->find("undoable"), false)
                          && hasString(undo->find("reason"), "no_upstream_undo"),
                      "the open result has the no_upstream_undo undo descriptor")) {
                const JsonValue* revert = undo->find("revert");
                if (check(revert != nullptr && revert->isObject()
                              && hasString(revert->find("method"), "project.open"),
                          "an open of a clean project carries the project.open revert recipe")) {
                    const JsonValue* params = revert->find("params");
                    check(params != nullptr && hasString(params->find("path"), utf8PathOf(previousFile)),
                          "the revert recipe names the previous project file");
                }
            }
            check(warningWithCode(*result, "IRREVERSIBLE") == nullptr,
                  "an open with a revert recipe is not marked IRREVERSIBLE");
        }
    }

    check(bridge.session().hasProjectPath() && bridge.session().getCurrentProjectFile() == target,
          "the session switches to the opened project file");
    check(!bridge.session().isDirty(), "the session is clean after the open");
    check(bridge.reloadedCalls == 1, "project.open notifies onProjectReloaded once");
    check(bridge.savedCalls == 0, "project.open does not notify onProjectSaved");
    check(bridge.settleCalls == 1, "project.open settles pending edits only once");
    check(!bridge.operationRunning() && !bridgeBusy(bridge), "the project operation busy flag is released");
    check(bridge.runningSetCalls == 1 && bridge.runningClearCalls == 1,
          "project.open clears the busy flag once after setting it once");
    check(bridge.busyHistory == std::vector<bool>{true, false},
          "the busy flag goes true on begin and false on completion");
}

void testOpenCancelWhileWorkerHeld()
{
    JobHarness harness;
    auto& bridge = harness.bridge;
    bridge.session().markDirty();

    const juce::File target = harness.workspace.directory.getChildFile("cancelled-open.otproj");
    if (!check(ProjectPersistence().writeProjectFile(ProjectSnapshot{}, target) && target.existsAsFile(),
               "the target project file is written"))
        return;

    const auto* method = harness.method("project.open");
    if (!check(method != nullptr, "project.open is registered"))
        return;
    auto context = harness.makeContext();
    const auto started = callMethod(method, context, openParams(utf8PathOf(target), true));
    std::string jobId;
    if (!checkHandedProjectJobStart(started, "projectOpen", jobId))
        return;
    check(bridge.operationRunning() && bridgeBusy(bridge), "project.open sets the busy flag before cancellation");
    check(bridge.runningSetCalls == 1 && bridge.runningClearCalls == 0, "the open job has not cleared busy yet");
    check(bridge.settleCalls == 1, "project.open settles pending edits once before admission");

    JsonValue afterCancel;
    check(harness.jobs.cancel(jobId, afterCancel) == ControlJobs::Cancel::Requested,
          "cancelling a fresh projectOpen job returns Requested");
    check(hasString(afterCancel.find("state"), "queued"), "the cancel request leaves the job waiting for its step");
    check(hasBoolean(afterCancel.find("cancellable"), false),
          "a requested cancellation is no longer reported as cancellable");
    harness.jobs.cancelActive();

    JsonValue cancelledSnapshot;
    if (check(harness.jobs.get(jobId, cancelledSnapshot) == ControlJobs::Lookup::Found,
              "the cancelled open job is retained")) {
        check(hasString(cancelledSnapshot.find("state"), "cancelled"),
              "cancelActive ends the open job cancelled");
        const JsonValue* error = cancelledSnapshot.find("error");
        const JsonValue* data = error != nullptr ? error->find("data") : nullptr;
        check(data != nullptr && hasString(data->find("kind"), "CANCELLED")
                  && hasString(data->find("reason"), "cancelled_by_request")
                  && hasBoolean(data->find("executed"), false),
              "the cancelled open job reports CANCELLED(cancelled_by_request) without a changed state");
        check(cancelledSnapshot.find("result") != nullptr && cancelledSnapshot.find("result")->isNull(),
              "the cancelled open job has a null result");
    }
    check(!bridge.operationRunning() && !bridgeBusy(bridge), "cancelling the open releases the busy flag");
    check(bridge.runningSetCalls == 1 && bridge.runningClearCalls == 1,
          "cancelling the open clears the busy flag exactly once");
    check(bridge.busyHistory == std::vector<bool>{true, false},
          "the busy flag goes true on begin and false on cancellation");
    check(bridge.reloadedCalls == 0 && bridge.savedCalls == 0,
          "cancelling the open calls neither project hook");
    check(bridge.settleCalls == 1, "cancelling the open does not settle edits a second time");
    check(!bridge.session().hasProjectPath() && bridge.session().isDirty(),
          "cancelling the open leaves the session unchanged");

    harness.workers.openAndWaitForQueuedWork();
    check(target.existsAsFile(), "the cancelled worker still finishes reading the target");
    runPendingJobSteps();

    JsonValue afterWorkerSnapshot;
    if (check(harness.jobs.get(jobId, afterWorkerSnapshot) == ControlJobs::Lookup::Found,
              "the cancelled open job is still retained after the worker wakes")) {
        check(hasString(afterWorkerSnapshot.find("state"), "cancelled"),
              "the open job stays cancelled after the late worker wake");
        const JsonValue* error = afterWorkerSnapshot.find("error");
        const JsonValue* data = error != nullptr ? error->find("data") : nullptr;
        check(data != nullptr && hasString(data->find("kind"), "CANCELLED")
                  && hasString(data->find("reason"), "cancelled_by_request"),
              "the late worker wake does not complete the job a second time");
        check(afterWorkerSnapshot.find("result") != nullptr && afterWorkerSnapshot.find("result")->isNull(),
              "the late worker wake leaves the cancelled result null");
    }
    check(bridge.reloadedCalls == 0 && bridge.savedCalls == 0,
          "the late worker wake calls neither project hook");
    check(bridge.runningClearCalls == 1 && !bridge.operationRunning() && !bridgeBusy(bridge),
          "the late worker wake does not release busy a second time");
    check(bridge.busyHistory == std::vector<bool>{true, false},
          "the busy history stays a single begin and a single release");
    check(!bridge.session().hasProjectPath() && bridge.session().isDirty(),
          "the late worker wake leaves the session unchanged");
}

void testUnregisteredBridgeFailsJob()
{
    JobHarness harness;
    auto& bridge = harness.bridge;
    bridge.session().markDirty();
    const juce::File target = harness.workspace.directory.getChildFile("detached.otproj");
    const auto* method = harness.method("project.saveAs");
    if (!check(method != nullptr, "project.saveAs is registered"))
        return;
    auto context = harness.makeContext();
    const auto started = callMethod(method, context, pathParams(utf8PathOf(target)));
    std::string jobId;
    if (!checkHandedProjectJobStart(started, "projectSave", jobId))
        return;
    check(bridge.operationRunning() && bridgeBusy(bridge), "the saveAs job sets busy on the registered bridge");
    check(bridge.settleCalls == 1, "the saveAs job settles edits on the registered bridge");

    harness.currentBridge = nullptr;
    harness.workers.openAndWaitForQueuedWork();
    check(target.existsAsFile(), "the worker still writes the target after the bridge is unregistered");
    runPendingJobSteps();

    JsonValue snapshot;
    if (check(harness.jobs.get(jobId, snapshot) == ControlJobs::Lookup::Found, "the detached job is retained"))
        checkJobFailedWithInternal(snapshot);
    check(!bridge.session().hasProjectPath(), "the detached job does not write the old session's path");
    check(bridge.session().isDirty(), "the detached job does not clear the old session's dirty flag");
    check(bridge.savedCalls == 0 && bridge.reloadedCalls == 0,
          "the detached job calls no hook on the unregistered bridge");
    check(bridge.settleCalls == 1, "the detached job does not settle edits again");
}

template <typename T>
struct PlacementStorage
{
    alignas(T) unsigned char bytes[sizeof(T)]{};
    T* pointer = nullptr;

    template <typename... Args>
    T& construct(Args&&... args)
    {
        pointer = new (bytes) T(std::forward<Args>(args)...);
        return *pointer;
    }

    void destroy()
    {
        if (pointer != nullptr) {
            pointer->~T();
            pointer = nullptr;
        }
    }

    ~PlacementStorage() { destroy(); }

    PlacementStorage() = default;
    PlacementStorage(const PlacementStorage&) = delete;
    PlacementStorage& operator=(const PlacementStorage&) = delete;
};

void testBridgeReuseByAddressDoesNotOwnJob()
{
    ProcessorFixture fixture;
    TempWorkspace workspace;
    ControlMessageThread messageThread;
    GatedWorkerPool workersA;
    juce::ThreadPool workersB{1};
    ControlLimits limits;
    const ControlInstanceFacts facts = makeFacts(limits);
    PlacementStorage<TestBridge> storage;
    StandaloneUiControl* currentBridge = nullptr;
    ControlJobs jobs(limits, messageThread.handle());
    jobs.setInstanceShort(controlInstanceShort(kInstanceId));
    ControlMethodTable table;
    registerControlMethods(table);

    const auto* method = table.find("project.saveAs");
    if (!check(method != nullptr, "project.saveAs is registered"))
        return;
    const juce::File target = workspace.directory.getChildFile("aba.otproj");

    TestBridge& first = storage.construct(fixture.processor, workspace.storageOptions(), workersA.pool());
    void* const firstAddress = static_cast<void*>(&first);
    const std::weak_ptr<const int> firstToken = first.lifetimeToken();
    currentBridge = &first;
    auto firstContext = ControlOpContext(fixture.processor, currentBridge, facts, &jobs,
                                         [&] { return currentBridge; });
    const auto started = callMethod(method, firstContext, pathParams(utf8PathOf(target)));
    std::string jobId;
    if (checkHandedProjectJobStart(started, "projectSave", jobId)) {
        check(first.operationRunning() && first.runningSetCalls == 1 && first.settleCalls == 1,
              "the first bridge's job begins and sets its busy flag");
        check(!firstToken.expired(), "the first bridge's lifetime token is alive while the bridge exists");
        check(!target.existsAsFile(), "the worker cannot run while the pool gate is held");

        // The editor unregisters and destroys its bridge while the job is still in flight.
        currentBridge = nullptr;
        storage.destroy();
        check(firstToken.expired(), "destroying the first bridge expires its lifetime token");

        // A new bridge with its own session and pool reuses the same storage address.
        TestBridge& second =
            storage.construct(fixture.processor, workspace.storageOptions(), workersB);
        check(static_cast<void*>(&second) == firstAddress,
              "the second bridge reuses the address of the destroyed bridge");
        check(second.lifetimeToken() != nullptr && second.lifetimeToken() != firstToken.lock(),
              "the second bridge has a lifetime token of its own");
        currentBridge = &second;

        workersA.openAndWaitForQueuedWork();
        check(target.existsAsFile(), "the in-flight worker still writes its target file");
        runPendingJobSteps();

        JsonValue snapshot;
        if (check(jobs.get(jobId, snapshot) == ControlJobs::Lookup::Found, "the ABA job is retained"))
            checkJobFailedWithInternal(snapshot);
        check(!second.session().hasProjectPath() && !second.session().isDirty(),
              "the old job does not write the second bridge's session");
        check(second.savedCalls == 0 && second.reloadedCalls == 0 && second.settleCalls == 0,
              "the old job calls no hook on the second bridge");
        check(second.runningSetCalls == 0 && second.runningClearCalls == 0 && !second.operationRunning(),
              "the old job never touches the second bridge's busy flag");
    }
}

} // namespace

int main()
{
    testExportSuccessResultFieldOrder();
    testSaveAsCommitsThroughJob();
    testSaveCommitsThroughJob();
    testSaveCopyKeepsSessionAndSkipsSavedHook();
    testOpenCommitsThroughJob();
    testOpenCancelWhileWorkerHeld();
    testUnregisteredBridgeFailsJob();
    testBridgeReuseByAddressDoesNotOwnJob();

    if (failures == 0)
        std::printf("ControlProjectJob tests passed.\n");
    return failures == 0 ? 0 : 1;
}

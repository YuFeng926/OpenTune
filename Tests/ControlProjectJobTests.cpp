// SPDX-License-Identifier: AGPL-3.0-or-later
#include "TestAssert.h"
#include "ProcessorFixture.h"

#include "Control/ContentHandles.h"
#include "ControlWriteOracle.h"
#include "Content/ContentState.h"
#include "Content/StandaloneClipContent.h"
#include "StandaloneArrangement.h"
#include "Utils/PitchCurve.h"
#include "Utils/TimeGrid.h"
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
        : processor_(processor)
        , preferences_(preferencesOptions)
        , session_(processor, preferences_)
        , pool_(pool)
    {
    }

    ProjectSession& session() noexcept { return session_; }

    std::optional<int> visibleTrackCount() const override { return visibleTracks; }

    /** The editor's track mixing: the arrangement holds the value, the shown count is the editor's. */
    bool setTrackMix(int trackId, std::optional<bool> muted, std::optional<bool> solo, std::optional<double> volumeLinear,
                     std::optional<std::uint32_t> colourRgb) override
    {
        auto* arrangement = processor_.getStandaloneArrangement();
        if (arrangement == nullptr || trackId < 0 || trackId >= arrangement->getNumTracks())
            return false;
        if (muted)
            arrangement->setTrackMuted(trackId, *muted);
        if (solo)
            arrangement->setTrackSolo(trackId, *solo);
        if (volumeLinear)
            arrangement->setTrackVolume(trackId, *volumeLinear);
        if (colourRgb)
            arrangement->setTrackColour(trackId, juce::Colour(static_cast<juce::uint8>(*colourRgb >> 16),
                                                              static_cast<juce::uint8>(*colourRgb >> 8),
                                                              static_cast<juce::uint8>(*colourRgb)));
        return true;
    }

    ControlTrackCommandResult addTracks(int count) override
    {
        if (processor_.getStandaloneArrangement() == nullptr)
            return ControlTrackCommandResult::Failed;
        const int current = visibleTracks.value_or(1);
        if (count < 1 || current + count > OpenTuneAudioProcessor::MAX_TRACKS)
            return ControlTrackCommandResult::TrackLimit;
        visibleTracks = current + count;
        return ControlTrackCommandResult::Applied;
    }

    ControlTrackCommandResult duplicateTrack(int trackId, bool shareContent) override
    {
        auto* arrangement = processor_.getStandaloneArrangement();
        if (arrangement == nullptr)
            return ControlTrackCommandResult::Failed;
        const int visibleCount = visibleTracks.value_or(1);
        if (trackId < 0 || trackId >= arrangement->getNumTracks())
            return ControlTrackCommandResult::InvalidTrack;
        if (trackId >= visibleCount)
            return ControlTrackCommandResult::HiddenTrack;
        if (visibleCount >= OpenTuneAudioProcessor::MAX_TRACKS)
            return ControlTrackCommandResult::TrackLimit;
        const int targetSlot = visibleCount;
        if (arrangement->getNumPlacements(targetSlot) != 0)
            return ControlTrackCommandResult::TargetOccupied;
        std::vector<StandaloneArrangement::Placement> sourcePlacements;
        const int sourceCount = arrangement->getNumPlacements(trackId);
        for (int index = 0; index < sourceCount; ++index) {
            StandaloneArrangement::Placement placement;
            if (!arrangement->getPlacementByIndex(trackId, index, placement))
                return ControlTrackCommandResult::Failed;
            sourcePlacements.push_back(placement);
        }
        auto* repository = processor_.getStandaloneContentRepository();
        if (!shareContent && repository == nullptr)
            return ControlTrackCommandResult::Failed;
        std::vector<ContentKey> copiedContents;
        for (const auto& placement : sourcePlacements) {
            if (shareContent) {
                copiedContents.push_back(placement.contentKey);
                continue;
            }
            const auto clone = processor_.cloneContent(placement.contentKey);
            if (!clone.isValid()) {
                for (const auto& made : copiedContents)
                    repository->retireClip(made);
                return ControlTrackCommandResult::Failed;
            }
            copiedContents.push_back(clone);
        }
        arrangement->setTrackMuted(targetSlot, arrangement->isTrackMuted(trackId));
        arrangement->setTrackSolo(targetSlot, arrangement->isTrackSolo(trackId));
        arrangement->setTrackVolume(targetSlot, arrangement->getTrackVolume(trackId));
        arrangement->setTrackColour(targetSlot, arrangement->getTrackColour(trackId));
        for (std::size_t index = 0; index < sourcePlacements.size(); ++index) {
            auto placement = sourcePlacements[index];
            placement.placementId = 0;
            placement.contentKey = copiedContents[index];
            if (!arrangement->insertPlacement(targetSlot, placement))
                return ControlTrackCommandResult::Failed;
        }
        visibleTracks = visibleCount + 1;
        return ControlTrackCommandResult::Applied;
    }

    ControlTrackCommandResult deleteTrack(int trackId) override
    {
        auto* arrangement = processor_.getStandaloneArrangement();
        if (arrangement == nullptr)
            return ControlTrackCommandResult::Failed;
        const int visibleCount = visibleTracks.value_or(1);
        if (trackId < 0 || trackId >= arrangement->getNumTracks())
            return ControlTrackCommandResult::InvalidTrack;
        if (trackId >= visibleCount)
            return ControlTrackCommandResult::HiddenTrack;
        if (visibleCount <= 1)
            return ControlTrackCommandResult::LastTrack;
        if (!processor_.deleteTrack(trackId, visibleCount))
            return ControlTrackCommandResult::Failed;
        visibleTracks = visibleCount - 1;
        return ControlTrackCommandResult::Applied;
    }

    std::optional<int> visibleTracks;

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
    OpenTuneAudioProcessor& processor_;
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
    if (!task.ok())
        return false;
    session.commitSave(target, ProjectSession::SaveTask::Mode::Save, task.value().dirtyGeneration);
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

// D1: a project whose snapshot cannot be complete is refused before a job or a file exists.
void testSaveOfIncompleteProjectFailsBeforeJob()
{
    JobHarness harness;
    auto& bridge = harness.bridge;
    const juce::File projectFile = harness.workspace.directory.getChildFile("incomplete.otproj");
    if (!check(seedSavedProject(harness, projectFile), "the seeded project is current"))
        return;

    bridge.resetCounts();
    bridge.session().markDirty();
    juce::MemoryBlock bytesBefore;
    if (!check(projectFile.loadFileAsData(bytesBefore), "the seeded project file can be read"))
        return;

    auto* arrangement = harness.fixture.processor.getStandaloneArrangement();
    if (!check(arrangement != nullptr, "the arrangement is available"))
        return;
    StandaloneArrangement::Placement orphan;
    orphan.contentKey = ContentKey{DomainKind::StandaloneClip, 987654321, 0};
    orphan.timelineStartSeconds = 0.0;
    orphan.durationSeconds = 1.0;
    orphan.name = "orphan";
    if (!check(arrangement->insertPlacement(0, orphan), "the incomplete placement is inserted"))
        return;

    const auto* method = harness.method("project.save");
    if (!check(method != nullptr, "project.save is registered"))
        return;
    auto context = harness.makeContext();
    const auto started = callMethod(method, context, JsonValue::object());
    if (!check(!started.ok(), "project.save refuses an incomplete project"))
        return;
    const auto reply = controlMapError(started.error());
    check(reply.kind == "INTERNAL", "the refused save is INTERNAL");
    check(reply.reason == "project_incomplete", "the refused save names project_incomplete");
    check(reply.detail.find("987654321") != std::string::npos,
          "the refused save detail names the missing content");
    check(reply.executed.has_value() && !*reply.executed, "the refused save changed nothing");
    check(bridge.settleCalls == 1, "the refused save settles pending edits once before snapshotting");
    check(!bridge.operationRunning() && !bridgeBusy(bridge),
          "the refused save does not begin the project operation");
    check(bridge.runningSetCalls == 0 && bridge.runningClearCalls == 0,
          "the refused save leaves the busy flag untouched");
    check(bridge.savedCalls == 0 && bridge.reloadedCalls == 0, "the refused save notifies nothing");
    check(!harness.jobs.hasNonCancellableActiveKind("projectSave"),
          "the refused save starts no projectSave job");

    juce::MemoryBlock bytesAfter;
    check(projectFile.loadFileAsData(bytesAfter) && bytesAfter == bytesBefore,
          "the refused save leaves the project file byte for byte unchanged");
    check(!projectFile.getParentDirectory().getChildFile("incomplete_Media").exists(),
          "the refused save creates no media directory");
    check(bridge.session().hasProjectPath() && bridge.session().getCurrentProjectFile() == projectFile,
          "the refused save leaves the project path unchanged");
    check(bridge.session().isDirty(), "the refused save leaves the dirty flag unchanged");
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

// ---- CT1: arrangement and track writes against the old whole-table reference implementation -------------

/** A live content the clip plans can edit: identity time grid, ready original F0 and its own native PCM. */
ContentKey makeReadyClip(OpenTuneAudioProcessor& processor, double durationSeconds, std::uint64_t sourceId)
{
    auto* repository = processor.getStandaloneContentRepository();
    if (repository == nullptr)
        return {};
    const auto key = repository->createClip();
    auto* content = repository->findClip(key);
    if (content == nullptr)
        return {};
    constexpr double sampleRate = 1000.0;
    constexpr int hopSize = 256;
    ContentState state;
    state.sampleRate = sampleRate;
    auto audio = std::make_shared<juce::AudioBuffer<float>>(1, static_cast<int>(durationSeconds * sampleRate));
    audio->clear();
    state.audioBuffer = audio;
    state.nativeSource = NativePcmSource{audio, sampleRate, 0, 0};
    state.sourceWindow.sourceId = sourceId;
    state.sourceWindow.sourceStartSeconds = 0.0;
    state.sourceWindow.sourceEndSeconds = durationSeconds;
    state.timeGrid = TimeGridSnapshot::makeIdentity(durationSeconds);
    auto curve = std::make_shared<PitchCurve>();
    curve->setSampleRate(sampleRate);
    curve->setHopSize(hopSize);
    curve->setOriginalF0(std::vector<float>(static_cast<std::size_t>(durationSeconds * sampleRate / hopSize) + 2, 220.0f));
    state.analysis.pitchCurve = std::move(curve);
    state.analysis.originalF0State = OriginalF0State::Ready;
    content->initializeContent(std::move(state));
    return key;
}

std::uint64_t insertClip(OpenTuneAudioProcessor& processor, int trackId, ContentKey key, double start, double duration,
                         const char* name, double fadeIn = 0.0, double fadeOut = 0.0)
{
    auto* arrangement = processor.getStandaloneArrangement();
    if (arrangement == nullptr)
        return 0;
    StandaloneArrangement::Placement placement;
    placement.contentKey = key;
    placement.timelineStartSeconds = start;
    placement.durationSeconds = duration;
    placement.fadeInDuration = fadeIn;
    placement.fadeOutDuration = fadeOut;
    placement.name = name;
    if (!arrangement->insertPlacement(trackId, placement))
        return 0;
    return placement.placementId;
}

std::optional<JsonValue> invokeOp(JobHarness& harness, const char* name, const JsonValue& params)
{
    const auto* method = harness.method(name);
    if (!check(method != nullptr, "the write method is registered"))
        return std::nullopt;
    std::shared_ptr<const void> parsed;
    std::string why;
    if (!check(method->parse(params, parsed, why), why.c_str()))
        return std::nullopt;
    auto context = harness.makeContext();
    const auto result = method->run(context, parsed.get());
    if (!check(result.ok(), "the control write succeeds")) {
        std::fprintf(stderr, "%s error: %s\n", name, result.ok() ? "" : result.error().fullMessage().c_str());
        return std::nullopt;
    }
    return result.value();
}

JsonValue objectOf(std::vector<std::pair<const char*, JsonValue>> members)
{
    auto result = JsonValue::object();
    for (auto& [name, value] : members)
        result.appendMember(name, std::move(value));
    return result;
}

/** Compares the given member of the production envelope with the reference list, including order. */
void checkEnvelopeList(const JsonValue& envelope, const char* member, const JsonValue& expected, const char* what)
{
    const JsonValue* actual = envelope.find(member);
    const bool same = actual != nullptr && toJsonString(*actual) == toJsonString(expected);
    if (!same) {
        std::fprintf(stderr, "%s: %s differs from the reference implementation\nexpected: %s\nactual:   %s\n", what,
                     member, toJsonString(expected).c_str(),
                     actual != nullptr ? toJsonString(*actual).c_str() : "(missing)");
    }
    check(same, what);
}

/** Checks that revisionDiff reports exactly the watched revisions that changed. */
void checkRevisionDiff(const JsonValue& envelope, const std::optional<std::string>& arrangementBefore,
                       const std::string& arrangementAfter, const std::optional<std::string>& trackBefore,
                       const std::string& trackAfter, const char* what)
{
    const JsonValue* diff = envelope.find("revisionDiff");
    const JsonValue* arrangement = diff != nullptr ? diff->find("arrangement") : nullptr;
    const JsonValue* trackState = diff != nullptr ? diff->find("trackState") : nullptr;
    const bool arrangementChanged = arrangementBefore && *arrangementBefore != arrangementAfter;
    const bool trackChanged = trackBefore && *trackBefore != trackAfter;
    const auto pairMatches = [](const JsonValue* pair, const std::string& before, const std::string& after) {
        const JsonValue* was = pair != nullptr ? pair->find("before") : nullptr;
        const JsonValue* now = pair != nullptr ? pair->find("after") : nullptr;
        return was != nullptr && now != nullptr && hasString(was, before) && hasString(now, after);
    };
    check(arrangementChanged ? pairMatches(arrangement, *arrangementBefore, arrangementAfter)
                             : (arrangement == nullptr || arrangement->isNull()),
          what);
    check(trackChanged ? pairMatches(trackState, *trackBefore, trackAfter) : (trackState == nullptr || trackState->isNull()),
          what);
}

JsonValue editParams(const std::string& revision, JsonValue ops, bool dryRun = false, bool confirm = false)
{
    auto params = JsonValue::object();
    params.appendMember("expectedArrangementRevision", JsonValue::string(revision));
    params.appendMember("ops", std::move(ops));
    if (dryRun)
        params.appendMember("dryRun", JsonValue::boolean(true));
    if (confirm)
        params.appendMember("confirm", JsonValue::boolean(true));
    return params;
}

bool hasRemovedContent(const JsonValue& removed, const std::string& contentId)
{
    for (std::size_t i = 0; i < removed.size(); ++i) {
        const auto& item = removed.at(i);
        const JsonValue* entity = item.find("entity");
        const JsonValue* ref = item.find("ref");
        const JsonValue* refId = ref != nullptr ? ref->find("contentId") : nullptr;
        if (entity != nullptr && hasString(entity, "content") && hasString(refId, contentId))
            return true;
    }
    return false;
}

void checkTokenPlacements(const JsonValue& envelope, const JsonValue& expected, const char* what){
    const JsonValue* tokens = envelope.find("tokens");
    const JsonValue* placements = tokens != nullptr ? tokens->find("placements") : nullptr;
    const bool same = placements != nullptr && toJsonString(*placements) == toJsonString(expected);
    if (!same) {
        std::fprintf(stderr, "%s: tokens.placements differs\nexpected: %s\nactual:   %s\n", what,
                     toJsonString(expected).c_str(),
                     placements != nullptr ? toJsonString(*placements).c_str() : "(missing)");
    }
    check(same, what);
}

void testInPlaceEditMatchesWholeTableOracle()
{
    JobHarness harness;
    harness.bridge.visibleTracks = 4;
    auto& processor = harness.fixture.processor;
    processor.getStandaloneArrangement()->setVisibleTrackCount(4);
    const auto first = makeReadyClip(processor, 8.0, 1);
    const auto second = makeReadyClip(processor, 8.0, 2);
    const auto a = insertClip(processor, 0, first, 0.0, 4.0, "a");
    const auto b = insertClip(processor, 0, second, 2.0, 3.0, "b");
    const auto c = insertClip(processor, 1, second, 0.0, 2.0, "c");
    if (!check(a != 0 && b != 0 && c != 0, "the clip fixture is inserted"))
        return;

    // Move a clip onto another track where it overlaps a clip: changes and overlaps come from the clips in
    // live order, and only the moved clip reports a placement token.
    {
        auto context = harness.makeContext();
        const auto before = ControlOracle::livePlacements(context);
        const std::string arrangementBefore = controlArrangementRevision(context);
        const std::string trackBefore = controlTrackStateVersion(context);
        auto op = objectOf({{"op", JsonValue::string("move")},
                            {"placementId", JsonValue::string(controlPlacementId(context, a))},
                            {"toTrackId", JsonValue::integer(1)},
                            {"startTimelineSec", JsonValue::number("1", 1.0)}});
        auto ops = JsonValue::array();
        ops.append(std::move(op));
        auto envelope = invokeOp(harness, "arrangement.edit", editParams(arrangementBefore, std::move(ops)));
        if (!check(envelope.has_value() && !envelope->find("noOp")->asBoolean(), "the move changes the arrangement"))
            return;
        auto afterContext = harness.makeContext();
        const auto after = ControlOracle::livePlacements(afterContext);
        ControlOracle::OldEnvelope oracle;
        ControlOracle::describeChanges(oracle, before, after);
        ControlOracle::warnOverlaps(oracle, after, {a});
        checkEnvelopeList(*envelope, "changes", oracle.changes, "move: changes match the whole-table oracle");
        checkEnvelopeList(*envelope, "warnings", oracle.warnings, "move: overlaps match the whole-table oracle");
        checkTokenPlacements(*envelope, ControlOracle::placementTokens(afterContext, oracle.touchedPlacements),
                             "move: placement tokens match the old full scan");
        checkRevisionDiff(*envelope, arrangementBefore, controlArrangementRevision(afterContext), trackBefore,
                          controlTrackStateVersion(afterContext), "move: revisionDiff reports arrangement and trackState");
    }

    // Gain: one changed member, in live order, with the clip's token.
    {
        auto context = harness.makeContext();
        const auto before = ControlOracle::livePlacements(context);
        const std::string arrangementBefore = controlArrangementRevision(context);
        auto ops = JsonValue::array();
        ops.append(objectOf({{"op", JsonValue::string("setGain")},
                             {"placementId", JsonValue::string(controlPlacementId(context, b))},
                             {"gainDb", JsonValue::number("-6", -6.0)}}));
        auto envelope = invokeOp(harness, "arrangement.edit", editParams(arrangementBefore, std::move(ops)));
        if (!check(envelope.has_value(), "setGain succeeds"))
            return;
        auto afterContext = harness.makeContext();
        const auto after = ControlOracle::livePlacements(afterContext);
        ControlOracle::OldEnvelope oracle;
        ControlOracle::describeChanges(oracle, before, after);
        checkEnvelopeList(*envelope, "changes", oracle.changes, "setGain: changes match");
        checkEnvelopeList(*envelope, "warnings", oracle.warnings, "setGain: no warnings");
        checkTokenPlacements(*envelope, ControlOracle::placementTokens(afterContext, oracle.touchedPlacements),
                             "setGain: token matches");
        checkRevisionDiff(*envelope, arrangementBefore, controlArrangementRevision(afterContext), std::nullopt,
                          controlTrackStateVersion(afterContext), "setGain: revisionDiff reports only arrangement");
    }

    // Fade, then a trim that reclamps it and reshapes the clip.
    {
        auto context = harness.makeContext();
        const std::string revision = controlArrangementRevision(context);
        auto ops = JsonValue::array();
        ops.append(objectOf({{"op", JsonValue::string("setFade")},
                             {"placementId", JsonValue::string(controlPlacementId(context, b))},
                             {"fadeInSec", JsonValue::number("1", 1.0)}}));
        auto envelope = invokeOp(harness, "arrangement.edit", editParams(revision, std::move(ops)));
        if (!check(envelope.has_value(), "setFade succeeds"))
            return;
        auto fadeContext = harness.makeContext();
        auto trimOps = JsonValue::array();
        trimOps.append(objectOf({{"op", JsonValue::string("trim")},
                                 {"placementId", JsonValue::string(controlPlacementId(fadeContext, b))},
                                 {"edge", JsonValue::string("end")},
                                 {"toTimelineSec", JsonValue::number("2.5", 2.5)}}));
        auto trimContext = harness.makeContext();
        const auto before = ControlOracle::livePlacements(trimContext);
        const std::string arrangementBefore = controlArrangementRevision(trimContext);
        envelope = invokeOp(harness, "arrangement.edit", editParams(arrangementBefore, std::move(trimOps)));
        if (!check(envelope.has_value(), "trim succeeds"))
            return;
        auto afterContext = harness.makeContext();
        const auto after = ControlOracle::livePlacements(afterContext);
        ControlOracle::OldEnvelope oracle;
        ControlOracle::describeChanges(oracle, before, after);
        checkEnvelopeList(*envelope, "changes", oracle.changes, "trim: changes match");
        checkTokenPlacements(*envelope, ControlOracle::placementTokens(afterContext, oracle.touchedPlacements),
                             "trim: token matches");
        const JsonValue* warnings = envelope->find("warnings");
        check(warnings != nullptr && warnings->size() == 1
                  && hasString(warnings->at(0).find("code"), "FADES_RECLAMPED"),
              "trim: the reclamped fade is still reported");
    }

    // A dry run reports the planned state in the order of the arrangement before the call and touches the
    // planned clip with the geometry hash of its state before the call.
    {
        auto context = harness.makeContext();
        const auto before = ControlOracle::livePlacements(context);
        const std::string revision = controlArrangementRevision(context);
        auto ops = JsonValue::array();
        ops.append(objectOf({{"op", JsonValue::string("move")},
                             {"placementId", JsonValue::string(controlPlacementId(context, b))},
                             {"toTrackId", JsonValue::integer(1)},
                             {"startTimelineSec", JsonValue::number("1", 1.0)}}));
        auto envelope = invokeOp(harness, "arrangement.edit", editParams(revision, std::move(ops), true));
        if (!check(envelope.has_value(), "the dry-run move succeeds"))
            return;
        auto model = before;
        auto* moved = ControlOracle::findIn(model, b);
        moved->trackId = 1;
        moved->placement.timelineStartSeconds = 1.0;
        ControlOracle::OldEnvelope oracle;
        ControlOracle::describeChanges(oracle, before, model);
        ControlOracle::warnOverlaps(oracle, model, {b});
        checkEnvelopeList(*envelope, "changes", oracle.changes, "dry-run move: changes match");
        checkEnvelopeList(*envelope, "warnings", oracle.warnings, "dry-run move: overlaps match");
        checkTokenPlacements(*envelope, ControlOracle::placementTokens(context, oracle.touchedPlacements),
                             "dry-run move: token matches the old full scan");
        const JsonValue* diff = envelope->find("revisionDiff");
        check(diff != nullptr && diff->find("arrangement") != nullptr && diff->find("arrangement")->isNull()
                  && envelope->find("undo") != nullptr && envelope->find("undo")->isNull(),
              "dry-run move: revisionDiff is empty and undo is null");
    }

    // Setting the same gain changes nothing: no changes, no tokens, no revision diff.
    {
        auto context = harness.makeContext();
        const std::string revision = controlArrangementRevision(context);
        const std::string trackBefore = controlTrackStateVersion(context);
        auto ops = JsonValue::array();
        ops.append(objectOf({{"op", JsonValue::string("setGain")},
                             {"placementId", JsonValue::string(controlPlacementId(context, a))},
                             {"gainDb", JsonValue::number("0", 0.0)}}));
        auto envelope = invokeOp(harness, "arrangement.edit", editParams(revision, std::move(ops)));
        if (!check(envelope.has_value(), "the no-op setGain succeeds"))
            return;
        auto afterContext = harness.makeContext();
        check(envelope->find("noOp") != nullptr && envelope->find("noOp")->asBoolean(), "no-op setGain reports noOp");
        checkEnvelopeList(*envelope, "changes", JsonValue::array(), "no-op setGain lists no changes");
        checkTokenPlacements(*envelope, JsonValue::array(), "no-op setGain touches no placement");
        checkRevisionDiff(*envelope, revision, controlArrangementRevision(afterContext), trackBefore,
                          controlTrackStateVersion(afterContext), "no-op setGain: no revision diff");
    }
}

void testSplitMergeDeleteMatchWholeTableOracle()
{
    // Split then merge: created clips and their tokens come from the clips the command made.
    {
        JobHarness harness;
        harness.bridge.visibleTracks = 4;
        auto& processor = harness.fixture.processor;
        processor.getStandaloneArrangement()->setVisibleTrackCount(4);
        const auto content = makeReadyClip(processor, 6.0, 1);
        const auto clip = insertClip(processor, 0, content, 1.0, 6.0, "whole");
        if (!check(clip != 0, "the split fixture is inserted"))
            return;
        auto context = harness.makeContext();
        const auto before = ControlOracle::livePlacements(context);
        const std::string revision = controlArrangementRevision(context);
        auto ops = JsonValue::array();
        ops.append(objectOf({{"op", JsonValue::string("split")},
                             {"placementId", JsonValue::string(controlPlacementId(context, clip))},
                             {"atTimelineSec", JsonValue::number("4", 4.0)}}));
        auto envelope = invokeOp(harness, "arrangement.edit", editParams(revision, std::move(ops)));
        if (!check(envelope.has_value(), "the split succeeds"))
            return;
        auto afterContext = harness.makeContext();
        const auto after = ControlOracle::livePlacements(afterContext);
        std::vector<std::uint64_t> made;
        for (const auto& ref : after)
            if (ControlOracle::findIn(before, ref.placement.placementId) == nullptr)
                made.push_back(ref.placement.placementId);
        if (!check(made.size() == 2, "the split makes two clips"))
            return;
        ControlOracle::OldEnvelope oracle;
        oracle.addRemoved("placement", ControlOracle::placementRef(before.front().placementId),
                          JsonValue::string(ControlOracle::placementLabel(before.front())));
        ControlOracle::addCreatedClip(oracle, after, made[0]);
        ControlOracle::addCreatedClip(oracle, after, made[1]);
        checkEnvelopeList(*envelope, "created", oracle.created, "split: created clips match");
        checkEnvelopeList(*envelope, "removed", oracle.removed, "split: removed clip matches");
        checkEnvelopeList(*envelope, "changes", JsonValue::array(), "split: nothing is changed in place");
        checkTokenPlacements(*envelope, ControlOracle::placementTokens(afterContext, oracle.touchedPlacements),
                             "split: tokens match the old full scan");

        // Merge the two halves back into one clip.
        const auto leading = made[0];
        const auto trailing = made[1];
        auto mergeContextBefore = harness.makeContext();
        const auto beforeMerge = ControlOracle::livePlacements(mergeContextBefore);
        const std::string mergeRevision = controlArrangementRevision(mergeContextBefore);
        auto mergeOps = JsonValue::array();
        mergeOps.append(objectOf(
            {{"op", JsonValue::string("merge")},
             {"leadingPlacementId", JsonValue::string(controlPlacementId(mergeContextBefore, leading))},
             {"trailingPlacementId", JsonValue::string(controlPlacementId(mergeContextBefore, trailing))}}));
        envelope = invokeOp(harness, "arrangement.edit", editParams(mergeRevision, std::move(mergeOps)));
        if (!check(envelope.has_value(), "the merge succeeds"))
            return;
        auto mergedContext = harness.makeContext();
        const auto merged = ControlOracle::livePlacements(mergedContext);
        std::uint64_t mergedId = 0;
        for (const auto& ref : merged)
            if (ControlOracle::findIn(beforeMerge, ref.placement.placementId) == nullptr)
                mergedId = ref.placement.placementId;
        if (!check(mergedId != 0 && merged.size() == 1, "the merge makes one clip"))
            return;
        ControlOracle::OldEnvelope mergeOracle;
        const auto* leadingRef = ControlOracle::findIn(beforeMerge, leading);
        const auto* trailingRef = ControlOracle::findIn(beforeMerge, trailing);
        mergeOracle.addRemoved("placement", ControlOracle::placementRef(leadingRef->placementId),
                               JsonValue::string(ControlOracle::placementLabel(*leadingRef)));
        mergeOracle.addRemoved("placement", ControlOracle::placementRef(trailingRef->placementId),
                               JsonValue::string(ControlOracle::placementLabel(*trailingRef)));
        ControlOracle::addCreatedClip(mergeOracle, merged, mergedId);
        checkEnvelopeList(*envelope, "created", mergeOracle.created, "merge: created clip matches");
        checkEnvelopeList(*envelope, "removed", mergeOracle.removed, "merge: removed clips match");
        checkEnvelopeList(*envelope, "warnings", mergeOracle.warnings, "merge: no warnings");
        checkTokenPlacements(*envelope, ControlOracle::placementTokens(mergedContext, mergeOracle.touchedPlacements),
                             "merge: token matches the old full scan");
    }

    // Delete two clips: the clips in request order, then only the content that left the project.
    {
        JobHarness harness;
        harness.bridge.visibleTracks = 4;
        auto& processor = harness.fixture.processor;
        processor.getStandaloneArrangement()->setVisibleTrackCount(4);
        const auto first = makeReadyClip(processor, 8.0, 1);
        const auto second = makeReadyClip(processor, 8.0, 2);
        const auto a = insertClip(processor, 0, first, 0.0, 4.0, "a");
        const auto b = insertClip(processor, 0, second, 4.5, 3.0, "b");
        const auto kept = insertClip(processor, 1, second, 0.0, 2.0, "kept");
        if (!check(a != 0 && b != 0 && kept != 0, "the delete fixture is inserted"))
            return;
        auto context = harness.makeContext();
        const auto before = ControlOracle::livePlacements(context);
        const std::string revision = controlArrangementRevision(context);
        auto ops = JsonValue::array();
        ops.append(objectOf({{"op", JsonValue::string("delete")},
                             {"placementIds", [&] {
                                  auto ids = JsonValue::array();
                                  ids.append(JsonValue::string(controlPlacementId(context, a)));
                                  ids.append(JsonValue::string(controlPlacementId(context, b)));
                                  return ids;
                              }()}}));
        auto envelope = invokeOp(harness, "arrangement.edit", editParams(revision, std::move(ops), false, true));
        if (!check(envelope.has_value(), "the delete succeeds"))
            return;
        auto afterContext = harness.makeContext();
        const auto after = ControlOracle::livePlacements(afterContext);
        ControlOracle::OldEnvelope oracle;
        for (const auto id : {a, b}) {
            const auto* ref = ControlOracle::findIn(before, id);
            oracle.addRemoved("placement", ControlOracle::placementRef(ref->placementId),
                              JsonValue::string(ControlOracle::placementLabel(*ref)));
        }
        for (const auto id : {a, b}) {
            const auto* ref = ControlOracle::findIn(before, id);
            const auto key = ref->placement.contentKey;
            if (controlLiveSnapshot(afterContext, key) != nullptr)
                continue;
            if (hasRemovedContent(oracle.removed, controlContentId(afterContext, key)))
                continue;
            oracle.addRemoved("content", ControlOracle::contentRef(controlContentId(afterContext, key)),
                              JsonValue::string("Content of " + ControlOracle::placementLabel(*ref)));
        }
        checkEnvelopeList(*envelope, "removed", oracle.removed, "delete: removed list matches");
        checkEnvelopeList(*envelope, "changes", JsonValue::array(), "delete: nothing is changed in place");
        checkEnvelopeList(*envelope, "warnings", JsonValue::array(), "delete: no warnings");
        checkTokenPlacements(*envelope, JsonValue::array(), "delete: touches no placement");
        check(after.size() == 1 && after.front().placement.placementId == kept, "delete: the other clip stays");
    }
}

void testCopyMatchesWholeTableOracle()
{
    JobHarness harness;
    harness.bridge.visibleTracks = 4;
    auto& processor = harness.fixture.processor;
    processor.getStandaloneArrangement()->setVisibleTrackCount(4);
    const auto content = makeReadyClip(processor, 8.0, 2);
    const auto b = insertClip(processor, 0, content, 1.5, 3.0, "b");
    const auto c = insertClip(processor, 1, content, 0.0, 3.0, "c");
    if (!check(b != 0 && c != 0, "the copy fixture is inserted"))
        return;
    auto context = harness.makeContext();
    const auto before = ControlOracle::livePlacements(context);
    const std::string revision = controlArrangementRevision(context);
    auto sources = JsonValue::array();
    for (const auto id : {b, c})
        sources.append(objectOf({{"placementId", JsonValue::string(controlPlacementId(context, id))}}));
    auto params = objectOf({{"sources", std::move(sources)},
                            {"mode", JsonValue::string("full")},
                            {"toTrackId", JsonValue::integer(2)},
                            {"startTimelineSec", JsonValue::number("0.2", 0.2)},
                            {"expectedArrangementRevision", JsonValue::string(revision)}});
    auto envelope = invokeOp(harness, "arrangement.copy", params);
    if (!check(envelope.has_value(), "the copy succeeds"))
        return;
    auto afterContext = harness.makeContext();
    const auto after = ControlOracle::livePlacements(afterContext);
    std::vector<std::uint64_t> made;
    for (const auto& ref : after)
        if (ref.trackId == 2 && ControlOracle::findIn(before, ref.placement.placementId) == nullptr)
            made.push_back(ref.placement.placementId);
    if (!check(made.size() == 2, "the copy makes two clips on the target track"))
        return;
    ControlOracle::OldEnvelope oracle;
    std::vector<std::string> labels;
    for (const auto id : made)
        labels.push_back(ControlOracle::addCreatedClip(oracle, after, id));
    for (std::size_t i = 0; i < made.size(); ++i) {
        const auto* ref = ControlOracle::findIn(after, made[i]);
        oracle.addCreated("content", ControlOracle::contentRef(controlContentId(afterContext, ref->placement.contentKey)),
                          JsonValue::string("Content of " + labels[i]));
    }
    ControlOracle::warnOverlaps(oracle, after, made);
    checkEnvelopeList(*envelope, "created", oracle.created, "copy: created clips and contents match");
    checkEnvelopeList(*envelope, "changes", JsonValue::array(), "copy: nothing is changed in place");
    checkEnvelopeList(*envelope, "warnings", oracle.warnings, "copy: overlap warnings match");
    checkTokenPlacements(*envelope, ControlOracle::placementTokens(afterContext, oracle.touchedPlacements),
                         "copy: tokens match the old full scan");
}

void testTrackWritesMatchWholeTableOracle()
{
    JobHarness harness;
    harness.bridge.visibleTracks = 3;
    auto& processor = harness.fixture.processor;
    processor.getStandaloneArrangement()->setVisibleTrackCount(3);
    const auto first = makeReadyClip(processor, 8.0, 1);
    const auto second = makeReadyClip(processor, 8.0, 2);
    const auto third = makeReadyClip(processor, 8.0, 3);
    const auto a = insertClip(processor, 0, first, 0.0, 4.0, "a");
    if (!check(a != 0, "the track fixture is inserted"))
        return;

    // track.set: named tracks report their changed members; soloing also changes audibility everywhere.
    {
        auto context = harness.makeContext();
        const int visible = 3;
        const auto before = ControlOracle::captureTracks(context, visible);
        const std::string trackBefore = controlTrackStateVersion(context);
        auto tracks = JsonValue::array();
        tracks.append(objectOf({{"trackId", JsonValue::integer(0)}, {"muted", JsonValue::boolean(true)}}));
        tracks.append(objectOf({{"trackId", JsonValue::integer(1)}, {"solo", JsonValue::boolean(true)}}));
        tracks.append(objectOf({{"trackId", JsonValue::integer(2)},
                                {"volumeDb", JsonValue::number("-6", -6.0)},
                                {"colour", JsonValue::string("#112233")}}));
        auto envelope = invokeOp(harness, "track.set", objectOf({{"tracks", std::move(tracks)}}));
        if (!check(envelope.has_value(), "track.set succeeds"))
            return;
        auto afterContext = harness.makeContext();
        const auto after = ControlOracle::captureTracks(afterContext, visible);
        const std::set<int> named{0, 1, 2};
        ControlOracle::OldEnvelope oracle;
        ControlOracle::describeTracks(before, after, oracle, named);
        checkEnvelopeList(*envelope, "changes", oracle.changes, "track.set: changes match the whole-table oracle");
        checkEnvelopeList(*envelope, "warnings", JsonValue::array(), "track.set: no warnings");
        checkTokenPlacements(*envelope, JsonValue::array(), "track.set: touches no placement");
        auto revertTracks = JsonValue::array();
        for (const auto id : named) {
            auto setting = ControlOracle::revertSetting(before[static_cast<std::size_t>(id)],
                                                        after[static_cast<std::size_t>(id)]);
            if (setting.size() > 1)
                revertTracks.append(std::move(setting));
        }
        auto expectedRevert = controlRevertRecipe(
            "track.set", objectOf({{"tracks", std::move(revertTracks)}}));
        const JsonValue* undo = envelope->find("undo");
        const JsonValue* revert = undo != nullptr ? undo->find("revert") : nullptr;
        check(revert != nullptr && toJsonString(*revert) == toJsonString(expectedRevert),
              "track.set: the revert recipe matches the old tracks");
        checkRevisionDiff(*envelope, std::nullopt, controlArrangementRevision(afterContext), trackBefore,
                          controlTrackStateVersion(afterContext), "track.set: revisionDiff reports trackState");
    }

    // track.add: the tracks that become shown report their visible member.
    {
        auto context = harness.makeContext();
        const auto before = ControlOracle::captureTracks(context, 3);
        auto envelope = invokeOp(harness, "track.add", objectOf({{"count", JsonValue::integer(2)}}));
        if (!check(envelope.has_value(), "track.add succeeds"))
            return;
        auto afterContext = harness.makeContext();
        const auto after = ControlOracle::captureTracks(afterContext, 5);
        ControlOracle::OldEnvelope oracle;
        ControlOracle::describeTracks(before, after, oracle);
        checkEnvelopeList(*envelope, "changes", oracle.changes, "track.add: changes match");
        checkTokenPlacements(*envelope, JsonValue::array(), "track.add: touches no placement");
    }

    // track.duplicate: the new track's members and its copied clips, in target track order.
    {
        auto context = harness.makeContext();
        const auto before = ControlOracle::captureTracks(context, 5);
        auto envelope = invokeOp(harness, "track.duplicate",
                                 objectOf({{"trackId", JsonValue::integer(0)}, {"mode", JsonValue::string("clone")}}));
        if (!check(envelope.has_value(), "track.duplicate succeeds"))
            return;
        auto afterContext = harness.makeContext();
        const auto after = ControlOracle::captureTracks(afterContext, 6);
        ControlOracle::OldEnvelope oracle;
        ControlOracle::describeTracks(before, after, oracle);
        for (const auto& ref : ControlOracle::livePlacements(afterContext)) {
            if (ref.trackId != 5)
                continue;
            oracle.addCreated("placement", ControlOracle::placementRef(ref.placementId),
                              JsonValue::string(ControlOracle::placementLabel(ref)));
            oracle.touchPlacement(ref.placement.placementId);
            oracle.addCreated("content", ControlOracle::contentRef(controlContentId(afterContext, ref.placement.contentKey)),
                              JsonValue::string("Content of " + ControlOracle::placementLabel(ref)));
        }
        checkEnvelopeList(*envelope, "changes", oracle.changes, "track.duplicate: changes match");
        checkEnvelopeList(*envelope, "created", oracle.created, "track.duplicate: created clips match");
        checkTokenPlacements(*envelope, ControlOracle::placementTokens(afterContext, oracle.touchedPlacements),
                             "track.duplicate: tokens match the old full scan");
    }

    // track.delete: the deleted track's clips, the content that left, and the clips that moved down.
    {
        const auto b = insertClip(processor, 0, third, 4.5, 2.0, "b");
        const auto kept = insertClip(processor, 2, first, 0.0, 2.0, "kept");
        if (!check(b != 0 && kept != 0, "the delete track fixture is inserted"))
            return;
        auto context = harness.makeContext();
        const auto before = ControlOracle::livePlacements(context);
        const std::string revision = controlArrangementRevision(context);
        auto envelope = invokeOp(harness, "track.delete",
                                 objectOf({{"trackId", JsonValue::integer(0)},
                                           {"expectedArrangementRevision", JsonValue::string(revision)},
                                           {"confirm", JsonValue::boolean(true)}}));
        if (!check(envelope.has_value(), "track.delete succeeds"))
            return;
        auto afterContext = harness.makeContext();
        const auto after = ControlOracle::livePlacements(afterContext);
        ControlOracle::OldEnvelope oracle;
        std::vector<ControlPlacementRef> removed;
        for (const auto& ref : before)
            if (ref.trackId == 0)
                removed.push_back(ref);
        for (const auto& ref : removed)
            oracle.addRemoved("placement", ControlOracle::placementRef(ref.placementId),
                              JsonValue::string(ControlOracle::placementLabel(ref)));
        for (const auto& ref : removed) {
            const auto key = ref.placement.contentKey;
            if (controlLiveSnapshot(afterContext, key) != nullptr)
                continue;
            if (hasRemovedContent(oracle.removed, controlContentId(afterContext, key)))
                continue;
            oracle.addRemoved("content", ControlOracle::contentRef(controlContentId(afterContext, key)),
                              JsonValue::string("Content of " + ControlOracle::placementLabel(ref)));
        }
        for (const auto& now : after) {
            const auto* was = ControlOracle::findIn(before, now.placement.placementId);
            if (was == nullptr)
                continue;
            auto fields = JsonValue::object();
            ControlOracle::addField(fields, "trackId", JsonValue::integer(was->trackId), JsonValue::integer(now.trackId),
                                    nullptr);
            if (fields.size() == 0)
                continue;
            oracle.addChange("placement", ControlOracle::placementRef(now.placementId),
                             JsonValue::string(ControlOracle::placementLabel(now)), std::move(fields));
            oracle.touchPlacement(now.placement.placementId);
        }
        checkEnvelopeList(*envelope, "changes", oracle.changes, "track.delete: changes match");
        checkEnvelopeList(*envelope, "removed", oracle.removed, "track.delete: removed list matches");
        checkTokenPlacements(*envelope, ControlOracle::placementTokens(afterContext, oracle.touchedPlacements),
                             "track.delete: tokens match the old full scan");
        const JsonValue* diff = envelope->find("revisionDiff");
        check(diff != nullptr && diff->find("arrangement") != nullptr
                  && !diff->find("arrangement")->isNull() && diff->find("trackState") != nullptr
                  && !diff->find("trackState")->isNull(),
              "track.delete: revisionDiff reports arrangement and trackState");
    }
}

} // namespace

int main()
{
    testExportSuccessResultFieldOrder();
    testSaveAsCommitsThroughJob();
    testSaveCommitsThroughJob();
    testSaveOfIncompleteProjectFailsBeforeJob();
    testSaveCopyKeepsSessionAndSkipsSavedHook();
    testOpenCommitsThroughJob();
    testOpenCancelWhileWorkerHeld();
    testUnregisteredBridgeFailsJob();
    testBridgeReuseByAddressDoesNotOwnJob();
    testInPlaceEditMatchesWholeTableOracle();
    testSplitMergeDeleteMatchWholeTableOracle();
    testCopyMatchesWholeTableOracle();
    testTrackWritesMatchWholeTableOracle();

    if (failures == 0)
        std::printf("ControlProjectJob tests passed.\n");
    return failures == 0 ? 0 : 1;
}

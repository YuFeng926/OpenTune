// SPDX-License-Identifier: AGPL-3.0-or-later
#include "TestAssert.h"

#include "Utils/AppPreferences.h"
#include "Utils/PreferenceApplyOperation.h"

#include <atomic>
#include <cstdio>
#include <functional>
#include <thread>
#include <utility>
#include <vector>

namespace {

using namespace OpenTune;

/** A pitch model value other than the only defined one, to exercise the F0 branch of the kernel. */
constexpr F0ModelType kOtherF0Model = static_cast<F0ModelType>(2);

class TempPreferences
{
public:
    TempPreferences()
        : directory_(juce::File::getCurrentWorkingDirectory()
                         .getChildFile("OpenTunePreferenceApply-" + juce::Uuid().toString()))
    {
        directory_.createDirectory();
        options_.settingsDirectory = directory_;
    }

    ~TempPreferences() { directory_.deleteRecursively(); }

    const AppPreferences::StorageOptions& options() const noexcept { return options_; }

private:
    juce::File directory_;
    AppPreferences::StorageOptions options_;
};

struct FakeRuntime
{
    int setF0Calls = 0;
    int resetCalls = 0;
    int invalidateCalls = 0;
    std::vector<F0ModelType> setF0Types;
    std::vector<bool> resetForceCpu;
    ProcessingPreferenceRuntimeCallback runtimeCallback;
    std::function<bool(F0ModelType, juce::String&)> setF0Result =
        [](F0ModelType, juce::String&) { return true; };
    bool resetResult = true;
    std::function<void(const ProcessingPreferenceRuntimeCallback&)> duringReset;

    ProcessingPreferenceRuntimeOperations operations()
    {
        ProcessingPreferenceRuntimeOperations operations;
        operations.setF0ModelType = [this](F0ModelType type, juce::String& failureReason) {
            ++setF0Calls;
            setF0Types.push_back(type);
            return setF0Result(type, failureReason);
        };
        operations.resetInferenceBackend = [this](bool forceCpu, ProcessingPreferenceRuntimeCallback callback) {
            ++resetCalls;
            resetForceCpu.push_back(forceCpu);
            runtimeCallback = std::move(callback);
            if (duringReset)
                duringReset(runtimeCallback);
            return resetResult;
        };
        operations.invalidateAllContentCaches = [this] { ++invalidateCalls; };
        return operations;
    }
};

RenderingPriority oppositePriority(RenderingPriority priority)
{
    return priority == RenderingPriority::GpuFirst ? RenderingPriority::CpuFirst : RenderingPriority::GpuFirst;
}

AudioEditingScheme::Scheme oppositeScheme(AudioEditingScheme::Scheme scheme)
{
    return scheme == AudioEditingScheme::Scheme::NotesPrimary ? AudioEditingScheme::Scheme::CorrectedF0Primary
                                                              : AudioEditingScheme::Scheme::NotesPrimary;
}

bool sameProcessingState(const ProcessingPreferenceState& lhs, const ProcessingPreferenceState& rhs)
{
    return lhs.tuningHz == rhs.tuningHz && lhs.audioEditingScheme == rhs.audioEditingScheme
        && lhs.lightPitchCorrectionEnabled == rhs.lightPitchCorrectionEnabled
        && lhs.experimentalFeaturesEnabled == rhs.experimentalFeaturesEnabled
        && lhs.renderingPriority == rhs.renderingPriority && lhs.f0ModelType == rhs.f0ModelType
        && lhs.accessibilityModeEnabled == rhs.accessibilityModeEnabled;
}

void testPrepareReadsOnlyAndNoChange()
{
    TempPreferences temporary;
    AppPreferences preferences(temporary.options());
    preferences.setF0ModelType(kOtherF0Model);
    const auto initial = readProcessingPreferenceState(preferences);

    FakeRuntime runtime;
    int changedCalls = 0;
    ProcessingPreferencePatch patch;
    patch.tuningHz = initial.tuningHz < 500.0f ? initial.tuningHz + 1.0f : initial.tuningHz - 1.0f;
    patch.audioEditingScheme = oppositeScheme(initial.audioEditingScheme);
    patch.lightPitchCorrectionEnabled = !initial.lightPitchCorrectionEnabled;
    patch.experimentalFeaturesEnabled = !initial.experimentalFeaturesEnabled;
    patch.renderingPriority = oppositePriority(initial.renderingPriority);
    patch.f0ModelType = F0ModelType::FCPE;
    patch.accessibilityModeEnabled = !initial.accessibilityModeEnabled;

    PreferenceApplyOperation operation(preferences, runtime.operations(), patch,
                                       [&changedCalls] { ++changedCalls; });
    operation.prepare();

    const auto requested = operation.requestedDelta();
    check(requested.tuning && requested.scheme && requested.lightPitch && requested.experimental
              && requested.priority && requested.f0 && requested.accessibilityMode,
          "prepare computes every requested field change");
    check(runtime.setF0Calls == 0 && runtime.resetCalls == 0 && runtime.invalidateCalls == 0,
          "prepare runs no runtime command");
    check(changedCalls == 0, "prepare notifies nothing");
    check(sameProcessingState(readProcessingPreferenceState(preferences), initial),
          "prepare writes no preference");

    ProcessingPreferencePatch same;
    same.tuningHz = initial.tuningHz;
    same.audioEditingScheme = initial.audioEditingScheme;
    same.lightPitchCorrectionEnabled = initial.lightPitchCorrectionEnabled;
    same.experimentalFeaturesEnabled = initial.experimentalFeaturesEnabled;
    same.renderingPriority = initial.renderingPriority;
    same.f0ModelType = initial.f0ModelType;
    same.accessibilityModeEnabled = initial.accessibilityModeEnabled;

    PreferenceApplyOperation noChangeOperation(preferences, runtime.operations(), same,
                                               [&changedCalls] { ++changedCalls; });
    noChangeOperation.prepare();
    check(!noChangeOperation.requestedDelta().any(), "prepare of equal values requests no change");
    const auto result = noChangeOperation.begin({});
    check(result.status == PreferenceApplyOperation::Status::NoChange, "no-change begin returns NoChange");
    check(result.applyStatus == ProcessingPreferenceApplyResult::Status::NoChange,
          "no-change begin keeps the kernel NoChange status");
    check(!result.executed, "no-change result is not executed");
    check(!result.actualDelta.any(), "no-change result has no actual delta");
    check(!result.runtime.failed && !result.runtime.backendChanged,
          "no-change result has no runtime completion");
    check(changedCalls == 0, "no-change begin notifies nothing");
    check(runtime.setF0Calls == 0 && runtime.resetCalls == 0 && runtime.invalidateCalls == 0,
          "no-change begin runs no runtime command");
    const auto advanced = noChangeOperation.advance();
    check(advanced.status == PreferenceApplyOperation::Status::NoChange,
          "repeated advance keeps the NoChange result");
    check(sameProcessingState(readProcessingPreferenceState(preferences), initial),
          "no-change begin leaves preferences untouched");
}

void testStaticApply()
{
    TempPreferences temporary;
    RenderingPriority expectedPriority = RenderingPriority::GpuFirst;
    {
        AppPreferences preferences(temporary.options());
        preferences.setF0ModelType(kOtherF0Model);
        const auto initial = readProcessingPreferenceState(preferences);

        FakeRuntime runtime;
        int changedCalls = 0;
        std::vector<ProcessingPreferenceRuntimeCompletion> completions;
        ProcessingPreferencePatch patch;
        patch.f0ModelType = F0ModelType::FCPE;
        patch.renderingPriority = oppositePriority(initial.renderingPriority);
        expectedPriority = *patch.renderingPriority;

        const auto result = PreferenceApplyOperation::apply(
            preferences, patch, runtime.operations(),
            [&changedCalls] { ++changedCalls; },
            [&completions](ProcessingPreferenceRuntimeCompletion completion) {
                completions.push_back(std::move(completion));
            });
        check(result.status == ProcessingPreferenceApplyResult::Status::Applied, "static apply applies");
        check(result.succeeded(), "static apply succeeds");
        check(result.runtimeCompletionRequested,
              "static apply requests a runtime completion with a callback");
        check(result.delta.f0 && result.delta.priority, "static apply detects f0 and priority changes");
        check(result.before.f0ModelType == kOtherF0Model
                  && result.before.renderingPriority == initial.renderingPriority,
              "static apply reports the state before the change");
        check(runtime.setF0Calls == 1 && runtime.setF0Types.size() == 1
                  && runtime.setF0Types[0] == F0ModelType::FCPE,
              "static apply sets the requested F0 model");
        check(runtime.resetCalls == 1 && runtime.resetForceCpu.size() == 1
                  && static_cast<bool>(runtime.resetForceCpu[0])
                         == (patch.renderingPriority == RenderingPriority::CpuFirst),
              "static apply resets the inference backend with the requested priority");
        check(changedCalls == 1, "static apply notifies onPreferencesChanged once");
        const auto state = preferences.getState().shared;
        check(state.f0ModelType == F0ModelType::FCPE && state.renderingPriority == patch.renderingPriority,
              "static apply persists the F0 model and the priority");
        check(completions.empty(), "the completion callback waits for the runtime event");

        if (check(static_cast<bool>(runtime.runtimeCallback), "static apply installs the runtime callback"))
            runtime.runtimeCallback(ProcessingPreferenceRuntimeStatus::Changed, juce::String());
        check(completions.size() == 1 && !completions[0].failed && completions[0].backendChanged
                  && completions[0].failureReason.isEmpty(),
              "Changed completion is forwarded as backendChanged");

        preferences.setRenderingPriority(initial.renderingPriority);
        runtime = FakeRuntime{};
        completions.clear();
        changedCalls = 0;
        ProcessingPreferencePatch priorityPatch;
        priorityPatch.renderingPriority = patch.renderingPriority;
        const auto failedApply = PreferenceApplyOperation::apply(
            preferences, priorityPatch, runtime.operations(),
            [&changedCalls] { ++changedCalls; },
            [&completions](ProcessingPreferenceRuntimeCompletion completion) {
                completions.push_back(std::move(completion));
            });
        check(failedApply.status == ProcessingPreferenceApplyResult::Status::Applied
                  && failedApply.runtimeCompletionRequested,
              "a priority change with a callback requests the runtime completion");
        check(changedCalls == 1, "a priority change notifies onPreferencesChanged once");
        if (check(static_cast<bool>(runtime.runtimeCallback), "a priority change installs the runtime callback"))
            runtime.runtimeCallback(ProcessingPreferenceRuntimeStatus::Failed, "runtime_failed");
        check(completions.size() == 1 && completions[0].failed && !completions[0].backendChanged
                  && completions[0].failureReason == "runtime_failed",
              "Failed completion is forwarded with its reason");

        preferences.setRenderingPriority(initial.renderingPriority);
        runtime = FakeRuntime{};
        completions.clear();
        changedCalls = 0;
        const auto unchangedApply = PreferenceApplyOperation::apply(
            preferences, priorityPatch, runtime.operations(),
            [&changedCalls] { ++changedCalls; },
            [&completions](ProcessingPreferenceRuntimeCompletion completion) {
                completions.push_back(std::move(completion));
            });
        check(unchangedApply.status == ProcessingPreferenceApplyResult::Status::Applied
                  && unchangedApply.runtimeCompletionRequested,
              "an unchanged runtime completion is awaited after a priority change");
        if (check(static_cast<bool>(runtime.runtimeCallback), "unchanged apply installs the runtime callback"))
            runtime.runtimeCallback(ProcessingPreferenceRuntimeStatus::Unchanged, juce::String());
        check(completions.size() == 1 && !completions[0].failed && !completions[0].backendChanged
                  && completions[0].failureReason.isEmpty(),
              "Unchanged completion is forwarded without a backend change");

        preferences.setRenderingPriority(initial.renderingPriority);
        runtime = FakeRuntime{};
        changedCalls = 0;
        const auto noCallbackApply = PreferenceApplyOperation::apply(
            preferences, priorityPatch, runtime.operations(), [&changedCalls] { ++changedCalls; });
        check(noCallbackApply.status == ProcessingPreferenceApplyResult::Status::Applied,
              "static apply without a completion callback applies");
        check(!noCallbackApply.runtimeCompletionRequested,
              "a runtime completion is requested only with a completion callback");
        check(runtime.resetCalls == 1 && !runtime.runtimeCallback,
              "the runtime receives no completion callback when none was given");
        check(changedCalls == 1, "static apply without a completion callback notifies once");

        runtime = FakeRuntime{};
        changedCalls = 0;
        int unexpectedCompletions = 0;
        ProcessingPreferencePatch tuningPatch;
        tuningPatch.tuningHz = initial.tuningHz < 500.0f ? initial.tuningHz + 1.0f : initial.tuningHz - 1.0f;
        const auto tuningApply = PreferenceApplyOperation::apply(
            preferences, tuningPatch, runtime.operations(),
            [&changedCalls] { ++changedCalls; },
            [&unexpectedCompletions](ProcessingPreferenceRuntimeCompletion) { ++unexpectedCompletions; });
        check(tuningApply.status == ProcessingPreferenceApplyResult::Status::Applied,
              "a tuning change applies with a completion callback given");
        check(!tuningApply.runtimeCompletionRequested,
              "a non-priority change never requests a runtime completion");
        check(runtime.resetCalls == 0 && runtime.invalidateCalls == 0,
              "a tuning change runs no runtime command");
        check(changedCalls == 1 && unexpectedCompletions == 0,
              "a tuning change notifies once and completes nothing");

        const auto noChange = PreferenceApplyOperation::apply(
            preferences, ProcessingPreferencePatch{}, runtime.operations(),
            [&changedCalls] { ++changedCalls; },
            [&unexpectedCompletions](ProcessingPreferenceRuntimeCompletion) { ++unexpectedCompletions; });
        check(noChange.status == ProcessingPreferenceApplyResult::Status::NoChange
                  && !noChange.runtimeCompletionRequested,
              "an empty patch requests no runtime completion");
        check(changedCalls == 1 && unexpectedCompletions == 0,
              "an empty patch notifies nothing and completes nothing");
    }
    AppPreferences reopened(temporary.options());
    check(reopened.getState().shared.renderingPriority == expectedPriority,
          "the applied rendering priority persists");
}

void testInstanceSyncNonPriorityChange()
{
    TempPreferences temporary;
    AppPreferences preferences(temporary.options());
    const auto initial = readProcessingPreferenceState(preferences);

    FakeRuntime runtime;
    int changedCalls = 0;
    std::atomic<int> wakeCalls{0};
    ProcessingPreferencePatch patch;
    patch.tuningHz = initial.tuningHz < 500.0f ? initial.tuningHz + 1.0f : initial.tuningHz - 1.0f;
    patch.audioEditingScheme = oppositeScheme(initial.audioEditingScheme);
    patch.lightPitchCorrectionEnabled = !initial.lightPitchCorrectionEnabled;
    patch.experimentalFeaturesEnabled = !initial.experimentalFeaturesEnabled;
    patch.accessibilityModeEnabled = !initial.accessibilityModeEnabled;

    PreferenceApplyOperation operation(preferences, runtime.operations(), patch,
                                       [&changedCalls] { ++changedCalls; });
    operation.prepare();
    const auto requested = operation.requestedDelta();
    check(requested.tuning && requested.scheme && requested.lightPitch && requested.experimental
              && requested.accessibilityMode && !requested.priority && !requested.f0,
          "requested delta holds the non-priority changes");
    check(!requested.needsRuntimeCompletion(), "a non-priority delta needs no runtime completion");

    const auto result = operation.begin([&wakeCalls] { ++wakeCalls; });
    check(result.status == PreferenceApplyOperation::Status::Applied,
          "a non-priority change applies at once");
    check(result.applyStatus == ProcessingPreferenceApplyResult::Status::Applied,
          "a non-priority change keeps the kernel Applied status");
    check(result.executed, "a persisted change is executed");
    check(sameProcessingState(result.before, initial), "the instance reports the state before the change");
    check(result.after.tuningHz == patch.tuningHz
              && result.after.audioEditingScheme == patch.audioEditingScheme
              && result.after.lightPitchCorrectionEnabled == patch.lightPitchCorrectionEnabled
              && result.after.experimentalFeaturesEnabled == patch.experimentalFeaturesEnabled
              && result.after.accessibilityModeEnabled == patch.accessibilityModeEnabled,
          "after holds the applied values");
    check(result.actualDelta.tuning && result.actualDelta.scheme && result.actualDelta.lightPitch
              && result.actualDelta.experimental && result.actualDelta.accessibilityMode
              && !result.actualDelta.priority && !result.actualDelta.f0,
          "actual delta matches the applied changes");
    check(!result.runtime.failed && !result.runtime.backendChanged && result.runtime.failureReason.isEmpty(),
          "a non-priority change has no runtime completion");
    check(result.failureReason.isEmpty(), "an applied change has no failure reason");
    check(runtime.invalidateCalls == 1, "lightPitch invalidates all content caches once");
    check(runtime.resetCalls == 0 && runtime.setF0Calls == 0,
          "a non-priority change resets no backend and switches no F0 model");
    check(changedCalls == 1, "the preference-change notification runs once");
    check(wakeCalls.load() == 0, "a non-priority change never waits");
    const auto shared = preferences.getState().shared;
    check(shared.tuning.tuningHz == patch.tuningHz
              && shared.audioEditingScheme == patch.audioEditingScheme
              && shared.lightPitchCorrectionEnabled == patch.lightPitchCorrectionEnabled
              && shared.experimentalFeaturesEnabled == patch.experimentalFeaturesEnabled
              && shared.accessibilityModeEnabled == patch.accessibilityModeEnabled,
          "applied values are stored in the preferences");

    const auto advanced = operation.advance();
    check(advanced.status == PreferenceApplyOperation::Status::Applied && runtime.invalidateCalls == 1
              && changedCalls == 1 && wakeCalls.load() == 0,
          "repeated advance keeps the result and applies nothing");
}

void testInstanceF0ModelRejected()
{
    TempPreferences temporary;
    AppPreferences preferences(temporary.options());
    preferences.setF0ModelType(kOtherF0Model);
    const auto before = readProcessingPreferenceState(preferences);

    FakeRuntime runtime;
    runtime.setF0Result = [](F0ModelType, juce::String& failureReason) {
        failureReason = "model_denied";
        return false;
    };
    int changedCalls = 0;
    ProcessingPreferencePatch patch;
    patch.f0ModelType = F0ModelType::FCPE;

    PreferenceApplyOperation operation(preferences, runtime.operations(), patch,
                                       [&changedCalls] { ++changedCalls; });
    operation.prepare();
    const auto requested = operation.requestedDelta();
    check(requested.f0 && !requested.priority, "the F0 patch requests only the F0 change");

    const auto result = operation.begin({});
    check(result.status == PreferenceApplyOperation::Status::Rejected, "an F0 model rejection is Rejected");
    check(result.applyStatus == ProcessingPreferenceApplyResult::Status::F0ModelRejected,
          "an F0 model rejection keeps the kernel status");
    check(result.failureReason == "model_denied", "the rejection carries the kernel failure reason");
    check(!result.executed, "an F0 model rejection is not executed");
    check(!result.actualDelta.any(), "an F0 model rejection changes nothing");
    check(runtime.setF0Calls == 1 && runtime.resetCalls == 0 && runtime.invalidateCalls == 0,
          "an F0 model rejection runs only the F0 model command");
    check(changedCalls == 0, "an F0 model rejection notifies nothing");
    check(sameProcessingState(readProcessingPreferenceState(preferences), before),
          "an F0 model rejection writes no preference");
    check(preferences.getState().shared.f0ModelType == kOtherF0Model,
          "an F0 model rejection leaves the F0 model preference unchanged");
}

void testRuntimeCommandAndRestoreRejected()
{
    {
        TempPreferences temporary;
        AppPreferences preferences(temporary.options());
        const auto initial = readProcessingPreferenceState(preferences);

        FakeRuntime runtime;
        runtime.resetResult = false;
        int changedCalls = 0;
        std::atomic<int> wakeCalls{0};
        ProcessingPreferencePatch patch;
        patch.renderingPriority = oppositePriority(initial.renderingPriority);

        PreferenceApplyOperation operation(preferences, runtime.operations(), patch,
                                           [&changedCalls] { ++changedCalls; });
        operation.prepare();
        const auto result = operation.begin([&wakeCalls] { ++wakeCalls; });
        check(result.status == PreferenceApplyOperation::Status::Rejected,
              "a refused runtime command is Rejected");
        check(result.applyStatus == ProcessingPreferenceApplyResult::Status::RuntimeCommandRejected,
              "a refused runtime command keeps the kernel status");
        check(result.failureReason.isEmpty(), "a refused runtime command has no kernel failure reason");
        check(!result.executed, "a refused runtime command is not executed");
        check(!result.actualDelta.any(), "a refused runtime command changes no preference");
        check(!result.runtime.failed && !result.runtime.backendChanged,
              "a refused runtime command has no runtime completion");
        check(runtime.resetCalls == 1 && runtime.setF0Calls == 0 && runtime.invalidateCalls == 0,
              "a refused runtime command runs only the backend reset");
        check(changedCalls == 0, "a refused runtime command notifies nothing");
        check(wakeCalls.load() == 0, "a refused runtime command never waits");
        check(sameProcessingState(readProcessingPreferenceState(preferences), initial),
              "a refused runtime command writes no preference");
        check(operation.advance().status == PreferenceApplyOperation::Status::Rejected,
              "advance after a refused runtime command keeps Rejected");
    }
    {
        TempPreferences temporary;
        AppPreferences preferences(temporary.options());
        preferences.setF0ModelType(kOtherF0Model);
        const auto before = readProcessingPreferenceState(preferences);

        FakeRuntime runtime;
        runtime.resetResult = false;
        int setF0CallIndex = 0;
        runtime.setF0Result = [&setF0CallIndex](F0ModelType, juce::String& failureReason) {
            ++setF0CallIndex;
            if (setF0CallIndex == 1)
                return true;
            failureReason = "restore_failed";
            return false;
        };
        int changedCalls = 0;
        std::atomic<int> wakeCalls{0};
        ProcessingPreferencePatch patch;
        patch.f0ModelType = F0ModelType::FCPE;
        patch.renderingPriority = oppositePriority(before.renderingPriority);

        PreferenceApplyOperation operation(preferences, runtime.operations(), patch,
                                           [&changedCalls] { ++changedCalls; });
        operation.prepare();
        const auto requested = operation.requestedDelta();
        check(requested.f0 && requested.priority, "the patch requests the F0 model and the priority");

        const auto result = operation.begin([&wakeCalls] { ++wakeCalls; });
        check(result.status == PreferenceApplyOperation::Status::Rejected,
              "a failed F0 restore is Rejected");
        check(result.applyStatus == ProcessingPreferenceApplyResult::Status::F0RestoreRejected,
              "a failed F0 restore keeps the kernel status");
        check(result.failureReason == "restore_failed", "a failed F0 restore carries the kernel reason");
        check(result.executed, "a failed F0 restore is executed even without a persisted preference");
        check(!result.actualDelta.any(), "a failed F0 restore writes no preference delta");
        check(runtime.resetCalls == 1 && runtime.resetForceCpu.size() == 1
                  && static_cast<bool>(runtime.resetForceCpu[0])
                         == (patch.renderingPriority == RenderingPriority::CpuFirst),
              "the backend reset is requested once with the requested priority");
        check(runtime.setF0Calls == 2 && runtime.setF0Types.size() == 2
                  && runtime.setF0Types[0] == F0ModelType::FCPE && runtime.setF0Types[1] == kOtherF0Model,
              "the new F0 model is set first and the previous one is restored");
        check(runtime.invalidateCalls == 0, "a failed F0 restore invalidates no content");
        check(changedCalls == 0, "a failed F0 restore notifies nothing");
        check(wakeCalls.load() == 0, "a failed F0 restore never waits");
        check(sameProcessingState(readProcessingPreferenceState(preferences), before),
              "a failed F0 restore writes no new preference");
        check(preferences.getState().shared.f0ModelType == kOtherF0Model
                  && preferences.getState().shared.renderingPriority == before.renderingPriority,
              "a failed F0 restore leaves the stored preferences unchanged");
        check(operation.advance().status == PreferenceApplyOperation::Status::Rejected,
              "advance after a failed F0 restore keeps Rejected");
    }
}

void testInstanceAsyncCompletion()
{
    TempPreferences temporary;
    AppPreferences preferences(temporary.options());
    const auto initial = readProcessingPreferenceState(preferences);

    FakeRuntime runtime;
    int changedCalls = 0;
    std::atomic<int> wakeCalls{0};
    ProcessingPreferencePatch patch;
    patch.renderingPriority = oppositePriority(initial.renderingPriority);

    PreferenceApplyOperation operation(preferences, runtime.operations(), patch,
                                       [&changedCalls] { ++changedCalls; });
    operation.prepare();
    const auto waiting = operation.begin([&wakeCalls] { ++wakeCalls; });
    check(waiting.status == PreferenceApplyOperation::Status::Waiting,
          "begin waits for the requested runtime completion");
    check(waiting.applyStatus == ProcessingPreferenceApplyResult::Status::Applied,
          "the apply succeeded before waiting");
    check(waiting.before.renderingPriority == initial.renderingPriority
              && waiting.after.renderingPriority == patch.renderingPriority,
          "the completion result reports the persisted state");
    check(!waiting.executed, "executed is computed only for the final result");
    check(!waiting.runtime.failed && !waiting.runtime.backendChanged,
          "the waiting result has no runtime completion yet");
    check(preferences.getState().shared.renderingPriority == patch.renderingPriority,
          "the priority is persisted before waiting");
    check(changedCalls == 1, "onPreferencesChanged runs once before waiting");
    check(runtime.resetCalls == 1 && runtime.resetForceCpu.size() == 1
              && static_cast<bool>(runtime.resetForceCpu[0])
                     == (patch.renderingPriority == RenderingPriority::CpuFirst),
          "apply runs once before waiting");
    check(static_cast<bool>(runtime.runtimeCallback), "apply installs the runtime completion callback");
    check(wakeCalls.load() == 0, "no wake before the runtime completes");
    check(operation.advance().status == PreferenceApplyOperation::Status::Waiting,
          "advance waits while the runtime completion has not arrived");

    std::thread worker([callback = runtime.runtimeCallback] {
        callback(ProcessingPreferenceRuntimeStatus::Changed, juce::String());
    });
    worker.join();
    check(wakeCalls.load() == 1, "the runtime completion wakes once from another thread");

    const auto applied = operation.advance();
    check(applied.status == PreferenceApplyOperation::Status::Applied,
          "a Changed runtime completion finalizes Applied");
    check(applied.applyStatus == ProcessingPreferenceApplyResult::Status::Applied,
          "the final apply status is Applied");
    check(applied.runtime.backendChanged && !applied.runtime.failed
              && applied.runtime.failureReason.isEmpty(),
          "a Changed runtime completion records backendChanged");
    check(applied.actualDelta.priority, "the final actual delta holds the priority change");
    check(applied.executed, "a persisted priority change is executed");
    check(applied.failureReason.isEmpty(), "a successful final result has no failure reason");
    check(runtime.resetCalls == 1 && changedCalls == 1 && wakeCalls.load() == 1,
          "the final advance applies nothing again");
    const auto repeated = operation.advance();
    check(repeated.status == PreferenceApplyOperation::Status::Applied && repeated.runtime.backendChanged
              && runtime.resetCalls == 1 && changedCalls == 1 && wakeCalls.load() == 1,
          "a repeated advance returns the same final result");

    preferences.setRenderingPriority(initial.renderingPriority);
    runtime = FakeRuntime{};
    changedCalls = 0;
    wakeCalls.store(0);
    PreferenceApplyOperation failedOperation(preferences, runtime.operations(), patch,
                                             [&changedCalls] { ++changedCalls; });
    failedOperation.prepare();
    check(failedOperation.begin([&wakeCalls] { ++wakeCalls; }).status
              == PreferenceApplyOperation::Status::Waiting,
          "the failed case waits for the runtime completion");
    check(changedCalls == 1 && runtime.resetCalls == 1,
          "the failed case applies once before waiting");
    if (check(static_cast<bool>(runtime.runtimeCallback), "the failed case installs the runtime callback"))
        runtime.runtimeCallback(ProcessingPreferenceRuntimeStatus::Failed, "vocoder_failed");
    check(wakeCalls.load() == 1, "a Failed runtime completion wakes once");
    const auto failed = failedOperation.advance();
    check(failed.status == PreferenceApplyOperation::Status::RuntimeFailed,
          "a Failed runtime completion finalizes RuntimeFailed");
    check(failed.applyStatus == ProcessingPreferenceApplyResult::Status::Applied,
          "the failed runtime case keeps the kernel Applied status");
    check(failed.runtime.failed && !failed.runtime.backendChanged
              && failed.runtime.failureReason == "vocoder_failed",
          "a Failed runtime completion records its failure reason");
    check(failed.failureReason == "vocoder_failed", "the final result carries the runtime failure reason");
    check(failed.actualDelta.priority, "the failed runtime case reports the persisted priority change");
    check(failed.executed == (failed.actualDelta.any() || failed.runtime.backendChanged),
          "executed combines the actual delta and the runtime change");
    check(failed.executed, "a persisted priority change is executed on runtime failure");
    const auto failedAgain = failedOperation.advance();
    check(failedAgain.status == PreferenceApplyOperation::Status::RuntimeFailed
              && runtime.resetCalls == 1 && changedCalls == 1 && wakeCalls.load() == 1,
          "a repeated advance keeps RuntimeFailed and applies nothing");

    runtime = FakeRuntime{};
    changedCalls = 0;
    wakeCalls.store(0);
    ProcessingPreferencePatch backPatch;
    backPatch.renderingPriority = initial.renderingPriority;
    PreferenceApplyOperation unchangedOperation(preferences, runtime.operations(), backPatch,
                                                [&changedCalls] { ++changedCalls; });
    unchangedOperation.prepare();
    check(unchangedOperation.begin([&wakeCalls] { ++wakeCalls; }).status
              == PreferenceApplyOperation::Status::Waiting,
          "the unchanged case waits for the runtime completion");
    if (check(static_cast<bool>(runtime.runtimeCallback), "the unchanged case installs the runtime callback"))
        runtime.runtimeCallback(ProcessingPreferenceRuntimeStatus::Unchanged, juce::String());
    check(wakeCalls.load() == 1, "an Unchanged runtime completion wakes once");
    const auto unchanged = unchangedOperation.advance();
    check(unchanged.status == PreferenceApplyOperation::Status::Applied,
          "an Unchanged runtime completion finalizes Applied");
    check(!unchanged.runtime.failed && !unchanged.runtime.backendChanged
              && unchanged.runtime.failureReason.isEmpty(),
          "an Unchanged runtime completion records no backend change");
    check(unchanged.actualDelta.priority, "the unchanged runtime case reports the persisted priority change");
    check(unchanged.executed, "a persisted priority change is executed on an unchanged runtime");
    check(unchanged.failureReason.isEmpty(), "an Unchanged final result has no failure reason");
    check(runtime.resetCalls == 1 && changedCalls == 1 && wakeCalls.load() == 1,
          "the unchanged final advance applies nothing again");
}

void testEmptyWakeIsImmediate()
{
    TempPreferences temporary;
    AppPreferences preferences(temporary.options());
    const auto initial = readProcessingPreferenceState(preferences);

    FakeRuntime runtime;
    int changedCalls = 0;
    ProcessingPreferencePatch patch;
    patch.renderingPriority = oppositePriority(initial.renderingPriority);

    PreferenceApplyOperation operation(preferences, runtime.operations(), patch,
                                       [&changedCalls] { ++changedCalls; });
    operation.prepare();
    const auto result = operation.begin({});
    check(result.status == PreferenceApplyOperation::Status::Applied,
          "begin with no wake returns the final result at once");
    check(result.applyStatus == ProcessingPreferenceApplyResult::Status::Applied,
          "begin with no wake keeps the kernel Applied status");
    check(!result.runtime.failed && !result.runtime.backendChanged,
          "begin with no wake has no runtime completion");
    check(result.actualDelta.priority, "begin with no wake reports the priority change");
    check(result.executed, "begin with no wake executes the persisted change");
    check(preferences.getState().shared.renderingPriority == patch.renderingPriority,
          "begin with no wake persists the priority");
    check(changedCalls == 1, "begin with no wake notifies once");
    check(runtime.resetCalls == 1 && !runtime.runtimeCallback,
          "resetInferenceBackend gets no runtime callback without a wake");
    check(runtime.resetForceCpu.size() == 1
              && static_cast<bool>(runtime.resetForceCpu[0])
                     == (patch.renderingPriority == RenderingPriority::CpuFirst),
          "resetInferenceBackend gets the requested priority without a wake");
    const auto advanced = operation.advance();
    check(advanced.status == PreferenceApplyOperation::Status::Applied
              && runtime.resetCalls == 1 && changedCalls == 1,
          "advance after a final result applies nothing");

    preferences.setRenderingPriority(initial.renderingPriority);
    runtime = FakeRuntime{};
    runtime.resetResult = false;
    changedCalls = 0;
    PreferenceApplyOperation rejectedOperation(preferences, runtime.operations(), patch,
                                               [&changedCalls] { ++changedCalls; });
    rejectedOperation.prepare();
    const auto rejected = rejectedOperation.begin({});
    check(rejected.status == PreferenceApplyOperation::Status::Rejected,
          "begin with no wake returns a Rejected final result at once");
    check(rejected.applyStatus == ProcessingPreferenceApplyResult::Status::RuntimeCommandRejected,
          "begin with no wake keeps the kernel rejection status");
    check(!rejected.executed, "a rejected runtime command without a wake is not executed");
    check(!rejected.actualDelta.any(), "a rejected runtime command without a wake changes no preference");
    check(!rejected.runtime.failed, "a rejected runtime command has no runtime completion");
    check(runtime.resetCalls == 1 && !runtime.runtimeCallback,
          "a rejected runtime command gets no runtime callback without a wake");
    check(changedCalls == 0, "a rejected runtime command notifies nothing");
    check(sameProcessingState(readProcessingPreferenceState(preferences), initial),
          "a rejected runtime command without a wake writes no preference");
    const auto rejectedAgain = rejectedOperation.advance();
    check(rejectedAgain.status == PreferenceApplyOperation::Status::Rejected
              && runtime.resetCalls == 1 && changedCalls == 0,
          "advance after a final rejection applies nothing");
}

void testInstanceSynchronousRuntimeCompletion()
{
    TempPreferences temporary;
    AppPreferences preferences(temporary.options());
    const auto initial = readProcessingPreferenceState(preferences);

    FakeRuntime runtime;
    runtime.duringReset = [](const ProcessingPreferenceRuntimeCallback& callback) {
        if (callback)
            callback(ProcessingPreferenceRuntimeStatus::Changed, juce::String());
    };
    int changedCalls = 0;
    std::atomic<int> wakeCalls{0};
    ProcessingPreferencePatch patch;
    patch.renderingPriority = oppositePriority(initial.renderingPriority);

    PreferenceApplyOperation operation(preferences, runtime.operations(), patch,
                                       [&changedCalls] { ++changedCalls; });
    operation.prepare();
    const auto result = operation.begin([&wakeCalls] { ++wakeCalls; });
    check(result.status == PreferenceApplyOperation::Status::Applied,
          "a synchronous runtime completion finalizes begin");
    check(result.applyStatus == ProcessingPreferenceApplyResult::Status::Applied,
          "a synchronous runtime completion keeps the kernel Applied status");
    check(result.runtime.backendChanged && !result.runtime.failed,
          "a synchronous Changed completion records backendChanged");
    check(result.actualDelta.priority, "a synchronous runtime completion reports the priority delta");
    check(result.executed, "a synchronous runtime completion executes the persisted change");
    check(wakeCalls.load() == 1, "a synchronous runtime completion still wakes once");
    check(runtime.resetCalls == 1 && changedCalls == 1,
          "a synchronous runtime completion applies once");
    const auto advanced = operation.advance();
    check(advanced.status == PreferenceApplyOperation::Status::Applied
              && runtime.resetCalls == 1 && changedCalls == 1 && wakeCalls.load() == 1,
          "advance after a synchronous completion applies nothing");

    preferences.setRenderingPriority(initial.renderingPriority);
    runtime = FakeRuntime{};
    runtime.duringReset = [](const ProcessingPreferenceRuntimeCallback& callback) {
        if (callback)
            callback(ProcessingPreferenceRuntimeStatus::Failed, "sync_failed");
    };
    changedCalls = 0;
    wakeCalls.store(0);
    PreferenceApplyOperation failedOperation(preferences, runtime.operations(), patch,
                                             [&changedCalls] { ++changedCalls; });
    failedOperation.prepare();
    const auto failed = failedOperation.begin([&wakeCalls] { ++wakeCalls; });
    check(failed.status == PreferenceApplyOperation::Status::RuntimeFailed,
          "a synchronous Failed completion finalizes RuntimeFailed");
    check(failed.runtime.failed && !failed.runtime.backendChanged
              && failed.runtime.failureReason == "sync_failed",
          "a synchronous Failed completion records its failure reason");
    check(failed.failureReason == "sync_failed", "the synchronous failure carries the runtime reason");
    check(failed.actualDelta.priority, "a synchronous Failed completion reports the priority delta");
    check(failed.executed, "a synchronous Failed completion executes the persisted change");
    check(wakeCalls.load() == 1, "a synchronous Failed completion still wakes once");
    check(runtime.resetCalls == 1 && changedCalls == 1,
          "a synchronous Failed completion applies once");
}

} // namespace

int main()
{
    testPrepareReadsOnlyAndNoChange();
    testStaticApply();
    testInstanceSyncNonPriorityChange();
    testInstanceF0ModelRejected();
    testRuntimeCommandAndRestoreRejected();
    testInstanceAsyncCompletion();
    testEmptyWakeIsImmediate();
    testInstanceSynchronousRuntimeCompletion();

    if (failures == 0)
        std::puts("PreferenceApplyOperation tests passed.");
    return failures == 0 ? 0 : 1;
}

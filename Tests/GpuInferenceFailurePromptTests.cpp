// SPDX-License-Identifier: AGPL-3.0-or-later
#include "TestAssert.h"

#include "Editor/GpuInferenceFailurePrompt.h"
#include "Utils/AppPreferences.h"
#include "Utils/PreferenceApplyOperation.h"

#include <cstdio>
#include <deque>
#include <functional>
#include <utility>
#include <vector>

namespace {

using namespace OpenTune;

class TempPreferences
{
public:
    TempPreferences()
        : directory_(juce::File::getCurrentWorkingDirectory()
                         .getChildFile("OpenTuneGpuFailurePrompt-" + juce::Uuid().toString()))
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
    int resetCalls = 0;
    bool resetResult = true;
    bool resetForceCpu = false;
    ProcessingPreferenceRuntimeCallback runtimeCallback;

    ProcessingPreferenceRuntimeOperations operations()
    {
        ProcessingPreferenceRuntimeOperations operations;
        operations.resetInferenceBackend =
            [this](bool forceCpu, ProcessingPreferenceRuntimeCallback callback) {
                ++resetCalls;
                resetForceCpu = forceCpu;
                runtimeCallback = std::move(callback);
                return resetResult;
            };
        operations.invalidateAllContentCaches = [] {};
        return operations;
    }
};

void testGpuSwitchRetriesOnlyAfterLiveCompletion()
{
    TempPreferences temporary;
    AppPreferences preferences(temporary.options());
    FakeRuntime runtime;
    int changedCalls = 0;
    int retryCalls = 0;

    const auto result = applyGpuInferenceFailureSwitch(
        preferences, runtime.operations(),
        [&changedCalls] { ++changedCalls; },
        [&retryCalls] { ++retryCalls; });

    check(result.status == ProcessingPreferenceApplyResult::Status::Applied,
          "GPU failure switch applies the CPU-first preference");
    check(result.runtimeCompletionRequested, "GPU failure switch waits for runtime completion");
    check(runtime.resetCalls == 1 && runtime.resetForceCpu,
          "GPU failure switch requests a CPU-first runtime reset");
    check(changedCalls == 1, "GPU failure switch notifies preferences once");
    check(retryCalls == 0, "GPU failure switch must not retry before runtime completion");

    runtime.runtimeCallback(ProcessingPreferenceRuntimeStatus::Changed, {});
    check(retryCalls == 1, "Changed runtime completion retries exactly once");
}

void testGpuSwitchRetriesOnUnchangedAndSkipsFailedRejectedNoChange()
{
    {
        TempPreferences temporary;
        AppPreferences preferences(temporary.options());
        FakeRuntime runtime;
        int retryCalls = 0;
        const auto result = applyGpuInferenceFailureSwitch(
            preferences, runtime.operations(), {}, [&retryCalls] { ++retryCalls; });
        check(result.runtimeCompletionRequested, "Unchanged case still requests runtime completion");
        runtime.runtimeCallback(ProcessingPreferenceRuntimeStatus::Unchanged, {});
        check(retryCalls == 1, "Unchanged runtime completion retries exactly once");
    }

    {
        TempPreferences temporary;
        AppPreferences preferences(temporary.options());
        FakeRuntime runtime;
        int retryCalls = 0;
        const auto result = applyGpuInferenceFailureSwitch(
            preferences, runtime.operations(), {}, [&retryCalls] { ++retryCalls; });
        check(result.runtimeCompletionRequested, "Failed case still requests runtime completion");
        runtime.runtimeCallback(ProcessingPreferenceRuntimeStatus::Failed, "switch failed");
        check(retryCalls == 0, "Failed runtime completion must not retry");
    }

    {
        TempPreferences temporary;
        AppPreferences preferences(temporary.options());
        FakeRuntime runtime;
        runtime.resetResult = false;
        int retryCalls = 0;
        const auto result = applyGpuInferenceFailureSwitch(
            preferences, runtime.operations(), {}, [&retryCalls] { ++retryCalls; });
        check(result.status == ProcessingPreferenceApplyResult::Status::RuntimeCommandRejected,
              "rejected runtime command reports RuntimeCommandRejected");
        check(retryCalls == 0, "rejected runtime command must not retry");
    }

    {
        TempPreferences temporary;
        AppPreferences preferences(temporary.options());
        preferences.setRenderingPriority(RenderingPriority::CpuFirst);
        FakeRuntime runtime;
        int retryCalls = 0;
        const auto result = applyGpuInferenceFailureSwitch(
            preferences, runtime.operations(), {}, [&retryCalls] { ++retryCalls; });
        check(result.status == ProcessingPreferenceApplyResult::Status::NoChange,
              "already CPU-first switch reports NoChange");
        check(runtime.resetCalls == 0, "NoChange must not issue a second runtime reset");
        check(retryCalls == 0, "NoChange must not retry through a second trigger path");
    }
}

void testCollectGpuFailureKeysDeduplicatesInEventOrder()
{
    const ContentKey first{ DomainKind::StandaloneClip, 11, 0 };
    const ContentKey other{ DomainKind::StandaloneClip, 12, 0 };
    const ContentKey last{ DomainKind::StandaloneClip, 13, 0 };
    std::deque<OriginalF0FailureEvent> events;
    events.push_back({ first, "gpu", true });
    events.push_back({ first, "gpu-again", true });
    events.push_back({ other, "cpu", false });
    events.push_back({ last, "gpu", true });

    const auto keys = collectGpuFailureContentKeys(events);
    check(keys.size() == 2 && keys[0] == first && keys[1] == last,
          "GPU failure keys are deduplicated in first-seen order");
}

} // namespace

int main()
{
    testGpuSwitchRetriesOnlyAfterLiveCompletion();
    testGpuSwitchRetriesOnUnchangedAndSkipsFailedRejectedNoChange();
    testCollectGpuFailureKeysDeduplicatesInEventOrder();

    if (failures == 0)
        std::puts("GpuInferenceFailurePrompt tests passed.");
    return failures == 0 ? 0 : 1;
}

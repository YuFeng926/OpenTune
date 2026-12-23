#pragma once

#include "ConfirmDialogContent.h"
#include "../Content/OriginalF0FailureEvent.h"
#include "../Utils/AppLogger.h"
#include "../Utils/AppPreferences.h"
#include "../Utils/PreferenceApplyOperation.h"
#include "../Utils/LocalizationManager.h"

#include <algorithm>
#include <deque>
#include <functional>
#include <utility>
#include <vector>

namespace OpenTune {

/**
 * Applies the CPU-first switch and owns the single retry trigger: retryAfterSwitch runs
 * only from the runtime completion callback after the switch is live. NoChange and a
 * rejected or failed runtime switch leave the content untouched. Production
 * resetInferenceBackend delivers that callback on the message thread.
 */
inline ProcessingPreferenceApplyResult applyGpuInferenceFailureSwitch(
    AppPreferences& preferences,
    ProcessingPreferenceRuntimeOperations runtimeOperations,
    std::function<void()> onPreferencesChanged,
    std::function<void()> retryAfterSwitch)
{
    ProcessingPreferencePatch patch;
    patch.renderingPriority = RenderingPriority::CpuFirst;
    return PreferenceApplyOperation::apply(
        preferences, patch, runtimeOperations, std::move(onPreferencesChanged),
        [retry = std::move(retryAfterSwitch)](ProcessingPreferenceRuntimeCompletion completion) {
            if (!completion.failed && retry)
                retry();
        });
}

inline std::vector<ContentKey> collectGpuFailureContentKeys(
    const std::deque<OriginalF0FailureEvent>& events)
{
    std::vector<ContentKey> keys;
    for (const auto& event : events)
    {
        if (!event.gpuInferenceFailed)
            continue;
        if (std::find(keys.begin(), keys.end(), event.contentKey) == keys.end())
            keys.push_back(event.contentKey);
    }
    return keys;
}

/**
 * Runtime GPU inference failure prompt: asks whether to switch to CPU-first rendering.
 * "Yes" goes through the single preference apply kernel; once the runtime reports the
 * switch is live, retryAfterSwitch runs. "No" leaves the failed content untouched.
 * Lifetime follows ConfirmDialogContent's parent-destroyed contract.
 */
inline void showGpuInferenceFailurePrompt(juce::Component* parent,
                                          AppPreferences& preferences,
                                          ProcessingPreferenceRuntimeOperations runtimeOperations,
                                          std::function<void()> onPreferencesChanged,
                                          std::function<void()> retryAfterSwitch = {})
{
    auto* content = new ConfirmDialogContent(
        LOC(kGpuRenderingFailedTitle),
        LOC(kGpuRenderingFailedSwitchToCpu),
        {
            { LOC(kYes), [&preferences, runtimeOperations = std::move(runtimeOperations),
                          onPreferencesChanged = std::move(onPreferencesChanged),
                          retryAfterSwitch = std::move(retryAfterSwitch)] {
                applyGpuInferenceFailureSwitch(preferences, std::move(runtimeOperations),
                                               std::move(onPreferencesChanged),
                                               std::move(retryAfterSwitch));
            }, true },
            { LOC(kNo), nullptr }
        });
    ConfirmDialogContent::launch(content, parent);
}

/**
 * Consumes one batch of F0 failure events: a GPU runtime failure asks the CPU-first
 * question at most once per batch; all other failures keep the existing diagnostic.
 * After "Yes" actually switches the runtime, every distinct GPU-failed content in the
 * batch is retried through retryFailedContent. Both editors use this single consumer so
 * the per-batch gate and retry set exist in one place.
 */
inline void showOriginalF0FailureEvents(juce::Component* parent,
                                        AppPreferences& preferences,
                                        ProcessingPreferenceRuntimeOperations runtimeOperations,
                                        std::function<void()> onPreferencesChanged,
                                        const std::deque<OriginalF0FailureEvent>& events,
                                        std::function<void(const ContentKey&)> retryFailedContent = {})
{
    const auto gpuFailureKeys = collectGpuFailureContentKeys(events);

    bool gpuPromptShown = false;

    for (const auto& event : events)
    {
        if (event.gpuInferenceFailed)
        {
            if (!gpuPromptShown)
            {
                gpuPromptShown = true;
                std::function<void()> retryAfterSwitch;
                if (retryFailedContent)
                {
                    retryAfterSwitch = [keys = gpuFailureKeys, retryFailedContent] {
                        for (const auto& key : keys)
                            retryFailedContent(key);
                    };
                }
                showGpuInferenceFailurePrompt(parent, preferences, runtimeOperations,
                                              std::move(onPreferencesChanged),
                                              std::move(retryAfterSwitch));
            }
            continue;
        }

        const auto reason = event.reason.isNotEmpty()
            ? event.reason : LOC(kOriginalF0FailureReasonUnavailable);
        const auto summary = Loc::format(LOC(kOriginalF0FailureDetail),
            juce::String(static_cast<juce::int64>(event.contentKey.objectId)),
            getDomainKindName(event.contentKey.domainKind), reason);
        ConfirmDialogContent::showDiagnostic(
            parent, LOC(kOriginalF0FailureTitle), summary,
            AppLogger::makeDiagnosticText("OriginalF0/FCPE domain="
                + juce::String(getDomainKindName(event.contentKey.domainKind)) + " contentKey="
                + juce::String(static_cast<juce::int64>(event.contentKey.objectId)), reason));
    }
}

} // namespace OpenTune

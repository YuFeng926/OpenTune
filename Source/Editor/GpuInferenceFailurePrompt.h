#pragma once

#include "ConfirmDialogContent.h"
#include "../Content/OriginalF0FailureEvent.h"
#include "../Utils/AppLogger.h"
#include "../Utils/AppPreferences.h"
#include "../Utils/PreferenceApplyOperation.h"
#include "../Utils/LocalizationManager.h"

#include <deque>
#include <functional>
#include <utility>

namespace OpenTune {

/**
 * Runtime GPU inference failure prompt: asks whether to switch to CPU-first rendering.
 * "Yes" goes through the single preference apply kernel; no automatic retry is started.
 * Lifetime follows ConfirmDialogContent's parent-destroyed contract.
 */
inline void showGpuInferenceFailurePrompt(juce::Component* parent,
                                          AppPreferences& preferences,
                                          ProcessingPreferenceRuntimeOperations runtimeOperations,
                                          std::function<void()> onPreferencesChanged)
{
    auto* content = new ConfirmDialogContent(
        LOC(kGpuRenderingFailedTitle),
        LOC(kGpuRenderingFailedSwitchToCpu),
        {
            { LOC(kYes), [&preferences, runtimeOperations = std::move(runtimeOperations),
                          onPreferencesChanged = std::move(onPreferencesChanged)] {
                ProcessingPreferencePatch patch;
                patch.renderingPriority = RenderingPriority::CpuFirst;
                PreferenceApplyOperation::apply(preferences, patch, runtimeOperations, onPreferencesChanged);
            }, true },
            { LOC(kNo), nullptr }
        });
    ConfirmDialogContent::launch(content, parent);
}

/**
 * Consumes one batch of F0 failure events: a GPU runtime failure asks the CPU-first
 * question at most once per batch; all other failures keep the existing diagnostic.
 * Both editors use this single consumer so the per-batch gate exists in one place.
 */
inline void showOriginalF0FailureEvents(juce::Component* parent,
                                        AppPreferences& preferences,
                                        ProcessingPreferenceRuntimeOperations runtimeOperations,
                                        std::function<void()> onPreferencesChanged,
                                        const std::deque<OriginalF0FailureEvent>& events)
{
    bool gpuPromptShown = false;

    for (const auto& event : events)
    {
        if (event.gpuInferenceFailed)
        {
            if (!gpuPromptShown)
            {
                gpuPromptShown = true;
                showGpuInferenceFailurePrompt(parent, preferences, runtimeOperations,
                                              onPreferencesChanged);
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

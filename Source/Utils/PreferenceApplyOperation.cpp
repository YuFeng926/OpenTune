// SPDX-License-Identifier: AGPL-3.0-or-later
#include "PreferenceApplyOperation.h"

#include <utility>

namespace OpenTune {

namespace {

bool isRejection(ProcessingPreferenceApplyResult::Status status) noexcept
{
    switch (status) {
        case ProcessingPreferenceApplyResult::Status::F0ModelRejected:
        case ProcessingPreferenceApplyResult::Status::RuntimeCommandRejected:
        case ProcessingPreferenceApplyResult::Status::F0RestoreRejected:
            return true;
        case ProcessingPreferenceApplyResult::Status::Applied:
        case ProcessingPreferenceApplyResult::Status::NoChange:
            return false;
    }
    return false;
}

} // namespace

PreferenceApplyOperation::PreferenceApplyOperation(AppPreferences& preferences,
                                                   const ProcessingPreferenceRuntimeOperations& runtimeOperations,
                                                   const ProcessingPreferencePatch& patch,
                                                   std::function<void()> onPreferencesChanged)
    : preferences_(preferences)
    , runtimeOperations_(runtimeOperations)
    , patch_(patch)
    , onPreferencesChanged_(std::move(onPreferencesChanged))
{
}

ProcessingPreferenceApplyResult PreferenceApplyOperation::apply(
    AppPreferences& preferences,
    const ProcessingPreferencePatch& patch,
    const ProcessingPreferenceRuntimeOperations& runtimeOperations,
    std::function<void()> onPreferencesChanged,
    std::function<void(ProcessingPreferenceRuntimeCompletion)> onRuntimeCompletion)
{
    ProcessingPreferenceApplyResult result;
    result.before = readProcessingPreferenceState(preferences);
    result.delta = computeProcessingPreferenceDelta(result.before, patch);
    if (!result.delta.any())
        return result;

    if (result.delta.f0
        && !runtimeOperations.setF0ModelType(*patch.f0ModelType, result.failureReason)) {
        result.status = ProcessingPreferenceApplyResult::Status::F0ModelRejected;
        return result;
    }

    const bool hasRuntimeCompletion = static_cast<bool>(onRuntimeCompletion);
    ProcessingPreferenceRuntimeCallback runtimeCallback;
    if (hasRuntimeCompletion) {
        runtimeCallback = [completion = std::move(onRuntimeCompletion)](
            ProcessingPreferenceRuntimeStatus status, const juce::String& reason) {
            ProcessingPreferenceRuntimeCompletion result;
            result.failed = status == ProcessingPreferenceRuntimeStatus::Failed;
            result.backendChanged = status == ProcessingPreferenceRuntimeStatus::Changed;
            if (result.failed)
                result.failureReason = reason;
            completion(std::move(result));
        };
    }

    bool runtimeCommandAccepted = true;
    if (result.delta.priority) {
        runtimeCommandAccepted = runtimeOperations.resetInferenceBackend(
            *patch.renderingPriority == RenderingPriority::CpuFirst, std::move(runtimeCallback));
    }

    if (!runtimeCommandAccepted) {
        if (result.delta.f0) {
            juce::String restoreFailure;
            if (!runtimeOperations.setF0ModelType(result.before.f0ModelType, restoreFailure)) {
                result.status = ProcessingPreferenceApplyResult::Status::F0RestoreRejected;
                result.failureReason = std::move(restoreFailure);
                return result;
            }
        }
        result.status = ProcessingPreferenceApplyResult::Status::RuntimeCommandRejected;
        return result;
    }

    if (result.delta.priority && hasRuntimeCompletion)
        result.runtimeCompletionRequested = true;

    if (result.delta.tuning) {
        TuningConfig::TuningSettings tuning;
        tuning.tuningHz = *patch.tuningHz;
        preferences.setTuning(tuning);
    }
    if (result.delta.scheme)
        preferences.setAudioEditingScheme(*patch.audioEditingScheme);
    if (result.delta.lightPitch) {
        preferences.setLightPitchCorrectionEnabled(*patch.lightPitchCorrectionEnabled);
        // 开关改变路由参数：旧 PCM 立即作废、播放退回干声，并立即排队整段重算，
        // 重算完成后恢复湿声。入队瞬间的开关值随 RenderJob 一起定型。
        runtimeOperations.invalidateAllContentCaches();
    }
    if (result.delta.experimental)
        preferences.setExperimentalFeaturesEnabled(*patch.experimentalFeaturesEnabled);
    if (result.delta.priority)
        preferences.setRenderingPriority(*patch.renderingPriority);
    if (result.delta.f0)
        preferences.setF0ModelType(*patch.f0ModelType);
    if (result.delta.accessibilityMode)
        preferences.setAccessibilityModeEnabled(*patch.accessibilityModeEnabled);

    if (onPreferencesChanged)
        onPreferencesChanged();
    result.status = ProcessingPreferenceApplyResult::Status::Applied;
    return result;
}

void PreferenceApplyOperation::prepare()
{
    preparedBefore_ = readProcessingPreferenceState(preferences_);
    requestedDelta_ = computeProcessingPreferenceDelta(preparedBefore_, patch_);
}

PreferenceApplyOperation::Result PreferenceApplyOperation::begin(std::function<void()> wake)
{
    auto state = std::make_shared<RuntimeCompletionState>();
    state->wake = std::move(wake);
    runtime_ = state;

    std::function<void(ProcessingPreferenceRuntimeCompletion)> onRuntimeCompletion;
    if (state->wake) {
        onRuntimeCompletion = [state](ProcessingPreferenceRuntimeCompletion completion) {
            {
                const std::lock_guard<std::mutex> lock(state->mutex);
                state->value = std::move(completion);
                state->ready = true;
            }
            if (state->wake)
                state->wake();
        };
    }

    const auto applied = apply(preferences_, patch_, runtimeOperations_, onPreferencesChanged_,
                               std::move(onRuntimeCompletion));
    result_.applyStatus = applied.status;
    result_.before = applied.before;
    result_.after = readProcessingPreferenceState(preferences_);
    result_.actualDelta = diffProcessingPreferenceStates(result_.before, result_.after);
    result_.runtime = {};
    result_.failureReason = applied.failureReason;
    result_.executed = false;

    if (isRejection(applied.status))
        return finalize({});

    if (applied.runtimeCompletionRequested) {
        ProcessingPreferenceRuntimeCompletion completion;
        bool ready = false;
        {
            const std::lock_guard<std::mutex> lock(runtime_->mutex);
            ready = runtime_->ready;
            if (ready)
                completion = runtime_->value;
        }
        if (!ready) {
            result_.status = Status::Waiting;
            return result_;
        }
        return finalize(completion);
    }
    return finalize({});
}

PreferenceApplyOperation::Result PreferenceApplyOperation::advance()
{
    if (result_.status != Status::Waiting || !runtime_)
        return result_;
    ProcessingPreferenceRuntimeCompletion completion;
    {
        const std::lock_guard<std::mutex> lock(runtime_->mutex);
        if (!runtime_->ready)
            return result_;
        completion = runtime_->value;
    }
    return finalize(completion);
}

PreferenceApplyOperation::Result PreferenceApplyOperation::finalize(
    const ProcessingPreferenceRuntimeCompletion& completion)
{
    result_.runtime = completion;
    if (isRejection(result_.applyStatus)) {
        result_.status = Status::Rejected;
    } else if (result_.runtime.failed) {
        result_.status = Status::RuntimeFailed;
        result_.failureReason = result_.runtime.failureReason;
    } else if (result_.applyStatus == ProcessingPreferenceApplyResult::Status::NoChange) {
        result_.status = Status::NoChange;
    } else {
        result_.status = Status::Applied;
    }
    result_.executed = result_.applyStatus == ProcessingPreferenceApplyResult::Status::F0RestoreRejected
        || result_.actualDelta.any() || result_.runtime.backendChanged;
    return result_;
}

} // namespace OpenTune

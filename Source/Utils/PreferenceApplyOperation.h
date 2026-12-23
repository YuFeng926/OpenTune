// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "AppPreferences.h"

#include <functional>
#include <memory>
#include <mutex>

namespace OpenTune {

/**
 * Product operation applying one ProcessingPreferencePatch: prepare reads the current state and the
 * requested delta; begin runs the single apply kernel on the message thread (F0/runtime admission,
 * persistence, notification) and, when a priority change requested a runtime completion and a wake
 * callback was given, waits for that runtime event; advance turns the stored completion fact into the
 * final result.
 *
 * Message thread: construction, prepare, begin, advance and the static apply. The runtime completion
 * callback may come from any thread: it only records its fact in shared state and calls wake; it never
 * touches the preferences or the operation. Destroying the operation does not wait for that callback.
 * The static apply forwards onRuntimeCompletion on the runtime's delivery thread.
 */
class PreferenceApplyOperation
{
public:
    enum class Status
    {
        Waiting,
        Applied,
        NoChange,
        Rejected,
        RuntimeFailed
    };

    struct Result
    {
        Status status = Status::Waiting;
        ProcessingPreferenceApplyResult::Status applyStatus = ProcessingPreferenceApplyResult::Status::NoChange;
        ProcessingPreferenceState before;
        ProcessingPreferenceState after;
        ProcessingPreferenceDelta actualDelta;
        ProcessingPreferenceRuntimeCompletion runtime;
        /** F0RestoreRejected || actualDelta.any() || runtime.backendChanged; computed for a final result only. */
        bool executed = false;
        /** The kernel's refusal reason (Rejected) or the runtime's failure reason (RuntimeFailed). */
        juce::String failureReason;
    };

    PreferenceApplyOperation(AppPreferences& preferences,
                             const ProcessingPreferenceRuntimeOperations& runtimeOperations,
                             const ProcessingPreferencePatch& patch,
                             std::function<void()> onPreferencesChanged);

    /** The single apply kernel: change detection, runtime admission, persistence, preference-change
        notification and runtime callback bridging. Message thread. */
    static ProcessingPreferenceApplyResult apply(
        AppPreferences& preferences,
        const ProcessingPreferencePatch& patch,
        const ProcessingPreferenceRuntimeOperations& runtimeOperations,
        std::function<void()> onPreferencesChanged = {},
        std::function<void(ProcessingPreferenceRuntimeCompletion)> onRuntimeCompletion = {});

    /** Reads the state and the requested delta; writes no preference and runs no runtime command. */
    void prepare();
    const ProcessingPreferenceDelta& requestedDelta() const noexcept { return requestedDelta_; }

    /** Applies the patch once on the message thread. With a non-empty wake, a requested runtime completion
        leaves the result Waiting until advance(); otherwise the final result is returned at once. */
    Result begin(std::function<void()> wake);
    /** Message thread: the current result, finalized once the requested runtime completion has arrived. */
    Result advance();

private:
    struct RuntimeCompletionState
    {
        std::mutex mutex;
        bool ready = false;
        ProcessingPreferenceRuntimeCompletion value;
        std::function<void()> wake;
    };

    Result finalize(const ProcessingPreferenceRuntimeCompletion& completion);

    AppPreferences& preferences_;
    ProcessingPreferenceRuntimeOperations runtimeOperations_;
    ProcessingPreferencePatch patch_;
    std::function<void()> onPreferencesChanged_;
    ProcessingPreferenceState preparedBefore_;
    ProcessingPreferenceDelta requestedDelta_;
    std::shared_ptr<RuntimeCompletionState> runtime_;
    Result result_;
};

} // namespace OpenTune

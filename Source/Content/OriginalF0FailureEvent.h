#pragma once

#include "ContentKey.h"
#include <juce_core/juce_core.h>

namespace OpenTune {

struct OriginalF0FailureEvent
{
    ContentKey contentKey;
    juce::String reason;
    // True only when the backend selected for this run was non-CPU and the Run
    // threw a non-cancellation ORT exception. Not an ErrorCode; SetTerminate
    // cancellation, model/session creation, init, empty result, queue
    // rejection, submit failure and write-back failure are all false.
    bool gpuInferenceFailed{false};
};

} // namespace OpenTune

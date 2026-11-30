// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

namespace OpenTune {

class StandaloneUiControl;

/**
 * What the product keeps of the Standalone control API: its lifetime, and the place the editor's side of it
 * is registered. The implementation is the control API's own (Source/Control); a build that does not contain
 * the API gets the stub factory, and a run-time switch that is off makes the factory answer nullptr, so every
 * call site below is a null check of the same kind.
 *
 * Threading: message thread, like the processor.
 */
class StandaloneProcessorControl
{
public:
    virtual ~StandaloneProcessorControl() = default;

    /** Posts the start of the API to the message thread. Creating the API reads the run-time options and starts
        nothing; a disabled API is never created at all. */
    virtual void scheduleStart() = 0;

    /** Stops the API; idempotent and never throws. */
    virtual void stop() = 0;

    /** Wakes the active jobs after a processor or editor state event. */
    virtual void wakeJobs() = 0;

    /** Registers the editor's side of the API, or unregisters it with nullptr. */
    virtual void setUiControl(StandaloneUiControl* uiControl) = 0;
};

} // namespace OpenTune

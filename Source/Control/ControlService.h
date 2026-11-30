// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "ControlApiOptions.h"
#include "ControlDiscovery.h"
#include "ControlMessageThread.h"

#include <atomic>
#include <memory>
#include <string>

namespace OpenTune {

class ControlDispatcher;
class ControlJobs;
class ControlServer;
class StandaloneUiControl;
class OpenTuneAudioProcessor;

/**
 * The control API of one OpenTune Standalone processor. A facade that owns the listener
 * (ControlServer, which also writes and deletes the discovery file through ControlDiscovery), the
 * message-thread marshalling (ControlMessageThread), the dispatcher (ControlDispatcher, the listener's
 * request handler) and the jobs (ControlJobs); it keeps the editor's StandaloneUiControl pointer.
 *
 * Lifecycle:
 * - makeProcessorControl() (Source/Control/ControlProcessorHost.cpp) creates the service, and the processor
 *   constructor calls scheduleStart() on the returned StandaloneProcessorControl. Creating the service only
 *   reads the run-time options; it starts no thread and touches no file. The factory answers nullptr when the
 *   API is not enabled at run time, so OpenTune then behaves exactly as without the control API.
 * - When the API is enabled, scheduleStart() posts start() to the message thread, guarded by the
 *   liveness token of the marshalling: start() runs after the constructor has returned, and never
 *   after stop() or the destruction of the service.
 * - start() initialises the OpenTune runtime with OpenTuneAudioProcessor::ensureRuntimeInitialized()
 *   and only when that succeeds creates and starts the listener, which writes the discovery file and,
 *   with --control-api-ready-file=, the ready file.
 * - The factory that owns the service stops it through StandaloneProcessorControl::stop() before the
 *   processor releases its state, so the destructor always finds it stopped.
 *
 * Errors: nothing propagates to the processor. Every reason not to start is logged through AppLogger
 * (never with the token or the server proof) and the API stays off; OpenTune runs normally.
 *
 * Logging from network threads: the listener's diagnostic sink goes through a gate that stop() closes
 * while holding the gate's mutex. After stop() returns, no connection thread can reach AppLogger
 * through this service any more, not even one that stop() had to detach; the sink captures only the
 * gate, never the service or the processor.
 *
 * Threading: message thread.
 */
class ControlService
{
public:
    /** Message thread. Reads the command line (juce::JUCEApplicationBase::getCommandLineParameterArray)
        and the environment; starts nothing. */
    explicit ControlService(OpenTuneAudioProcessor& processor);
    /** Calls stop(). */
    ~ControlService();

    ControlService(const ControlService&) = delete;
    ControlService& operator=(const ControlService&) = delete;

    /** Called once at the end of the processor constructor. Posts start() to the message thread when the
        API is enabled at run time; otherwise does nothing at all. */
    void scheduleStart();

    /**
     * Starts the API when it is enabled and the options are valid: OpenTune runtime first, then the
     * listener. Runs at most once; returns whether the API is listening. Failures are logged, never
     * thrown. Normally called by the function scheduleStart() posted.
     */
    bool start();

    /**
     * Stops the service in this order: sets the stop flag (requests are answered with
     * SHUTTING_DOWN from now on); kills the liveness token, which wakes every thread waiting for the
     * message thread and turns every function still queued for it into a no-op; stops the jobs (job.get
     * and job.cancel answer SHUTTING_DOWN from now on, no job work runs again, and the work of every job
     * is destroyed once the steps in flight return); joins the dispatch deadline worker
     * (ControlMessageThread::stop()); stops the listener (its own stop flag, SHUTTING_DOWN for new
     * requests, then sessions and listener close, threads are joined with a bounded wait, the discovery
     * file is deleted); deletes the ready file if it still holds what this instance wrote; closes the log
     * gate. Message thread; idempotent and re-entrant (a nested call returns at once); never throws.
     */
    void stop() noexcept;

    /** Wake active jobs after a processor or editor state event. Message thread. */
    void wakeJobs() const noexcept;
    /** Registers the editor's side of the API, or unregisters it with nullptr. Message thread. */
    void setUiControl(StandaloneUiControl* uiControl) noexcept { uiControl_ = uiControl; }

    /** The identity this binary publishes in the discovery file: OPENTUNE_VERSION and the values
        cmake/OpenTuneControl.cmake records when it configures the build. */
    static ControlBuildIdentity buildIdentity();

private:
    struct LogGate;

    bool startListening();
    void withdrawReadyFile();
    void log(const std::string& message) const;

    OpenTuneAudioProcessor& processor_;
    ControlApiOptions options_;
    ControlMessageThread messageThread_;
    std::shared_ptr<LogGate> logGate_;
    std::unique_ptr<ControlServer> server_;
    std::shared_ptr<ControlDispatcher> dispatcher_;
    std::unique_ptr<ControlJobs> jobs_;
    StandaloneUiControl* uiControl_ = nullptr;
    /** Content of the ready file as this instance wrote it; empty when it wrote none. */
    std::string readyFileContent_;
    bool startScheduled_ = false;
    bool startAttempted_ = false;
    bool stopCalled_ = false;
    std::atomic<bool> running_{false};
};

} // namespace OpenTune

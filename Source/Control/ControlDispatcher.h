// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "ControlServer.h"
#include "ControlMessageThread.h"
#include "Ops/OpsRegistry.h"

#include <atomic>
#include <functional>
#include <string>
#include <vector>

namespace OpenTune {

class ControlJobs;
class StandaloneUiControl;
class OpenTuneAudioProcessor;

/**
 * The listener's request handler (ControlServerConfig::handler). The listener looks up the method in
 * the dispatcher's registry and checks the required capability. For each accepted ordinary request, the dispatcher:
 * 1. answers SHUTTING_DOWN once serverStopping() began (a request can pass the listener's own stop check
 *    just before the flag is set and reach the handler afterwards);
 * 2. checks params on the network thread (shape and ranges only, never OpenTune state):
 *    INVALID_ARGUMENT(invalid_params);
 * 3. submits the method asynchronously to the message thread, with the dispatch timeout of the limits.
 *    A request that has not started within it is abandoned and answered with TIMEOUT(dispatch_timeout),
 *    executed false, and never runs later. Started work reports its actual result; stop() resolves work
 *    that has not started with SHUTTING_DOWN.
 *    A method whose schema says x-otcp.mainThread false (ControlMethod::runOffMainThread, app.getLog)
 *    runs on the connection thread instead, with the immutable facts snapshot only: it never waits for
 *    the message thread, so it never answers TIMEOUT;
 * 4. maps the method's Result to the response: the result object, or the error that controlMapError
 *    gives (the only place where OpenTune errors become protocol errors). `executed` is what the
 *    operation stated (controlOpError or controlOpErrorAfterChange); for any other failure of a write
 *    it is true, because the write may have changed state;
 * 5. for a method that ends the instance (app.quit: ControlOpContext::endInstanceAfterReply), after the
 *    complete reply including LF is written or sending ends with failure/closure, posts the exit step. The dispatcher is
 *    in the stopping state from the moment the method returned its result, so that every other request is answered
 *    with SHUTTING_DOWN; the exit step stops the control service (connections close, the discovery file goes) and
 *    quits the application.
 *
 * job.get and job.cancel are ordinary methods of the message thread: the jobs registry is reached in step 3
 * like every other method, and both answer at once with the snapshot of the job.
 *
 * Every access to OpenTune state goes through ControlOpContext, which refuses any thread other than the
 * message thread, always (not only in debug builds). Methods that run off the message thread get no
 * ControlOpContext at all.
 *
 * Main-thread requests leave the connection reader available after submission. Submissions from one
 * session reach the message thread in arrival order; different sessions
 * do not wait for each other.
 *
 * Threading: prepareInstance() completes on the start thread before any connection thread can call
 * handleRequest(). serverStopping() may run concurrently with requests.
 */
class ControlDispatcher final : public ControlRequestHandler
{
public:
    /** What the dispatcher works with. */
    struct Setup
    {
        /** Initialised (ensureRuntimeInitialized()) before the listener starts; reached only on the
            message thread, while the liveness token of messageThread is alive. */
        OpenTuneAudioProcessor* processor = nullptr;
        ControlMessageThread::Handle messageThread;
        /** The limits of the listener; session.info reports them, dispatchTimeoutMs bounds the wait. */
        ControlLimits limits;
        /** The build identity of the listener, for session.info. */
        ControlBuildIdentity build;
        /** The editor's bridge, or nullptr; called on the message thread for each request. */
        std::function<StandaloneUiControl*()> uiBridge;
        /** The jobs of the instance (job.get, job.cancel and the methods that start jobs); stopped by
            ControlService::stop() before the listener. */
        ControlJobs* jobs = nullptr;
    };

    explicit ControlDispatcher(Setup setup);

    std::vector<std::string> prepareInstance(std::string instanceId, std::vector<std::string> secrets) override;
    const ControlMethod* findMethod(const std::string& name) const override;
    void handleRequest(const ControlMethod& method, ControlRequest request, ControlCompletion completion) override;
    /** From now on every request is answered with SHUTTING_DOWN, also one that is waiting for the
        message thread and has not started yet. */
    void serverStopping() override;

private:
    struct Outcome;

    void execute(const ControlMethod& method, const void* parsed, Outcome& outcome);
    void executeOffMainThread(const ControlMethod& method, const void* parsed, Outcome& outcome);
    static void respond(Outcome& outcome, const ControlCompletion& completion,
                        ControlMessageThread::Handle messageThread);

    Setup setup_;
    ControlMethodTable methods_;
    ControlInstanceFacts facts_;
    std::atomic<bool> stopping_{false};
};

} // namespace OpenTune

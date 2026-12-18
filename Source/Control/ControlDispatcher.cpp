// SPDX-License-Identifier: AGPL-3.0-or-later
#include "ControlDispatcher.h"

#include "ContentHandles.h"
#include "ControlJobs.h"
#include "ControlLogTail.h"
#include "ControlMessageThread.h"

#include "Utils/AppLogger.h"

#include <juce_events/juce_events.h>

#include <memory>
#include <optional>
#include <utility>

namespace OpenTune {

/** What execute() produced on the message thread, read by its asynchronous completion. */
struct ControlDispatcher::Outcome
{
    std::optional<JsonValue> result;
    ControlErrorReply error;
    /** `executed` of the error: whether state may have changed. */
    bool executed = false;
    /** The method ended the instance (ControlOpContext::endInstanceAfterReply): what handleRequest() posts to the
        message thread once the result is written. Only with a result. */
    std::function<void()> afterReply;
};

namespace {

void logFailure(const std::string& method, const char* what)
{
    // The method name is one of the registered protocol names; nothing of the request is logged.
    AppLogger::logNoThrow(juce::String("control API: ") + juce::String(method) + " " + what);
}

} // namespace

ControlDispatcher::ControlDispatcher(Setup setup) : setup_(std::move(setup))
{
    jassert(setup_.processor != nullptr && setup_.messageThread.isAlive());
    registerControlMethods(methods_);
    facts_.limits = setup_.limits;
    facts_.build = setup_.build;
    facts_.capabilities = methods_.capabilities();
    // app.getLog runs on connection threads. Resolve the home directory once on the message thread.
    facts_.homeDirectorySpellings = controlHomeDirectorySpellings(
        juce::File::getSpecialLocation(juce::File::userHomeDirectory).getFullPathName().toStdString());
}

std::vector<std::string> ControlDispatcher::prepareInstance(std::string instanceId, std::vector<std::string> secrets)
{
    facts_.instanceId = std::move(instanceId);
    facts_.redactionSecrets = std::move(secrets);
    if (setup_.jobs != nullptr)
        setup_.jobs->setInstanceShort(controlInstanceShort(facts_.instanceId));
    return facts_.capabilities;
}

void ControlDispatcher::serverStopping()
{
    // Both incoming requests and work queued on the message thread check this flag before running.
    stopping_ = true;
}

const ControlMethod* ControlDispatcher::findMethod(const std::string& name) const
{
    return methods_.find(name);
}

void ControlDispatcher::handleRequest(const ControlMethod& method, ControlRequest request, ControlCompletion completion)
{
    if (stopping_.load()) {
        completion.respondError("SHUTTING_DOWN", {}, "the control API is stopping", false);
        return;
    }
    // Network thread: the shape of params only.
    std::shared_ptr<const void> parsed;
    std::string why;
    if (!method.parse(request.params, parsed, why)) {
        completion.respondError("INVALID_ARGUMENT", "invalid_params", why, false);
        return;
    }

    auto outcome = std::make_shared<Outcome>();
    if (!method.mainThread) {
        // x-otcp.mainThread false without a run on the message thread (app.getLog): runs here, on the
        // connection thread, with the instance facts only, so a busy main thread never delays it and it
        // never answers TIMEOUT.
        executeOffMainThread(method, parsed.get(), *outcome);
        respond(*outcome, completion, setup_.messageThread);
        return;
    }
    setup_.messageThread.submit(
        [this, method = &method, parsed, outcome] { execute(*method, parsed.get(), *outcome); },
        setup_.limits.dispatchTimeoutMs,
        [name = method.name, write = method.write, messageThread = setup_.messageThread, outcome, completion]
        (ControlMessageThread::CallResult callResult) {
            switch (callResult) {
                case ControlMessageThread::CallResult::Done:
                    respond(*outcome, completion, messageThread);
                    return;
                case ControlMessageThread::CallResult::Failed:
                    logFailure(name, "failed on the message thread");
                    completion.respondError("INTERNAL", {}, "the method failed", write);
                    return;
                case ControlMessageThread::CallResult::TimedOut:
                    completion.respondError("TIMEOUT", "dispatch_timeout",
                                            "the request did not start on the main thread within dispatchTimeoutMs",
                                            false);
                    return;
                case ControlMessageThread::CallResult::Stopped:
                case ControlMessageThread::CallResult::NotPosted:
                    completion.respondError("SHUTTING_DOWN", {}, "the control API is stopping", false);
                    return;
            }
        });
}

void ControlDispatcher::execute(const ControlMethod& method, const void* parsed, Outcome& outcome)
{
    // Always on: only the message thread may run methods (submit() guarantees it; this check proves it).
    if (!juce::MessageManager::existsAndIsCurrentThread()) {
        jassertfalse;
        outcome.error = {"INTERNAL", "", "the method was not run on the main thread"};
        return;
    }
    if (stopping_.load()) {
        outcome.error = {"SHUTTING_DOWN", "", "the control API is stopping"};
        return;
    }
    try {
        ControlOpContext context(*setup_.processor, setup_.uiBridge(), facts_, setup_.jobs, setup_.uiBridge);
        auto result = method.run(context, parsed);
        if (result.ok()) {
            outcome.result = std::move(result).value();
            if (auto action = context.takeEndInstanceAction()) {
                // The method decided to end the instance (app.quit). The stopping state starts here, on the message
                // thread and before any other request can run: a request of another session that was queued behind this
                // one is answered with SHUTTING_DOWN and cannot change what the method has just checked. The result
                // itself is still written (respond() does not look at the flag), and the exit step follows it.
                serverStopping();
                outcome.afterReply = std::move(action);
            }
        } else {
            outcome.error = controlMapError(result.error());
            outcome.error.extraData = context.errorData();
            // As the operation stated it: controlOpError fails before any change, controlOpErrorAfterChange
            // after one. Another error of a write may have changed state.
            outcome.executed = outcome.error.executed.value_or(method.write);
        }
    } catch (const ControlThreadViolation&) {
        outcome.error = {"INTERNAL", "", "OpenTune state was reached from a thread other than the main thread"};
        outcome.executed = false;
    } catch (...) {
        logFailure(method.name, "failed with an exception");
        outcome.error = {"INTERNAL", "", "the method failed"};
        outcome.executed = method.write;
    }
}

void ControlDispatcher::executeOffMainThread(const ControlMethod& method, const void* parsed, Outcome& outcome)
{
    if (stopping_.load()) {
        outcome.error = {"SHUTTING_DOWN", "", "the control API is stopping"};
        return;
    }
    try {
        auto result = method.runOffMainThread(facts_, parsed);
        if (result.ok()) {
            outcome.result = std::move(result).value();
        } else {
            outcome.error = controlMapError(result.error());
            outcome.executed = false; // reads change nothing
        }
    } catch (...) {
        logFailure(method.name, "failed with an exception");
        outcome.error = {"INTERNAL", "", "the method failed"};
        outcome.executed = method.write;
    }
}

void ControlDispatcher::respond(Outcome& outcome, const ControlCompletion& completion,
                                ControlMessageThread::Handle messageThread)
{
    if (outcome.result) {
        ControlCompletion::SendCallback sent;
        if (outcome.afterReply) {
            sent = [messageThread, action = std::move(outcome.afterReply)]() mutable {
                messageThread.post(std::move(action));
            };
        }
        if (sent)
            completion.respondFinalResult(*outcome.result, std::move(sent));
        else
            completion.respondResult(*outcome.result);
    } else {
        const auto* extraData = outcome.error.extraData ? &*outcome.error.extraData : nullptr;
        completion.respondError(outcome.error.kind, outcome.error.reason, outcome.error.detail, outcome.executed,
                                std::nullopt, extraData);
    }
}

} // namespace OpenTune

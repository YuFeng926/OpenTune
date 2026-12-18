// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "Control/ControlDiscovery.h"
#include "Control/ControlJson.h"
#include "Control/ControlProtocol.h"
#include "Utils/Error.h"

#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace OpenTune {

class ControlJobs;
class StandaloneUiControl;
class OpenTuneAudioProcessor;

/** Thrown by ControlOpContext when OpenTune state is reached from a thread other than the message
    thread. ControlDispatcher answers the request with INTERNAL; nothing was read or changed. */
class ControlThreadViolation : public std::runtime_error
{
public:
    ControlThreadViolation() : std::runtime_error("OpenTune state accessed off the message thread") {}
};

/**
 * What session.info, the handles and app.getLog need to know about the running instance. ControlDispatcher
 * finishes the snapshot before listening. All request threads then read it without a lock.
 */
struct ControlInstanceFacts
{
    /** The instance id of the listener (32 lowercase hexadecimal digits). */
    std::string instanceId;
    ControlLimits limits;
    ControlBuildIdentity build;
    /** The capabilities the instance reports, in the order session.hello lists them. */
    std::vector<std::string> capabilities;
    /** The session token and the server proof: texts that leave the process (app.getLog) are redacted
        with them. Never reported, logged or stored elsewhere. */
    std::vector<std::string> redactionSecrets;
    /** The spellings of the user's home directory (controlHomeDirectorySpellings()), which app.getLog
        replaces with "~"; taken once on the message thread when the dispatcher is created. */
    std::vector<std::string> homeDirectorySpellings;
};

/**
 * What an operation needs to make a ControlOpContext again on a later message-thread step, for the steps
 * of a job it started: the processor, the accessor of the editor's bridge (the bridge can come and go
 * between steps), the facts of the instance and the jobs. Valid while the job's work exists:
 * ControlJobs::stop() destroys every work before the dispatcher and the processor go away.
 */
struct ControlOpEnvironment
{
    OpenTuneAudioProcessor* processor = nullptr;
    std::function<StandaloneUiControl*()> bridge;
    ControlInstanceFacts facts;
    ControlJobs* jobs = nullptr;
};

/**
 * What an operation may use while it runs on the message thread: the processor, the editor's bridge,
 * the facts of the instance and the jobs registry. Every access to the processor or the bridge checks
 * the thread, so an operation can never read or change content anywhere but on the message thread.
 *
 * Threading: created by ControlDispatcher (or by the step of a job) on the message thread; not shared.
 */
class ControlOpContext
{
public:
    /** jobs and bridgeAccessor may be empty: such a context cannot start jobs. */
    ControlOpContext(OpenTuneAudioProcessor& processor, StandaloneUiControl* bridge, const ControlInstanceFacts& facts,
                     ControlJobs* jobs = nullptr,
                     std::function<StandaloneUiControl*()> bridgeAccessor = {});
    /** A context for one step of a job, from the environment that the operation which started it kept;
        the environment must outlive the context. */
    explicit ControlOpContext(const ControlOpEnvironment& environment);

    /** The processor. Throws ControlThreadViolation off the message thread. */
    OpenTuneAudioProcessor& processor();
    /** The editor's bridge, or nullptr without an editor. Throws ControlThreadViolation off the message
        thread. */
    StandaloneUiControl* bridge();

    const ControlInstanceFacts& facts() const noexcept { return facts_; }
    /** The first 8 characters of the instance id, the instance part of every handle. */
    const std::string& instanceShort() const noexcept { return instanceShort_; }
    /** The jobs registry, or nullptr. Throws ControlThreadViolation off the message thread. */
    ControlJobs* jobs();
    /** What a job started by this operation needs for its later steps. Throws ControlThreadViolation off
        the message thread. */
    ControlOpEnvironment environment();

    /** Structured members to append to this request's error.data, when the operation fails. */
    void setErrorData(JsonValue data) { errorData_ = std::move(data); }
    const std::optional<JsonValue>& errorData() const noexcept { return errorData_; }

    /**
     * For a method that ends the instance (app.quit), called once, when the method is about to return its result:
     * the dispatcher answers every other request with SHUTTING_DOWN from the moment the method returns, so that
     * nothing can change what the caller has just checked, and, once it has written the result to the connection,
     * posts action to the message thread after the send reaches Written, Failed or Closed. Without effect
     * when the method returns an error, and in the context of a job's
     * step. Throws ControlThreadViolation off the message thread.
     */
    void endInstanceAfterReply(std::function<void()> action);

    /** For the dispatcher: the action given to endInstanceAfterReply(), moved out; empty when none. Leaves the context
        without an action: the moved-from state of a std::function is not specified, so it is reset explicitly. */
    std::function<void()> takeEndInstanceAction() { return std::exchange(endInstanceAction_, nullptr); }

private:
    void requireMessageThread();

    OpenTuneAudioProcessor& processor_;
    StandaloneUiControl* bridge_;
    const ControlInstanceFacts& facts_;
    ControlJobs* jobs_;
    std::function<StandaloneUiControl*()> bridgeAccessor_;
    std::string instanceShort_;
    std::function<void()> endInstanceAction_;
    std::optional<JsonValue> errorData_;
};

/**
 * The error an operation returns, as an OpenTune Error: the protocol's error kind and reason travel
 * in Error::context as "otcp:<KIND>:<reason>" (reason may be empty) and the diagnostic text in
 * Error::message. Only ControlDispatcher maps errors to the protocol (controlMapError). detail must be
 * printable ASCII and must never contain secrets or text taken from files or projects.
 *
 * The error states that nothing changed (`executed` false): a write
 * returns it only from its checks, before its first change. An error after the first change is made with
 * controlOpErrorAfterChange.
 */
Error controlOpError(std::string_view kind, std::string_view reason, std::string detail);

/**
 * As controlOpError, for an error of a write after it began to change state and did not take the change
 * back completely: `executed` true, so that the client reads the state again
 * before it decides what to do. The context is "otcp!<KIND>:<reason>".
 */
Error controlOpErrorAfterChange(std::string_view kind, std::string_view reason, std::string detail);

/** Error kind, reason and detail that ControlDispatcher sends for an Error. */
struct ControlErrorReply
{
    std::string kind;
    std::string reason;
    std::string detail;
    /** `executed` as the operation stated it (controlOpError: false, controlOpErrorAfterChange: true);
        empty for other OpenTune errors, for which the dispatcher assumes that a write may have changed
        state. */
    std::optional<bool> executed;
    /** Additional members of error.data, set by an operation for its structured failure details. */
    std::optional<JsonValue> extraData;
};

/**
 * Maps an Error to the protocol: errors made by controlOpError and controlOpErrorAfterChange keep their
 * kind, reason, detail and executed; other OpenTune errors are mapped by their ErrorCode
 * (InvalidParameter: INVALID_ARGUMENT, NotInitialized: NOT_READY, model and session failures:
 * MODEL_UNAVAILABLE, OperationCancelled: CANCELLED, the rest: INTERNAL), with the fixed text of the code
 * as detail, never the error's own message.
 */
ControlErrorReply controlMapError(const Error& error);

/**
 * One method of the protocol as the dispatcher runs it.
 *
 * parse runs on the network thread: it checks params against the method's params schema (shape and
 * ranges only, never OpenTune state) and keeps what it parsed. On failure it sets why (printable
 * ASCII, no request content) and the request is answered with INVALID_ARGUMENT(invalid_params).
 *
 * run runs on the message thread with what parse kept, and returns the result object or an Error.
 *
 * An ordinary method whose schema says x-otcp.mainThread false has runOffMainThread instead of run:
 * it gets only the instance facts (an immutable snapshot) and what parse kept, never the processor or the
 * editor bridge, so it cannot read or change project content. Other ordinary methods, including job.get
 * and job.cancel, run on the message thread and answer once, when they return. The session.hello handshake
 * instead uses checkHello on the connection thread before a session exists.
 */
struct ControlMethod
{
    std::string name;
    /** The first capability gates requests. All entries are advertised in registration order. */
    std::vector<std::string> capabilities;
    /** Connection-thread authentication handler, used before a session exists. */
    decltype(&controlCheckHello) checkHello = nullptr;
    /** Message-thread operations use run. Connection-thread operations use runOffMainThread or checkHello. */
    bool mainThread = true;
    /** Changes state (x-otcp.write is not "no"): decides `executed` of an error that does not state it
        (an exception, or an OpenTune error that is not a controlOpError). */
    bool write = false;
    std::function<bool(const JsonValue& params, std::shared_ptr<const void>& parsed, std::string& why)> parse;
    std::function<Result<JsonValue>(ControlOpContext& context, const void* parsed)> run;
    /** Any thread; must not block for long, read files only within a fixed bound, and reach no OpenTune
        state other than what is thread-safe by its own contract (for example AppLogger). */
    std::function<Result<JsonValue>(const ControlInstanceFacts& facts, const void* parsed)> runOffMainThread;
};

/**
 * A read method from typed functions: parse fills a Params value on the network thread, run gets it
 * on the message thread.
 */
template <typename Params>
ControlMethod controlReadMethod(std::string name, std::vector<std::string> capabilities,
                                bool (*parse)(const JsonValue&, Params&, std::string&),
                                Result<JsonValue> (*run)(ControlOpContext&, const Params&))
{
    ControlMethod method;
    method.name = std::move(name);
    method.capabilities = std::move(capabilities);
    method.parse = [parse](const JsonValue& params, std::shared_ptr<const void>& parsed, std::string& why) {
        auto value = std::make_shared<Params>();
        if (!parse(params, *value, why))
            return false;
        parsed = std::move(value);
        return true;
    };
    method.run = [run](ControlOpContext& context, const void* parsed) {
        return run(context, *static_cast<const Params*>(parsed));
    };
    return method;
}

/**
 * A read method whose schema says x-otcp.mainThread false: parse fills a Params value and run gets it,
 * with the instance facts, on the same connection thread. Only for methods that read no project state.
 */
template <typename Params>
ControlMethod controlOffMainThreadReadMethod(std::string name, std::vector<std::string> capabilities,
                                             bool (*parse)(const JsonValue&, Params&, std::string&),
                                             Result<JsonValue> (*run)(const ControlInstanceFacts&, const Params&))
{
    ControlMethod method = controlReadMethod<Params>(std::move(name), std::move(capabilities), parse, nullptr);
    method.mainThread = false;
    method.run = nullptr;
    method.runOffMainThread = [run](const ControlInstanceFacts& facts, const void* parsed) {
        return run(facts, *static_cast<const Params*>(parsed));
    };
    return method;
}

/** A write method (x-otcp.write "yes") from typed functions, as controlReadMethod. */
template <typename Params>
ControlMethod controlWriteMethod(std::string name, std::vector<std::string> capabilities,
                                 bool (*parse)(const JsonValue&, Params&, std::string&),
                                 Result<JsonValue> (*run)(ControlOpContext&, const Params&))
{
    auto method = controlReadMethod<Params>(std::move(name), std::move(capabilities), parse, run);
    method.write = true;
    return method;
}

/** The methods the dispatcher implements. Filled once before the listener starts; read-only after. */
class ControlMethodTable
{
public:
    /** Adds one complete method definition. Duplicate names or inconsistent handlers are registration errors. */
    void add(ControlMethod method);
    /** The method, or nullptr when this build does not implement it. Thread-safe once filled. */
    const ControlMethod* find(const std::string& name) const;
    /** Capabilities derived from the registered methods, in their first registration order. */
    const std::vector<std::string>& capabilities() const noexcept { return capabilities_; }

private:
    std::unordered_map<std::string, ControlMethod> methods_;
    std::vector<std::string> capabilities_;
};

/**
 * Registers every method this build implements, one group per line (Ops/OpsRegistry.cpp).
 */
void registerControlMethods(ControlMethodTable& table);

} // namespace OpenTune

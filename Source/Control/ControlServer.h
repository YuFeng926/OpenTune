// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include "ControlDiscovery.h"
#include "ControlJson.h"
#include "ControlProtocol.h"
#include "ControlSocket.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace OpenTune {

struct ControlMethod;
struct ControlSessionChannel;

/**
 * Completion handle of one request given to a ControlRequestHandler.
 *
 * Copies share one state. The first respond call queues the response for the connection thread and
 * ends the request's in-flight slot; later calls are ignored. If the last copy is destroyed without
 * a response, INTERNAL (executed true) is queued, so that a lost request never occupies a slot
 * forever. When the connection has already closed meanwhile, the response is discarded and a send
 * callback runs on the calling thread. The connection thread is the only encoder and writer of
 * responses: a response longer than maxLineBytes is replaced by INTERNAL, because the server never
 * sends such a line.
 *
 * Threading: usable from any thread; never blocks on the network.
 */
class ControlCompletion
{
public:
    /** Called exactly once, on the connection thread, after the final response's whole line including
        LF left the connection, or when sending ended early because the send failed or the connection
        closed. If the connection was already closed when respondFinalResult was called, it runs
        immediately on the calling thread. Always runs outside the channel mutex. */
    using SendCallback = std::function<void()>;

    /** Queues {"result": result}; result must be an object. */
    void respondResult(const JsonValue& result) const;

    /** Queues the final response of the connection. Calls sent once its own terminal state is
        reached (written for the whole line including LF, or when sending ends by failure or closure),
        and never twice. The connection thread encodes and sends it after every reply queued before
        it, then uses its existing bounded final flush and closes, including when the peer stops
        reading. */
    void respondFinalResult(const JsonValue& result, SendCallback sent) const;

    /** Queues an error response (see controlErrorResponse for the rules on detail). */
    void respondError(std::string_view kind, std::string_view reason, std::string_view detail, bool executed,
                      std::optional<bool> retryable = std::nullopt, const JsonValue* extraData = nullptr) const;

private:
    friend class ControlConnectionWorker;
    struct State;
    explicit ControlCompletion(std::shared_ptr<State> state);
    std::shared_ptr<State> state_;
};

/**
 * Runs the requests that passed the server's framing and session rules. ControlDispatcher implements
 * this interface in OpenTune.
 *
 * Threading: handleRequest() runs on connection threads, concurrently for different sessions. Implementations
 * must be thread-safe and must not block a connection thread for long. ControlDispatcher submits
 * message-thread work asynchronously; dispatchTimeoutMs bounds only the time before that work starts,
 * and longer work is queued instead.
 */
class ControlRequestHandler
{
public:
    virtual ~ControlRequestHandler() = default;

    /** Called once on the start thread before listening. Prepare the instance and return the capabilities
        for session.hello (including session.v1). The token and server proof are only for log redaction. */
    virtual std::vector<std::string> prepareInstance(std::string instanceId, std::vector<std::string> secrets) = 0;

    /** Looks up the registered method, or returns nullptr for an unknown name. Safe to call concurrently
        after prepareInstance(); returned methods stay valid for the handler's lifetime. */
    virtual const ControlMethod* findMethod(const std::string& name) const = 0;

    /**
     * Handles a request whose registered method's capability is reported and which is not a handshake:
     * validates params and runs the method. Must eventually use the completion, from any thread.
     * Exceptions are caught and answered with INTERNAL.
     */
    virtual void handleRequest(const ControlMethod& method, ControlRequest request, ControlCompletion completion) = 0;

    /** Called by ControlServer::stop() after the stop flag is set (new requests already get
        SHUTTING_DOWN) and before any session closes, so that pending waits can end with SHUTTING_DOWN:
        responses sent from here still reach their clients. Sessions close after it returns.
        handleRequest() may still run concurrently with, or just after, this call for a request that
        passed the stop check before the flag was set; the handler must answer such requests itself
        (for example with SHUTTING_DOWN) instead of starting a wait that nothing will end. */
    virtual void serverStopping() = 0;
};

/** Configuration of a ControlServer. */
struct ControlServerConfig
{
    /** Discovery directory, resolved by controlResolveDiscoveryDirectory. */
    std::string discoveryDirectory;
    /** Path of the ready file (--control-api-ready-file=), if requested. */
    std::optional<std::string> readyFile;
    /** Value of --control-api-launch-nonce=, if given. */
    std::optional<std::string> launchNonce;
    /** Build identity for the discovery file and session.hello; must pass controlValidateBuildIdentity. */
    ControlBuildIdentity build;
    /** Protocol limits and their defaults. */
    ControlLimits limits;
    /** Request handler; required, and it must report session.v1. */
    std::shared_ptr<ControlRequestHandler> handler;
    /** Diagnostic sink; required. Never receives the token, the server proof or request content. Called
        from the start/stop thread and from network threads, concurrently. A connection thread that
        stop() had to detach can still call it after stop() returned and after the server is destroyed,
        so what it captures must stay valid, or the sink must turn into a no-op before its captures go
        away (ControlService passes a sink that captures only a gate it closes in stop()). */
    std::function<void(const std::string&)> log;
};

/**
 * The OTCP listener of one OpenTune instance: binds the literal address 127.0.0.1 on a port chosen
 * by the operating system, applies the checks before authentication and validates session.hello,
 * enforces NDJSON framing, request order and connection limits, and writes and deletes the discovery file.
 *
 * One accepting thread and one thread per connection. Each connection thread is the only encoder and
 * writer of its responses; completion handles only queue a structured reply and wake the connection
 * thread through its wakeup socket. Every network wait uses an absolute deadline and a wakeup
 * socket: the accepting thread waits without a deadline and stop() wakes it; each connection waits
 * for socket readability/writability, its hello or idle deadline and its wakeup socket, which stop()
 * also signals. All sockets are non-blocking, so stop() finishes within a bound even while clients
 * are silent, slow or not reading.
 *
 * Threading: start() and stop() are called from one owner thread (in OpenTune the message thread).
 * The accessors are thread-safe.
 */
class ControlServer
{
public:
    explicit ControlServer(ControlServerConfig config);
    /** Calls stop(). */
    ~ControlServer();

    ControlServer(const ControlServer&) = delete;
    ControlServer& operator=(const ControlServer&) = delete;

    /**
     * Generates the token, the server proof and the instance id from the system CSPRNG, checks the
     * discovery directory, starts listening and accepting, then writes the discovery file and, when
     * requested, the ready file (a ready-file failure is only logged). On any other failure nothing
     * stays open, no discovery file remains and error says why. Call once.
     */
    bool start(std::string& error);

    /**
     * Sets the stop flag (new requests are answered with SHUTTING_DOWN and nothing new is accepted),
     * wakes the accepting thread, tells the handler (serverStopping()), wakes every connection
     * thread, then lets every session answer the lines that already arrived, send its pending output
     * for a bounded time and close (responses of requests still in flight after that are discarded).
     * Joins the threads with a bounded wait and deletes the discovery file. Idempotent.
     */
    void stop();

    /** The instance id (not secret), empty before start(). */
    std::string instanceId() const;

    /** For tests: how many waits of the accepting thread and of the connection handshake/session
        loops ended because their poll returned 0 (deadline reached), not because an event woke
        them. A silent instance keeps both at 0. */
    struct WaitStats
    {
        std::uint64_t listenerDeadlineWakes = 0;
        std::uint64_t connectionDeadlineWakes = 0;
    };
    WaitStats waitStats() const;

    /** Internal: state shared with the connection threads, and one connection thread. */
    struct Shared;
    struct Connection;

private:
    void acceptLoop(ControlSocket listener);
    void admit(ControlSocket connection);
    void reapFinishedConnections();
    void shutDown();

    std::shared_ptr<Shared> shared_;
    ControlDiscovery discovery_;
    std::optional<std::string> readyFile_;
    std::optional<std::string> launchNonce_;
    ControlBuildIdentity build_;
    std::mutex lifecycleMutex_;
    bool started_ = false;
    bool stopped_ = false;
    bool networkingAcquired_ = false;
    bool running_ = false;
    std::thread acceptThread_;
    std::vector<std::shared_ptr<Connection>> connections_;
};

} // namespace OpenTune

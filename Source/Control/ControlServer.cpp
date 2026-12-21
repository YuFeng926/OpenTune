// SPDX-License-Identifier: AGPL-3.0-or-later
#include "ControlServer.h"

#include "Ops/OpsRegistry.h"
#include "SecureRandom.h"

#include <juce_core/juce_core.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <climits>
#include <condition_variable>
#include <deque>
#include <unordered_set>
#include <utility>

namespace OpenTune {

namespace {

using Clock = std::chrono::steady_clock;

/** Bytes read from a connection at a time. */
constexpr std::size_t kReadChunkBytes = 64 * 1024;
/** While more response bytes than this wait to be sent, the server stops reading requests. */
constexpr std::size_t kOutputHighWaterBytes = 1024 * 1024;
/** How long a final response may take to leave before the connection closes anyway. */
constexpr int kCloseFlushMs = 1000;
/** While the server stops, how long a connection may take to answer the lines that already arrived
    and to send its last responses before it closes anyway. */
constexpr int kStopFlushMs = 500;
/** After the server ends a connection, it reads and discards at most this much for at most this long,
    so that unread client data does not turn the close into a reset that could destroy the response. */
constexpr int kCloseDrainMs = 250;
constexpr std::size_t kCloseDrainBytes = 64 * 1024;
/** How long stop() waits for connection threads before it detaches the ones still running. */
constexpr int kStopJoinTimeoutMs = 2000;
static_assert(kStopFlushMs < kCloseFlushMs, "closing for a stop must not wait longer than a normal close");
static_assert(kStopFlushMs < kStopJoinTimeoutMs,
              "a connection must close for a stop before stop() stops waiting for it");
/** Size of the 128-bit values and of the token, in bytes. */
constexpr std::size_t kTokenBytes = 32;
constexpr std::size_t kServerProofBytes = 16;
constexpr std::size_t kInstanceIdBytes = 16;

/** Milliseconds from now until deadline: 0 when it has passed, otherwise the remaining time
    (clamped to INT_MAX for poll, without a periodic upper bound). */
int millisecondsUntil(Clock::time_point deadline)
{
    const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
    if (remaining <= 0)
        return 0;
    return static_cast<int>(std::min<long long>(remaining + 1, INT_MAX));
}

} // namespace

/** State shared by the server, its connection threads and nothing else. */
struct ControlServer::Shared
{
    ControlLimits limits;
    std::shared_ptr<ControlRequestHandler> handler;
    std::vector<std::string> capabilities;
    std::function<void(const std::string&)> logSink;
    std::string token;
    std::string serverProof;
    std::string instanceId;
    std::string appVersion;
    std::int64_t pid = 0;
    /** Set first by stop(): new requests are answered with SHUTTING_DOWN, nothing new is accepted. */
    std::atomic<bool> stopping{false};
    /** Set by stop() after the handler ended its waiting requests: sessions answer what already
        arrived, send their pending output and close. */
    std::atomic<bool> closing{false};
    /** Wakes the accepting thread out of its wait when the server stops. */
    std::shared_ptr<ControlWakeup> listenerWakeup;
    /** Network waits of the accepting thread / of the connection threads that ended at their
        absolute deadline (poll returned 0). */
    std::atomic<std::uint64_t> listenerDeadlineWakes{0};
    std::atomic<std::uint64_t> connectionDeadlineWakes{0};

    mutable std::mutex mutex;
    std::condition_variable connectionFinished;
    int pendingConnections = 0;
    int sessions = 0;
    int runningConnections = 0;

    void log(const std::string& message) const { logSink(message); }

    bool reports(std::string_view capability) const
    {
        return std::find(capabilities.begin(), capabilities.end(), capability) != capabilities.end();
    }
};

struct ControlServer::Connection
{
    std::thread thread;
    std::atomic<bool> finished{false};
    /** Wakes this connection's worker when a reply is queued or the server stops. */
    std::shared_ptr<ControlWakeup> wakeup;
};

/**
 * State of one connection shared with the completions of its requests. The connection thread is
 * the only encoder and writer of responses; completions only enqueue structured replies here and
 * signal the connection's wakeup socket.
 */
struct ControlSessionChannel
{
    /** One structured response waiting for the connection thread to encode and send it. */
    struct Reply
    {
        ControlRequestId id;
        bool isError = false;
        JsonValue result;
        std::string kind;
        std::string reason;
        std::string detail;
        bool executed = false;
        std::optional<bool> retryable;
        std::optional<JsonValue> extraData;
        /** Carries the connection's send callback: the connection closes after sending it. */
        ControlCompletion::SendCallback sent;
    };

    std::mutex mutex;
    /** False once the connection closes: later responses are discarded. */
    bool open = true;
    /** True after a send failed. */
    bool broken = false;
    /** Replies queued by completions for the connection thread. */
    std::deque<Reply> replies;
    std::unordered_set<std::string> inFlight;
    Clock::time_point lastActivity = Clock::now();
    /** Signaled by completions after they queued a reply. */
    std::shared_ptr<ControlWakeup> wakeup;
};

struct ControlCompletion::State
{
    State(std::shared_ptr<ControlSessionChannel> channelToUse, ControlRequestId requestId)
        : channel(std::move(channelToUse))
        , id(std::move(requestId))
        , idKey(id.key())
    {}

    ~State()
    {
        if (!done.exchange(true))
            deliverError("INTERNAL", {}, "the request ended without a response", true, std::nullopt, nullptr);
    }

    void deliverResult(const JsonValue& result, ControlCompletion::SendCallback sent)
    {
        ControlSessionChannel::Reply reply;
        reply.id = id;
        reply.result = result;
        enqueue(std::move(reply), std::move(sent));
    }

    void deliverError(std::string_view kind, std::string_view reason, std::string_view detail, bool executed,
                      std::optional<bool> retryable, const JsonValue* extraData)
    {
        ControlSessionChannel::Reply reply;
        reply.id = id;
        reply.isError = true;
        reply.kind = std::string(kind);
        reply.reason = std::string(reason);
        reply.detail = std::string(detail);
        reply.executed = executed;
        reply.retryable = retryable;
        if (extraData != nullptr)
            reply.extraData = *extraData;
        enqueue(std::move(reply), {});
    }

    /** Ends this request's in-flight slot and hands the reply to the connection thread. When the
        connection is already closed or broken, the reply is dropped and a send callback runs here,
        once; otherwise the connection thread encodes, sends and wakes the callback. */
    void enqueue(ControlSessionChannel::Reply reply, ControlCompletion::SendCallback sent)
    {
        ControlCompletion::SendCallback immediate;
        bool queued = false;
        {
            std::lock_guard<std::mutex> lock(channel->mutex);
            channel->inFlight.erase(idKey);
            if (channel->inFlight.empty())
                channel->lastActivity = Clock::now();
            if (channel->open && !channel->broken) {
                reply.sent = std::move(sent);
                channel->replies.push_back(std::move(reply));
                queued = true;
            } else {
                immediate = std::move(sent);
            }
        }
        if (immediate)
            immediate();
        if (queued)
            channel->wakeup->signal();
    }

    std::shared_ptr<ControlSessionChannel> channel;
    ControlRequestId id;
    std::string idKey;
    std::atomic<bool> done{false};
};

ControlCompletion::ControlCompletion(std::shared_ptr<State> state) : state_(std::move(state)) {}

void ControlCompletion::respondResult(const JsonValue& result) const
{
    if (state_->done.exchange(true))
        return;
    state_->deliverResult(result, {});
}

void ControlCompletion::respondFinalResult(const JsonValue& result, SendCallback sent) const
{
    if (state_->done.exchange(true))
        return;
    state_->deliverResult(result, std::move(sent));
}

void ControlCompletion::respondError(std::string_view kind, std::string_view reason, std::string_view detail,
                                     bool executed, std::optional<bool> retryable,
                                     const JsonValue* extraData) const
{
    if (state_->done.exchange(true))
        return;
    state_->deliverError(kind, reason, detail, executed, retryable, extraData);
}

/**
 * Runs one accepted connection on its own thread: the rules before authentication, session.hello,
 * then the session until the peer closes, the session idles out, a fatal framing error occurs or the
 * server stops. This thread is the only writer and the only encoder of responses; it waits on the
 * socket, an absolute deadline when one applies, and its wakeup socket.
 */
class ControlConnectionWorker
{
public:
    /** authenticated is set (under the shared mutex) when the connection becomes a session. */
    ControlConnectionWorker(std::shared_ptr<ControlServer::Shared> shared, ControlSocket socket,
                            std::shared_ptr<ControlWakeup> wakeup, Clock::time_point acceptedAt,
                            bool& authenticated)
        : shared_(std::move(shared))
        , socket_(std::move(socket))
        , wakeup_(std::move(wakeup))
        , channel_(std::make_shared<ControlSessionChannel>())
        , acceptedAt_(acceptedAt)
        , readBuffer_(kReadChunkBytes)
        , authenticated_(authenticated)
    {
        channel_->wakeup = wakeup_;
    }

    /** However run() ended, an exception included, the channel stops accepting replies and runs the
        callbacks still pending here: completions that arrive later find it closed and discard their
        responses. */
    ~ControlConnectionWorker() { closeChannel(); }

    ControlConnectionWorker(const ControlConnectionWorker&) = delete;
    ControlConnectionWorker& operator=(const ControlConnectionWorker&) = delete;

    void run()
    {
        if (runBeforeAuthentication())
            runSession();
    }

private:
    enum class Next {
        Continue,
        CloseAfterResponse
    };

    struct SendNotice
    {
        std::size_t end;
        ControlCompletion::SendCallback callback;
    };

    bool stopping() const { return shared_->stopping.load(); }
    bool closing() const { return shared_->closing.load(); }

    /** The time by which this connection closes while the server stops; fixed when first asked. */
    Clock::time_point stopDeadline()
    {
        if (!stopDeadline_)
            stopDeadline_ = Clock::now() + std::chrono::milliseconds(kStopFlushMs);
        return *stopDeadline_;
    }

    /** Waits for socket events and the wakeup socket, counting a wait that ended at its deadline. */
    int waitFor(bool wantRead, bool wantWrite, int timeoutMs)
    {
        const int ready = socket_.poll(wantRead, wantWrite, timeoutMs, &wakeup_->socket());
        if (ready == 0)
            ++shared_->connectionDeadlineWakes;
        return ready;
    }

    bool isBroken() const
    {
        std::lock_guard<std::mutex> lock(channel_->mutex);
        return channel_->broken;
    }

    void appendLine(std::string_view line)
    {
        pending_.append(line.data(), line.size());
        pending_ += '\n';
    }

    /** Appends one control line generated on this thread (protocol errors, hello responses) to the
        output buffer and flushes it. */
    void sendLine(std::string_view line)
    {
        {
            std::lock_guard<std::mutex> lock(channel_->mutex);
            if (!channel_->open || channel_->broken)
                return;
        }
        appendLine(line);
        flush();
    }

    /** Encodes one structured reply on this thread and appends its line and LF to the output buffer.
        A line longer than maxLineBytes is replaced by INTERNAL with the same id and send callback.
        Returns true when the reply is final (it carries the connection's send callback). */
    bool appendReply(ControlSessionChannel::Reply reply)
    {
        std::string line = reply.isError
                               ? controlErrorResponse(reply.id, reply.kind, reply.reason, reply.detail,
                                                      reply.executed, reply.retryable,
                                                      reply.extraData ? &*reply.extraData : nullptr)
                               : controlResultResponse(reply.id, reply.result);
        if (line.size() > static_cast<std::size_t>(shared_->limits.maxLineBytes))
            line = controlErrorResponse(reply.id, "INTERNAL", {}, "the response would exceed maxLineBytes", true);
        appendLine(line);
        if (!reply.sent)
            return false;
        notices_.push_back({pending_.size(), std::move(reply.sent)});
        return true;
    }

    /** Encodes and flushes every reply queued so far. Returns true when a final reply was among them. */
    bool sendQueuedReplies()
    {
        std::deque<ControlSessionChannel::Reply> replies;
        {
            std::lock_guard<std::mutex> lock(channel_->mutex);
            replies.swap(channel_->replies);
        }
        if (replies.empty())
            return false;
        bool final = false;
        for (auto& reply : replies) {
            if (appendReply(std::move(reply)))
                final = true;
        }
        flush();
        return final;
    }

    /** Sends as much of the pending output as the socket takes without blocking, runs the send
        notices whose lines have left (or all of them once the send failed) outside the channel
        mutex, and compacts the buffer. */
    void flush()
    {
        bool broken = isBroken();
        while (!broken && pendingSent_ < pending_.size()) {
            const long sent = socket_.send(pending_.data() + pendingSent_, pending_.size() - pendingSent_);
            if (sent == ControlSocket::wouldBlock)
                break;
            if (sent <= 0) {
                broken = true;
                {
                    std::lock_guard<std::mutex> lock(channel_->mutex);
                    channel_->broken = true;
                }
                break;
            }
            pendingSent_ += static_cast<std::size_t>(sent);
        }
        std::vector<ControlCompletion::SendCallback> ready;
        while (!notices_.empty() && (notices_.front().end <= pendingSent_ || broken)) {
            ready.push_back(std::move(notices_.front().callback));
            notices_.pop_front();
        }
        if (pendingSent_ == pending_.size()) {
            pending_.clear();
            pendingSent_ = 0;
        } else if (pendingSent_ > kOutputHighWaterBytes) {
            for (auto& notice : notices_)
                notice.end -= pendingSent_;
            pending_.erase(0, pendingSent_);
            pendingSent_ = 0;
        }
        for (auto& callback : ready)
            callback();
    }

    /** Terminal channel state: later completions discard their responses and run their send
        callbacks on their own thread. Runs the callbacks still pending here, once each, outside the
        channel mutex. Idempotent. */
    void closeChannel()
    {
        std::deque<ControlSessionChannel::Reply> replies;
        {
            std::lock_guard<std::mutex> lock(channel_->mutex);
            channel_->open = false;
            replies.swap(channel_->replies);
        }
        std::vector<ControlCompletion::SendCallback> callbacks;
        for (auto& reply : replies) {
            if (reply.sent)
                callbacks.push_back(std::move(reply.sent));
        }
        for (auto& notice : notices_)
            callbacks.push_back(std::move(notice.callback));
        notices_.clear();
        pending_.clear();
        pendingSent_ = 0;
        for (auto& callback : callbacks)
            callback();
    }

    void sendError(const ControlRequestId& id, std::string_view kind, std::string_view reason, std::string_view detail,
                   std::optional<bool> retryable = std::nullopt)
    {
        sendLine(controlErrorResponse(id, kind, reason, detail, false, retryable));
    }

    /** Waits until the pending output has left (or the absolute deadline passes), then closes the
        connection. With flush false nothing more is sent and the queued replies are dropped with
        their callbacks run. While the server stops, the wait ends by the stop deadline
        (kStopFlushMs). Waits also watch the wakeup socket so a stop can wake them. */
    void closeConnection(bool flushPending)
    {
        if (flushPending) {
            // Stop accepting responses first, then encode everything already queued on this thread
            // and send it within the deadline.
            std::deque<ControlSessionChannel::Reply> replies;
            {
                std::lock_guard<std::mutex> lock(channel_->mutex);
                channel_->open = false;
                replies.swap(channel_->replies);
            }
            for (auto& reply : replies)
                appendReply(std::move(reply));
            auto deadline = Clock::now() + std::chrono::milliseconds(kCloseFlushMs);
            for (;;) {
                if (stopping())
                    deadline = std::min(deadline, stopDeadline());
                flush();
                if (pendingSent_ == pending_.size() || isBroken() || Clock::now() >= deadline)
                    break;
                const int ready = socket_.poll(false, true, millisecondsUntil(deadline), &wakeup_->socket());
                if (ready < 0)
                    break;
                if ((ready & ControlSocket::wakeupReadable) != 0)
                    wakeup_->drain();
            }
        }
        closeChannel();
        socket_.shutdownSend();
        if (!stopping())
            drainBeforeClose();
        socket_.close();
    }

    /** Reads and discards client data until the client closes, kCloseDrainBytes, the drain deadline
        or a server stop. The wait watches the wakeup socket, so stop() ends it promptly. */
    void drainBeforeClose()
    {
        const auto deadline = Clock::now() + std::chrono::milliseconds(kCloseDrainMs);
        std::size_t drained = 0;
        while (drained < kCloseDrainBytes) {
            if (stopping())
                return;
            const int wait = millisecondsUntil(deadline);
            if (wait <= 0)
                return;
            const int ready = socket_.poll(true, false, wait, &wakeup_->socket());
            if (ready <= 0)
                return;
            if ((ready & ControlSocket::wakeupReadable) != 0) {
                wakeup_->drain();
                continue;
            }
            const long received = socket_.receive(readBuffer_.data(), readBuffer_.size());
            if (received == ControlSocket::wouldBlock)
                continue;
            if (received <= 0)
                return;
            drained += static_cast<std::size_t>(received);
        }
    }

    /** Runs the checks before authentication. Returns true when the connection became a session. */
    bool runBeforeAuthentication()
    {
        const auto& limits = shared_->limits;
        const auto deadline = acceptedAt_ + std::chrono::milliseconds(limits.helloTimeoutMs);
        const auto readLimit = static_cast<std::size_t>(limits.preAuthReadBytes);
        for (;;) {
            if (stopping() || Clock::now() >= deadline) {
                closeConnection(false);
                return false;
            }
            const int ready = waitFor(true, false, millisecondsUntil(deadline));
            if (ready < 0) {
                closeConnection(false);
                return false;
            }
            if (ready == 0)
                continue;
            if ((ready & ControlSocket::wakeupReadable) != 0) {
                wakeup_->drain();
                continue;
            }
            // Never read more than preAuthReadBytes before authentication.
            const std::size_t room = std::min(readLimit - buffer_.size(), readBuffer_.size());
            const long received = socket_.receive(readBuffer_.data(), room);
            if (received == ControlSocket::wouldBlock)
                continue;
            if (received <= 0) {
                closeConnection(false);
                return false;
            }
            const std::size_t searchFrom = buffer_.size();
            buffer_.append(readBuffer_.data(), static_cast<std::size_t>(received));
            const std::size_t lineFeed = buffer_.find('\n', searchFrom);
            if (lineFeed != std::string::npos) {
                const std::string line = buffer_.substr(0, lineFeed);
                buffer_.erase(0, lineFeed + 1);
                return handleHello(line);
            }
            if (buffer_.size() >= readLimit) {
                closeConnection(false);
                return false;
            }
        }
    }

    JsonValue helloResult() const
    {
        auto capabilities = JsonValue::array();
        for (const auto& capability : shared_->capabilities)
            capabilities.append(JsonValue::string(capability));
        auto result = JsonValue::object();
        result.appendMember("protocol", JsonValue::string(kControlProtocolVersion));
        result.appendMember("instanceId", JsonValue::string(shared_->instanceId));
        result.appendMember("pid", JsonValue::integer(shared_->pid));
        result.appendMember("serverProof", JsonValue::string(shared_->serverProof));
        result.appendMember("appVersion", JsonValue::string(shared_->appVersion));
        result.appendMember("flavor", JsonValue::string("standalone"));
        result.appendMember("capabilities", std::move(capabilities));
        result.appendMember("limits", controlLimitsToJson(shared_->limits));
        return result;
    }

    /** Handles session.hello. Returns true when the connection became a session. */
    bool handleHello(const std::string& line)
    {
        const auto parsed = parseJson(line);
        ControlRequest request;
        ControlRequestId errorId;
        std::string why;
        if (!parsed.ok || !controlParseRequest(parsed.value, request, errorId, why)) {
            closeConnection(false);
            return false;
        }
        const auto* method = shared_->handler->findMethod(request.method);
        if (method == nullptr || method->checkHello == nullptr) {
            // Not a session.hello request (for example an HTTP request from a web page): close
            // without sending a single byte.
            closeConnection(false);
            return false;
        }
        std::string detail;
        switch (method->checkHello(parsed.value.find("params"), shared_->token, detail)) {
            case ControlHelloVerdict::AuthFailed:
                sendLine(controlAuthFailedResponse(request.id));
                closeConnection(true);
                return false;
            case ControlHelloVerdict::ProtocolMismatch:
                sendLine(controlProtocolMismatchResponse(request.id));
                closeConnection(true);
                return false;
            case ControlHelloVerdict::InvalidParams:
                sendError(request.id, "INVALID_ARGUMENT", "invalid_params", detail);
                closeConnection(true);
                return false;
            case ControlHelloVerdict::Accepted:
                break;
        }
        if (stopping()) {
            sendError(request.id, "SHUTTING_DOWN", {}, "the control API is stopping");
            closeConnection(true);
            return false;
        }
        {
            std::lock_guard<std::mutex> lock(shared_->mutex);
            if (shared_->sessions < shared_->limits.maxSessions) {
                ++shared_->sessions;
                --shared_->pendingConnections;
                authenticated_ = true;
            }
        }
        if (!authenticated_) {
            sendError(request.id, "BUSY", "session_limit", "the maximum number of sessions is reached", true);
            closeConnection(true);
            return false;
        }
        {
            std::lock_guard<std::mutex> lock(channel_->mutex);
            channel_->lastActivity = Clock::now();
        }
        sendLine(controlResultResponse(request.id, helloResult()));
        return true;
    }

    void runSession()
    {
        if (processBufferedLines() == Next::CloseAfterResponse) {
            closeConnection(true);
            return;
        }
        const auto idleTimeout = std::chrono::milliseconds(shared_->limits.idleTimeoutMs);
        for (;;) {
            // Replies queued by completions are encoded and sent here, on the connection thread.
            if (sendQueuedReplies()) {
                closeConnection(true);
                return;
            }
            // While the server stops but before closing, the session keeps reading: handleLine answers
            // new requests with SHUTTING_DOWN, and responses the handler sends from serverStopping()
            // still go out.
            if (closing()) {
                closeForStop();
                return;
            }
            bool broken = false;
            bool idle = false;
            Clock::time_point idleDeadline;
            {
                std::lock_guard<std::mutex> lock(channel_->mutex);
                broken = channel_->broken;
                idle = channel_->inFlight.empty();
                idleDeadline = channel_->lastActivity + idleTimeout;
            }
            // Idle: no request in flight and no complete line for idleTimeoutMs.
            if (broken || (idle && Clock::now() >= idleDeadline)) {
                closeConnection(false);
                return;
            }
            const std::size_t unsent = pending_.size() - pendingSent_;
            const bool wantRead = unsent < kOutputHighWaterBytes;
            // With requests in flight there is no deadline: completion reply enqueues and stop()
            // signal the wakeup socket.
            const int wait = idle ? millisecondsUntil(idleDeadline) : -1;
            const int ready = waitFor(wantRead, unsent > 0, wait);
            if (ready < 0) {
                closeConnection(false);
                return;
            }
            if (ready == 0)
                continue;
            if ((ready & ControlSocket::wakeupReadable) != 0) {
                wakeup_->drain();
                continue;
            }
            if ((ready & ControlSocket::writable) != 0)
                flush();
            if ((ready & ControlSocket::readable) == 0 || (!wantRead && (ready & ControlSocket::hangUp) == 0))
                continue;
            const long received = socket_.receive(readBuffer_.data(), readBuffer_.size());
            if (received == ControlSocket::wouldBlock)
                continue;
            if (received <= 0) {
                closeConnection(false);
                return;
            }
            buffer_.append(readBuffer_.data(), static_cast<std::size_t>(received));
            if (processBufferedLines() == Next::CloseAfterResponse) {
                closeConnection(true);
                return;
            }
        }
    }

    /**
     * After the handler ended its waiting requests, answers the
     * complete lines that already arrived with SHUTTING_DOWN (handleLine does so while the server
     * stops), without waiting for more, then sends the queued and pending output and closes, all
     * within kStopFlushMs.
     */
    void closeForStop()
    {
        const auto deadline = stopDeadline();
        Next next = Next::Continue;
        while (next == Next::Continue && Clock::now() < deadline) {
            if (sendQueuedReplies()) {
                closeConnection(true);
                return;
            }
            if (isBroken() || pending_.size() - pendingSent_ >= kOutputHighWaterBytes)
                break;
            // wouldBlock: nothing more has arrived; 0 or failed: the peer closed or the connection failed.
            const long received = socket_.receive(readBuffer_.data(), readBuffer_.size());
            if (received <= 0)
                break;
            buffer_.append(readBuffer_.data(), static_cast<std::size_t>(received));
            next = processBufferedLines();
        }
        closeConnection(true);
    }

    /** Splits the buffered bytes into lines and handles each complete line. */
    Next processBufferedLines()
    {
        const auto maxLine = static_cast<std::size_t>(shared_->limits.maxLineBytes);
        std::size_t start = 0;
        for (;;) {
            const std::size_t lineFeed = buffer_.find('\n', std::max(start, scanned_));
            if (lineFeed == std::string::npos)
                break;
            const std::size_t length = lineFeed - start;
            if (length > maxLine)
                return lineTooLong();
            {
                std::lock_guard<std::mutex> lock(channel_->mutex);
                channel_->lastActivity = Clock::now();
            }
            const Next next = handleLine(std::string_view(buffer_).substr(start, length));
            start = lineFeed + 1;
            if (next != Next::Continue)
                return next;
        }
        buffer_.erase(0, start);
        scanned_ = buffer_.size();
        // Answer as soon as more than maxLineBytes arrived without an LF.
        if (buffer_.size() > maxLine)
            return lineTooLong();
        return Next::Continue;
    }

    Next lineTooLong()
    {
        sendError({}, "INVALID_ARGUMENT", "line_too_long", "the line is longer than maxLineBytes");
        return Next::CloseAfterResponse;
    }

    /** Applies the request checks in order. */
    Next handleLine(std::string_view line)
    {
        if (isJsonWhitespaceOnly(line))
            return Next::Continue;
        const auto parsed = parseJson(line);
        if (!parsed.ok) {
            sendError({}, "INVALID_ARGUMENT", "parse_error",
                      std::string("the line is not valid JSON (") + parsed.error + ")");
            return Next::Continue;
        }
        if (parsed.value.isArray()) {
            sendError({}, "INVALID_ARGUMENT", "batch_unsupported", "JSON-RPC batches are not supported");
            return Next::Continue;
        }
        if (controlIsNotification(parsed.value))
            return Next::Continue;
        ControlRequest request;
        ControlRequestId errorId;
        std::string why;
        if (!controlParseRequest(parsed.value, request, errorId, why)) {
            sendError(errorId, "INVALID_ARGUMENT", "invalid_request", why);
            return Next::Continue;
        }
        const std::string idKey = request.id.key();
        std::string refused;
        {
            std::lock_guard<std::mutex> lock(channel_->mutex);
            if (channel_->inFlight.count(idKey) != 0) {
                // id null, so that it cannot be mistaken for the response of the request in flight.
                refused = controlErrorResponse({}, "INVALID_ARGUMENT", "duplicate_id",
                                               "a request with this id is still in flight", false);
            } else if (static_cast<int>(channel_->inFlight.size()) >= shared_->limits.maxInFlightPerSession) {
                refused = controlErrorResponse(request.id, "BUSY", "request_limit",
                                               "too many requests in flight on this session", false, true);
            }
        }
        if (!refused.empty()) {
            sendLine(refused);
            return Next::Continue;
        }
        if (stopping()) {
            sendError(request.id, "SHUTTING_DOWN", {}, "the control API is stopping");
            return Next::Continue;
        }
        const auto* method = shared_->handler->findMethod(request.method);
        if (method == nullptr) {
            sendError(request.id, "UNSUPPORTED", "unknown_method", "the method is not defined by protocol version 2");
            return Next::Continue;
        }
        const auto& capability = method->capabilities.front();
        if (!shared_->reports(capability)) {
            sendError(request.id, "UNSUPPORTED", "capability_missing",
                      std::string("this instance does not report the capability ") + capability);
            return Next::Continue;
        }
        if (method->checkHello != nullptr) {
            sendError(request.id, "INVALID_ARGUMENT", "hello_repeated", "the session is already authenticated");
            return Next::CloseAfterResponse;
        }
        {
            std::lock_guard<std::mutex> lock(channel_->mutex);
            channel_->inFlight.insert(idKey);
        }
        const ControlCompletion completion(std::make_shared<ControlCompletion::State>(channel_, request.id));
        try {
            shared_->handler->handleRequest(*method, std::move(request), completion);
        } catch (...) {
            completion.respondError("INTERNAL", {}, "the request handler failed", true);
        }
        return Next::Continue;
    }

    std::shared_ptr<ControlServer::Shared> shared_;
    ControlSocket socket_;
    std::shared_ptr<ControlWakeup> wakeup_;
    std::shared_ptr<ControlSessionChannel> channel_;
    Clock::time_point acceptedAt_;
    std::vector<char> readBuffer_;
    std::string buffer_;
    /** Bytes at the start of buffer_ already known to contain no LF. */
    std::size_t scanned_ = 0;
    bool& authenticated_;
    std::optional<Clock::time_point> stopDeadline_;
    /** Output bytes of this connection; only this thread encodes, appends and sends them. */
    std::string pending_;
    std::size_t pendingSent_ = 0;
    std::deque<SendNotice> notices_;
};

namespace {

void runConnection(std::shared_ptr<ControlServer::Shared> shared, std::shared_ptr<ControlServer::Connection> record,
                   ControlSocket socket, Clock::time_point acceptedAt)
{
    bool authenticated = false;
    try {
        ControlConnectionWorker worker(shared, std::move(socket), record->wakeup, acceptedAt, authenticated);
        worker.run();
    } catch (...) {
        shared->log("control API: a connection ended with an unexpected error");
    }
    record->wakeup->close();
    // finished is set first, so that stop() never detaches a thread it could join.
    record->finished = true;
    {
        std::lock_guard<std::mutex> lock(shared->mutex);
        if (authenticated)
            --shared->sessions;
        else
            --shared->pendingConnections;
        --shared->runningConnections;
    }
    shared->connectionFinished.notify_all();
}

} // namespace

ControlServer::ControlServer(ControlServerConfig config)
    : shared_(std::make_shared<Shared>())
    , discovery_(std::move(config.discoveryDirectory))
    , readyFile_(std::move(config.readyFile))
    , launchNonce_(std::move(config.launchNonce))
    , build_(std::move(config.build))
{
    shared_->limits = config.limits;
    jassert(config.handler != nullptr);
    shared_->handler = std::move(config.handler);
    shared_->logSink = std::move(config.log);
}

ControlServer::~ControlServer()
{
    stop();
}

std::string ControlServer::instanceId() const
{
    std::lock_guard<std::mutex> lock(shared_->mutex);
    return shared_->instanceId;
}

ControlServer::WaitStats ControlServer::waitStats() const
{
    WaitStats stats;
    stats.listenerDeadlineWakes = shared_->listenerDeadlineWakes.load();
    stats.connectionDeadlineWakes = shared_->connectionDeadlineWakes.load();
    return stats;
}

bool ControlServer::start(std::string& error)
{
    std::lock_guard<std::mutex> lifecycle(lifecycleMutex_);
    if (started_) {
        error = "the control server can be started only once";
        return false;
    }
    started_ = true;

    if (const auto problem = controlValidateBuildIdentity(build_); !problem.empty()) {
        error = "invalid build identity: " + problem;
        return false;
    }
    const auto token = SecureRandom::hex(kTokenBytes);
    const auto serverProof = SecureRandom::hex(kServerProofBytes);
    const auto instanceId = SecureRandom::hex(kInstanceIdBytes);
    if (!token || !serverProof || !instanceId) {
        error = "the system random number generator failed";
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(shared_->mutex);
        shared_->token = *token;
        shared_->serverProof = *serverProof;
        shared_->instanceId = *instanceId;
        shared_->appVersion = build_.appVersion;
        shared_->pid = controlCurrentProcessId();
    }
    shared_->capabilities = shared_->handler->prepareInstance(*instanceId, {*token, *serverProof});
    if (!shared_->reports("session.v1")) {
        error = "the request handler does not report session.v1";
        return false;
    }
    if (!discovery_.prepareDirectory(error))
        return false;
    if (!ControlSocket::acquireNetworking()) {
        error = "cannot initialise networking";
        return false;
    }
    networkingAcquired_ = true;
    {
        std::string wakeupError;
        auto wakeup = ControlWakeup::create(wakeupError);
        if (!wakeup) {
            error = "cannot create the listener wakeup: " + wakeupError;
            shutDown();
            return false;
        }
        shared_->listenerWakeup = std::move(wakeup);
    }
    ControlSocket listener = ControlSocket::listenOnLoopback(error);
    if (!listener.isValid()) {
        shutDown();
        return false;
    }
    const int port = listener.localPort();
    const std::int64_t startedAtMs = controlNowMs();
    try {
        acceptThread_ = std::thread(&ControlServer::acceptLoop, this, std::move(listener));
    } catch (...) {
        error = "cannot start the accepting thread";
        shutDown();
        return false;
    }

    // The listener accepts connections now; only then is the discovery file written.
    ControlDiscoveryRecord record;
    record.pid = shared_->pid;
    record.processStartTimeMs = controlProcessStartTimeMs();
    record.instanceId = *instanceId;
    record.port = port;
    record.token = *token;
    record.serverProof = *serverProof;
    record.launchNonce = launchNonce_;
    record.build = build_;
    record.startedAtMs = startedAtMs;
    if (!discovery_.publish(record, error)) {
        shutDown();
        return false;
    }
    if (readyFile_) {
        std::string readyError;
        if (!controlWritePrivateFile(*readyFile_, controlReadyFileContent(record.pid, record.instanceId), readyError))
            shared_->log("control API: the ready file was not written: " + readyError);
    }
    running_ = true;
    shared_->log("control API: listening on 127.0.0.1:" + std::to_string(port));
    return true;
}

void ControlServer::stop()
{
    std::lock_guard<std::mutex> lifecycle(lifecycleMutex_);
    if (!started_ || stopped_)
        return;
    shutDown();
    if (running_) {
        running_ = false;
        shared_->log("control API: stopped");
    }
}

void ControlServer::shutDown()
{
    stopped_ = true;
    // From here on new requests are answered with SHUTTING_DOWN; the accepting thread wakes and
    // ends; the handler ends its waiting requests with SHUTTING_DOWN (their replies queue and wake
    // the connection threads); only then do the sessions send their last responses and close.
    shared_->stopping = true;
    if (shared_->listenerWakeup)
        shared_->listenerWakeup->signal();
    shared_->handler->serverStopping();
    shared_->closing = true;
    if (acceptThread_.joinable())
        acceptThread_.join();
    // connections_ is safe to touch now: only the accepting thread modified it.
    for (auto& connection : connections_)
        connection->wakeup->signal();
    {
        std::unique_lock<std::mutex> lock(shared_->mutex);
        shared_->connectionFinished.wait_for(lock, std::chrono::milliseconds(kStopJoinTimeoutMs),
                                             [this] { return shared_->runningConnections == 0; });
    }
    bool allJoined = true;
    for (auto& connection : connections_) {
        if (connection->finished) {
            connection->thread.join();
        } else {
            // Cannot happen while every wait has a bounded deadline or is woken by stop(). The
            // thread owns its share of the shared state (handler included); it may still call the
            // log sink, whose captures must stay valid for that (see ControlServerConfig::log).
            connection->thread.detach();
            allJoined = false;
        }
    }
    connections_.clear();
    if (!allJoined)
        shared_->log("control API: a connection thread did not end in time and was detached");
    discovery_.withdraw();
    if (shared_->listenerWakeup) {
        shared_->listenerWakeup->close();
        shared_->listenerWakeup.reset();
    }
    // Networking stays acquired while a detached connection thread may still use sockets.
    if (networkingAcquired_ && allJoined)
        ControlSocket::releaseNetworking();
    networkingAcquired_ = false;
}

void ControlServer::acceptLoop(ControlSocket listener)
{
    auto& wakeup = *shared_->listenerWakeup;
    while (!shared_->stopping) {
        reapFinishedConnections();
        const int ready = listener.poll(true, false, -1, &wakeup.socket());
        if (ready < 0) {
            shared_->log("control API: the listening socket failed");
            break;
        }
        if (ready == 0) {
            ++shared_->listenerDeadlineWakes;
            continue;
        }
        if ((ready & ControlSocket::wakeupReadable) != 0) {
            wakeup.drain();
            continue;
        }
        if ((ready & ControlSocket::readable) == 0)
            continue;
        for (;;) {
            ControlSocket connection = listener.accept();
            if (!connection.isValid())
                break;
            admit(std::move(connection));
        }
    }
    listener.close();
}

void ControlServer::admit(ControlSocket connection)
{
    // Only loopback peers can reach a 127.0.0.1 listener; checked anyway.
    if (shared_->stopping || !connection.peerIsLoopback())
        return;
    {
        std::lock_guard<std::mutex> lock(shared_->mutex);
        // Close at once, without a byte, when enough connections already wait.
        if (shared_->pendingConnections >= shared_->limits.maxPreAuthConnections)
            return;
    }
    std::string wakeupError;
    auto wakeup = ControlWakeup::create(wakeupError);
    if (!wakeup) {
        shared_->log("control API: cannot create a connection wakeup: " + wakeupError);
        return;
    }
    auto record = std::make_shared<Connection>();
    record->wakeup = wakeup;
    {
        std::lock_guard<std::mutex> lock(shared_->mutex);
        ++shared_->pendingConnections;
        ++shared_->runningConnections;
    }
    try {
        record->thread = std::thread(runConnection, shared_, record, std::move(connection), Clock::now());
    } catch (...) {
        {
            std::lock_guard<std::mutex> lock(shared_->mutex);
            --shared_->pendingConnections;
            --shared_->runningConnections;
        }
        record->wakeup->close();
        shared_->log("control API: cannot start a connection thread");
        return;
    }
    connections_.push_back(std::move(record));
}

void ControlServer::reapFinishedConnections()
{
    auto finished = std::partition(connections_.begin(), connections_.end(),
                                   [](const std::shared_ptr<Connection>& c) { return !c->finished; });
    for (auto it = finished; it != connections_.end(); ++it)
        (*it)->thread.join();
    connections_.erase(finished, connections_.end());
}

} // namespace OpenTune

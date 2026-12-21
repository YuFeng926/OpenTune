// SPDX-License-Identifier: AGPL-3.0-or-later
#include "Control/ControlDiscovery.h"
#include "Control/ControlJson.h"
#include "Control/ControlProtocol.h"
#include "Control/ControlServer.h"
#include "Control/Ops/OpsRegistry.h"
#include "TestAssert.h"

#include <juce_core/juce_core.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

using namespace OpenTune;

namespace {

using Clock = std::chrono::steady_clock;
constexpr int kTimeoutMs = 3000;

// ---------------------------------------------------------------------------
// Test request handler: keeps pending completions and answers them on demand.

class TestHandler : public ControlRequestHandler
{
public:
    struct Pending
    {
        ControlRequestId id;
        ControlCompletion completion;
    };

    TestHandler()
    {
        hello_.name = "session.hello";
        hello_.capabilities = {"session.v1"};
        hello_.checkHello = &controlCheckHello;

        defer_.name = "test.defer";
        defer_.capabilities = {"session.v1"};

        wait_.name = "test.wait";
        wait_.capabilities = {"session.v1"};
    }

    std::vector<std::string> prepareInstance(std::string, std::vector<std::string> secrets) override
    {
        std::lock_guard<std::mutex> lock(mutex_);
        token_ = secrets.empty() ? std::string() : secrets[0];
        return {"session.v1"};
    }

    const ControlMethod* findMethod(const std::string& name) const override
    {
        if (name == hello_.name)
            return &hello_;
        if (name == defer_.name)
            return &defer_;
        if (name == wait_.name)
            return &wait_;
        return nullptr;
    }

    void handleRequest(const ControlMethod& method, ControlRequest request, ControlCompletion completion) override
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (method.name == defer_.name)
                deferred_ = Pending{std::move(request.id), completion};
            else if (method.name == wait_.name)
                waiting_ = Pending{std::move(request.id), completion};
        }
        changed_.notify_all();
    }

    void serverStopping() override
    {
        std::optional<Pending> deferred;
        std::optional<Pending> waiting;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stoppingThread_ = std::this_thread::get_id();
            deferred = deferred_;
            deferred_.reset();
            waiting = waiting_;
            waiting_.reset();
        }
        if (deferred)
            deferred->completion.respondError("SHUTTING_DOWN", "", "the control API is stopping", false);
        if (waiting)
            waiting->completion.respondError("SHUTTING_DOWN", "", "the control API is stopping", false);
    }

    std::string token() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return token_;
    }

    std::optional<Pending> takeDeferred(int timeoutMs)
    {
        std::unique_lock<std::mutex> lock(mutex_);
        if (!changed_.wait_for(lock, std::chrono::milliseconds(timeoutMs), [this] { return deferred_.has_value(); }))
            return std::nullopt;
        std::optional<Pending> pending = deferred_;
        deferred_.reset();
        return pending;
    }

    bool waitForWaiting(int timeoutMs)
    {
        std::unique_lock<std::mutex> lock(mutex_);
        return changed_.wait_for(lock, std::chrono::milliseconds(timeoutMs), [this] { return waiting_.has_value(); });
    }

    std::optional<std::thread::id> serverStoppingThread() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return stoppingThread_;
    }

private:
    ControlMethod hello_;
    ControlMethod defer_;
    ControlMethod wait_;
    mutable std::mutex mutex_;
    std::condition_variable changed_;
    std::string token_;
    std::optional<Pending> deferred_;
    std::optional<Pending> waiting_;
    std::optional<std::thread::id> stoppingThread_;
};

// ---------------------------------------------------------------------------
// Loopback client over the discovery file.

struct DiscoveryInfo
{
    int port = 0;
    std::string token;
};

std::optional<DiscoveryInfo> readDiscovery(const std::string& path)
{
    std::ifstream file(std::filesystem::u8path(path), std::ios::binary);
    if (!file)
        return std::nullopt;
    const std::string text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    const auto parsed = parseJson(text);
    if (!parsed.ok || !parsed.value.isObject())
        return std::nullopt;
    const auto* port = parsed.value.find("port");
    const auto* token = parsed.value.find("token");
    if (port == nullptr || !port->isNumber() || token == nullptr || !token->isString())
        return std::nullopt;
    return DiscoveryInfo{static_cast<int>(port->asDouble()), token->text()};
}

bool arrayContains(const JsonValue* array, std::string_view expected)
{
    if (array == nullptr || !array->isArray())
        return false;
    for (std::size_t i = 0; i < array->size(); ++i)
        if (array->at(i).isString() && array->at(i).text() == expected)
            return true;
    return false;
}

class Client
{
public:
    bool connect(int port) { return socket_.connect("127.0.0.1", port, kTimeoutMs); }

    bool sendRequest(int id, const char* method, const JsonValue& params)
    {
        auto request = JsonValue::object();
        request.appendMember("jsonrpc", JsonValue::string("2.0"));
        request.appendMember("id", JsonValue::integer(id));
        request.appendMember("method", JsonValue::string(method));
        request.appendMember("params", params);
        return writeAll(toJsonString(request) + "\n");
    }

    std::optional<JsonValue> readResponse(int timeoutMs)
    {
        const auto deadline = Clock::now() + std::chrono::milliseconds(timeoutMs);
        for (;;) {
            const std::size_t newline = buffer_.find('\n');
            if (newline != std::string::npos) {
                const std::string line = buffer_.substr(0, newline);
                buffer_.erase(0, newline + 1);
                const auto parsed = parseJson(line);
                if (!parsed.ok || !parsed.value.isObject())
                    return std::nullopt;
                return parsed.value;
            }
            if (!receiveMore(deadline))
                return std::nullopt;
        }
    }

    bool waitForClose(int timeoutMs)
    {
        const auto deadline = Clock::now() + std::chrono::milliseconds(timeoutMs);
        for (;;) {
            const auto remaining = remainingMs(deadline);
            if (remaining <= 0)
                return false;
            const int ready = socket_.waitUntilReady(true, remaining);
            if (ready < 0)
                return true;
            if (ready == 0)
                return false;
            char chunk[1024];
            const int received = socket_.read(chunk, static_cast<int>(sizeof(chunk)), false);
            if (received <= 0)
                return true;
        }
    }

    void close() { socket_.close(); }

private:
    static int remainingMs(Clock::time_point deadline)
    {
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
        return remaining <= 0 ? 0 : static_cast<int>(remaining);
    }

    bool writeAll(const std::string& bytes)
    {
        const auto deadline = Clock::now() + std::chrono::milliseconds(kTimeoutMs);
        std::size_t offset = 0;
        while (offset < bytes.size()) {
            const int written = socket_.write(bytes.data() + offset, static_cast<int>(bytes.size() - offset));
            if (written > 0) {
                offset += static_cast<std::size_t>(written);
                continue;
            }
            const int remaining = remainingMs(deadline);
            if (remaining <= 0 || socket_.waitUntilReady(false, remaining) <= 0)
                return false;
        }
        return true;
    }

    bool receiveMore(Clock::time_point deadline)
    {
        const int remaining = remainingMs(deadline);
        if (remaining <= 0 || socket_.waitUntilReady(true, remaining) <= 0)
            return false;
        char chunk[4096];
        const int received = socket_.read(chunk, static_cast<int>(sizeof(chunk)), false);
        if (received <= 0)
            return false;
        buffer_.append(chunk, static_cast<std::size_t>(received));
        return true;
    }

    juce::StreamingSocket socket_;
    std::string buffer_;
};

bool handshake(Client& client, const std::string& token)
{
    auto params = JsonValue::object();
    params.appendMember("protocol", JsonValue::string("2.0"));
    params.appendMember("token", JsonValue::string(token));
    auto clientInfo = JsonValue::object();
    clientInfo.appendMember("name", JsonValue::string("test"));
    clientInfo.appendMember("version", JsonValue::string("1"));
    params.appendMember("client", std::move(clientInfo));

    if (!client.sendRequest(1, "session.hello", params))
        return false;
    const auto response = client.readResponse(kTimeoutMs);
    if (!response)
        return false;
    const auto* id = response->find("id");
    const auto* result = response->find("result");
    if (id == nullptr || !id->isNumber() || id->asDouble() != 1 || result == nullptr || !result->isObject())
        return false;
    const auto* protocol = result->find("protocol");
    return protocol != nullptr && protocol->isString() && protocol->text() == "2.0"
           && arrayContains(result->find("capabilities"), "session.v1");
}

// ---------------------------------------------------------------------------
// Test instance: owns the discovery directory, server, handler and client.

std::string makeTempDirectory(const char* label)
{
    static int counter = 0;
    const auto directory = std::filesystem::current_path()
                           / ("opentune-control-" + std::string(label) + "-"
                              + std::to_string(controlCurrentProcessId()) + "-" + std::to_string(++counter));
    return directory.u8string();
}

bool fileExists(const std::string& path)
{
    std::error_code error;
    return std::filesystem::exists(std::filesystem::u8path(path), error);
}

void removeDirectory(const std::string& directory)
{
    std::error_code error;
    std::filesystem::remove_all(std::filesystem::u8path(directory), error);
}

std::unique_ptr<ControlServer> makeServer(const std::string& directory, const std::shared_ptr<TestHandler>& handler,
                                          const std::shared_ptr<std::atomic<bool>>& detached)
{
    ControlServerConfig config;
    config.discoveryDirectory = directory;
    config.build.appVersion = "test";
    config.build.commit = std::string(40, 'a');
    config.build.sourceUrl = "https://example.invalid";
    config.limits.idleTimeoutMs = 600000;
    config.handler = handler;
    config.log = [detached](const std::string& line) {
        if (line.find("detached") != std::string::npos)
            detached->store(true);
    };
    return std::make_unique<ControlServer>(std::move(config));
}

struct TestInstance
{
    explicit TestInstance(const char* label)
        : directory(makeTempDirectory(label))
        , handler(std::make_shared<TestHandler>())
        , detached(std::make_shared<std::atomic<bool>>(false))
        , server(makeServer(directory, handler, detached))
        , discoveryPath(ControlDiscovery(directory).filePath())
    {}

    ~TestInstance()
    {
        server->stop();
        client.close();
        removeDirectory(directory);
    }

    bool start()
    {
        std::string error;
        const bool started = server->start(error);
        if (!started)
            std::fprintf(stderr, "control server did not start in %s: %s\n", directory.c_str(), error.c_str());
        return check(started, "control server starts");
    }

    bool openSession()
    {
        const auto discovery = readDiscovery(discoveryPath);
        if (!check(discovery.has_value(), "discovery file is readable"))
            return false;
        if (!check(discovery->token == handler->token(), "discovery file carries the instance token"))
            return false;
        if (!check(client.connect(discovery->port), "client connects to the discovery port"))
            return false;
        return check(handshake(client, discovery->token), "session.hello succeeds");
    }

    std::string directory;
    std::shared_ptr<TestHandler> handler;
    std::shared_ptr<std::atomic<bool>> detached;
    std::unique_ptr<ControlServer> server;
    std::string discoveryPath;
    Client client;
};

// ---------------------------------------------------------------------------
// Scenarios

void testSilentInstanceHasNoDeadlineWakesAndStopsInTime()
{
    TestInstance instance("silent");
    if (!instance.start() || !instance.openSession())
        return;

    // Longer than the removed 250 ms poll interval: a silent instance must not wake on a deadline.
    std::this_thread::sleep_for(std::chrono::milliseconds(400));
    const auto stats = instance.server->waitStats();
    check(stats.listenerDeadlineWakes == 0, "a silent listener does not wake on a deadline");
    check(stats.connectionDeadlineWakes == 0, "a silent connection does not wake on a deadline");

    const auto stopStarted = Clock::now();
    instance.server->stop();
    check(Clock::now() - stopStarted < std::chrono::milliseconds(2000),
          "stop finishes within the existing join bound");
    check(!instance.detached->load(), "no connection thread is detached during stop");
    check(!fileExists(instance.discoveryPath), "stop removes the discovery file");
}

void testDeferredCompletionFromAnotherThreadReachesClient()
{
    TestInstance instance("defer");
    if (!instance.start() || !instance.openSession())
        return;

    check(instance.client.sendRequest(2, "test.defer", JsonValue::object()), "deferred request is sent");
    const auto pending = instance.handler->takeDeferred(kTimeoutMs);
    if (check(pending.has_value(), "handler receives the deferred request")) {
        check(pending->id.key() == ControlRequestId::fromInteger(2).key(), "handler receives the request id");

        auto result = JsonValue::object();
        result.appendMember("value", JsonValue::integer(42));
        result.appendMember("label", JsonValue::string("deferred"));
        struct CallbackState
        {
            std::mutex mutex;
            std::condition_variable changed;
            std::thread::id thread;
            bool done = false;
        };
        auto callback = std::make_shared<CallbackState>();
        std::thread responder([completion = pending->completion, result, callback] {
            completion.respondFinalResult(result, [callback] {
                {
                    std::lock_guard<std::mutex> lock(callback->mutex);
                    callback->thread = std::this_thread::get_id();
                    callback->done = true;
                }
                callback->changed.notify_all();
            });
        });
        const auto responderId = responder.get_id();
        responder.join();

        const auto response = instance.client.readResponse(kTimeoutMs);
        if (check(response.has_value(), "deferred response arrives")) {
            const auto* id = response->find("id");
            const auto* resultMember = response->find("result");
            check(id != nullptr && id->isNumber() && id->asDouble() == 2, "deferred response carries the request id");
            check(response->find("error") == nullptr, "deferred response is not an error");
            if (check(resultMember != nullptr && resultMember->isObject(), "deferred response carries a result object")) {
                const auto* value = resultMember->find("value");
                const auto* label = resultMember->find("label");
                check(value != nullptr && value->isNumber() && value->asDouble() == 42,
                      "deferred result value is intact");
                check(label != nullptr && label->isString() && label->text() == "deferred",
                      "deferred result label is intact");
            }
        }
        bool callbackRan = false;
        std::thread::id callbackThread;
        {
            std::unique_lock<std::mutex> lock(callback->mutex);
            callbackRan = callback->changed.wait_for(lock, std::chrono::milliseconds(kTimeoutMs),
                                                     [&] { return callback->done; });
            callbackThread = callback->thread;
        }
        check(callbackRan && callbackThread != responderId && callbackThread != std::this_thread::get_id(),
              "the final send callback runs on the connection thread, not the responder thread");
    }

    instance.server->stop();
    check(!fileExists(instance.discoveryPath), "stop removes the discovery file");
}

void testStopAnswersPendingRequestWithoutLosingIt()
{
    TestInstance instance("stop");
    if (!instance.start() || !instance.openSession())
        return;

    check(instance.client.sendRequest(3, "test.wait", JsonValue::object()), "waiting request is sent");
    if (!check(instance.handler->waitForWaiting(kTimeoutMs), "handler holds the waiting request"))
        return;

    const auto stopStarted = Clock::now();
    instance.server->stop();
    check(Clock::now() - stopStarted < std::chrono::milliseconds(2000),
          "stop with a pending request finishes within the existing join bound");
    check(!instance.detached->load(), "no connection thread is detached during stop");
    const auto stoppingThread = instance.handler->serverStoppingThread();
    check(stoppingThread.has_value() && *stoppingThread == std::this_thread::get_id(),
          "serverStopping runs on the stop thread");
    check(!fileExists(instance.discoveryPath), "stop removes the discovery file");

    const auto response = instance.client.readResponse(kTimeoutMs);
    if (check(response.has_value(), "pending request is answered while stopping")) {
        const auto* id = response->find("id");
        check(id != nullptr && id->isNumber() && id->asDouble() == 3, "stop response carries the request id");
        const auto* error = response->find("error");
        if (check(error != nullptr && error->isObject(), "stop response is an error")) {
            const auto* data = error->find("data");
            if (check(data != nullptr && data->isObject(), "stop error carries data")) {
                const auto* kind = data->find("kind");
                const auto* reason = data->find("reason");
                const auto* executed = data->find("executed");
                check(kind != nullptr && kind->isString() && kind->text() == "SHUTTING_DOWN",
                      "stop error kind is SHUTTING_DOWN");
                check(reason == nullptr || (reason->isString() && reason->text().empty()),
                      "stop error has no reason");
                check(executed != nullptr && executed->isBoolean() && !executed->asBoolean(),
                      "stop error was not executed");
            }
        }
    }
    check(instance.client.waitForClose(kTimeoutMs), "connection ends after the stop response");
}

} // namespace

int main()
{
    testSilentInstanceHasNoDeadlineWakesAndStopsInTime();
    testDeferredCompletionFromAnotherThreadReachesClient();
    testStopAnswersPendingRequestWithoutLosingIt();
    return failures == 0 ? 0 : 1;
}

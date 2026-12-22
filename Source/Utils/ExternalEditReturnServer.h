#pragma once

// Localhost listener for the external edit session return notification.
// Header-only so PluginProcessor.cpp and the IPC contract test use the same
// production class; the listener/connection threads and the message-thread
// handoff are unchanged.

#include <juce_events/juce_events.h>

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <vector>

namespace OpenTune {

#if !JucePlugin_Build_Standalone

namespace ExternalEditReturnDetail {

class ExternalEditReturnConnection;

struct ExternalEditReturnState
{
    std::mutex mutex;
    std::vector<ExternalEditReturnConnection*> connections;
    std::atomic<bool> alive{true};
    std::function<void()> onReturned;
};

// Server-side connection: the connection thread only posts to the message
// queue; the returned files remain the single source of truth.
class ExternalEditReturnConnection final : public juce::InterprocessConnection
{
public:
    explicit ExternalEditReturnConnection(std::shared_ptr<ExternalEditReturnState> state)
        : juce::InterprocessConnection(false), state_(std::move(state)) {}

    ~ExternalEditReturnConnection() override
    {
        disconnect(4000, juce::InterprocessConnection::Notify::no);
    }

    void connectionMade() override {}
    void connectionLost() override {}

    void messageReceived(const juce::MemoryBlock&) override
    {
        auto state = state_;
        juce::MessageManager::callAsync([state = std::move(state)] {
            if (!state->alive.load(std::memory_order_acquire))
                return;
            if (state->onReturned)
                state->onReturned();
        });
    }

private:
    std::shared_ptr<ExternalEditReturnState> state_;
};

} // namespace ExternalEditReturnDetail

// Localhost listener for the external edit session return notification.
class ExternalEditReturnServer final : public juce::InterprocessConnectionServer
{
public:
    explicit ExternalEditReturnServer(std::function<void()> onReturned)
        : state_(std::make_shared<ExternalEditReturnDetail::ExternalEditReturnState>())
    {
        state_->onReturned = std::move(onReturned);
    }

    ~ExternalEditReturnServer() override { stopAndRelease(); }

    bool start()
    {
        // JUCE's socket listener rejects port 0 even though the OS supports it;
        // pick from the IANA dynamic range and let the bind result decide.
        for (int attempt = 0; attempt < 8; ++attempt) {
            const int candidate = 49152 + juce::Random::getSystemRandom().nextInt(65536 - 49152);
            if (beginWaitingForSocket(candidate, "127.0.0.1")) {
                port_ = getBoundPort();
                if (port_ > 0)
                    return true;
                stop();
            }
        }
        return false;
    }

    int port() const noexcept { return port_; }

    void stopAndRelease() noexcept
    {
        state_->alive.store(false, std::memory_order_release);
        stop();
        std::vector<ExternalEditReturnDetail::ExternalEditReturnConnection*> connections;
        {
            std::lock_guard<std::mutex> lock(state_->mutex);
            connections.swap(state_->connections);
        }
        for (auto* connection : connections)
            delete connection;
    }

    juce::InterprocessConnection* createConnectionObject() override
    {
        if (!state_->alive.load(std::memory_order_acquire))
            return nullptr;
        auto* connection =
            new ExternalEditReturnDetail::ExternalEditReturnConnection(state_);
        std::lock_guard<std::mutex> lock(state_->mutex);
        state_->connections.push_back(connection);
        return connection;
    }

private:
    std::shared_ptr<ExternalEditReturnDetail::ExternalEditReturnState> state_;
    int port_ = -1;
};

#endif // !JucePlugin_Build_Standalone

} // namespace OpenTune

// SPDX-License-Identifier: AGPL-3.0-or-later
#include "../Source/Control/ControlMessageThread.h"

#include <juce_events/juce_events.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <functional>
#include <limits>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace {

// Reference implementation of the old timeout protocol, copied from ControlMessageThread at
// HEAD f8b8dd4d. It keeps the message-thread expired branch that completed TimedOut itself so the
// new deadline-worker-only path can be compared value by value. Test-local and not production-reachable.
class LegacyControlMessageThread
{
    struct Shared;

public:
    enum class CallResult { Done, Failed, TimedOut, Stopped, NotPosted };

    class Handle
    {
    public:
        Handle() = default;
        bool post(std::function<void()> fn, std::function<void()> onStopped = {}) const;
        void submit(std::function<void()> fn, int timeoutMs, std::function<void(CallResult)> completion) const;
        bool isAlive() const;

    private:
        friend class LegacyControlMessageThread;
        explicit Handle(std::shared_ptr<Shared> shared) : shared_(std::move(shared)) {}
        std::shared_ptr<Shared> shared_;
    };

    LegacyControlMessageThread();
    ~LegacyControlMessageThread();
    LegacyControlMessageThread(const LegacyControlMessageThread&) = delete;
    LegacyControlMessageThread& operator=(const LegacyControlMessageThread&) = delete;

    Handle handle();
    void close();
    void stop();

private:
    static void timeoutLoop(std::shared_ptr<Shared> shared);
    std::shared_ptr<Shared> shared_;
    std::thread deadlineThread_;
};

using Clock = std::chrono::steady_clock;

struct LegacyAsyncCallState;
using LegacyAsyncDeadlines = std::multimap<Clock::time_point, std::shared_ptr<LegacyAsyncCallState>>;

struct LegacyAsyncCallState
{
    enum class Phase {
        Queued,
        Running,
        Finished,
        TimedOut,
        Stopped
    };

    Phase phase = Phase::Queued;
    Clock::time_point expiresAt;
    LegacyAsyncDeadlines::iterator deadline;
    std::function<void(LegacyControlMessageThread::CallResult)> completion;
};

struct LegacyPostedCallState;
using LegacyPostedCalls = std::list<std::shared_ptr<LegacyPostedCallState>>;

struct LegacyPostedCallState
{
    enum class Phase {
        Queued,
        Running,
        Stopped
    };

    Phase phase = Phase::Queued;
    LegacyPostedCalls::iterator pending;
    std::function<void()> fn;
    std::function<void()> onStopped;
};

void completeAsync(std::function<void(LegacyControlMessageThread::CallResult)> completion,
                   LegacyControlMessageThread::CallResult result) noexcept
{
    if (!completion)
        return;
    try {
        completion(result);
    } catch (...) {
    }
}

void runPosted(std::function<void()> fn) noexcept
{
    if (!fn)
        return;
    try {
        fn();
    } catch (...) {
    }
}

} // namespace

struct LegacyControlMessageThread::Shared
{
    mutable std::mutex mutex;
    std::condition_variable changed;
    std::atomic<bool> alive{true};
    LegacyAsyncDeadlines deadlines;
    LegacyPostedCalls posts;
};

namespace {

LegacyControlMessageThread::LegacyControlMessageThread() : shared_(std::make_shared<Shared>()) {}

LegacyControlMessageThread::~LegacyControlMessageThread()
{
    stop();
}

LegacyControlMessageThread::Handle LegacyControlMessageThread::handle()
{
    jassert(juce::MessageManager::existsAndIsCurrentThread());
    if (shared_->alive.load() && !deadlineThread_.joinable())
        deadlineThread_ = std::thread(&LegacyControlMessageThread::timeoutLoop, shared_);
    return Handle(shared_);
}

bool LegacyControlMessageThread::Handle::post(std::function<void()> fn, std::function<void()> onStopped) const
{
    if (!fn) {
        runPosted(std::move(onStopped));
        return false;
    }

    auto shared = shared_;
    auto state = std::make_shared<LegacyPostedCallState>();
    state->fn = std::move(fn);
    state->onStopped = std::move(onStopped);
    std::function<void()> rejected;
    bool queued = false;
    {
        std::lock_guard<std::mutex> lock(shared->mutex);
        if (!shared->alive.load()) {
            state->phase = LegacyPostedCallState::Phase::Stopped;
            rejected = std::move(state->onStopped);
        } else {
            shared->posts.push_back(state);
            state->pending = std::prev(shared->posts.end());
            queued = true;
        }
    }
    if (!queued) {
        runPosted(std::move(rejected));
        return false;
    }

    const bool posted = juce::MessageManager::callAsync([shared, state] {
        std::function<void()> run;
        std::function<void()> reject;
        {
            std::lock_guard<std::mutex> lock(shared->mutex);
            if (state->phase != LegacyPostedCallState::Phase::Queued)
                return;
            shared->posts.erase(state->pending);
            if (shared->alive.load()) {
                state->phase = LegacyPostedCallState::Phase::Running;
                run = std::move(state->fn);
            } else {
                state->phase = LegacyPostedCallState::Phase::Stopped;
                reject = std::move(state->onStopped);
            }
        }
        runPosted(std::move(run));
        runPosted(std::move(reject));
    });

    if (!posted) {
        {
            std::lock_guard<std::mutex> lock(shared->mutex);
            if (state->phase == LegacyPostedCallState::Phase::Queued) {
                shared->posts.erase(state->pending);
                state->phase = LegacyPostedCallState::Phase::Stopped;
                rejected = std::move(state->onStopped);
            }
        }
        runPosted(std::move(rejected));
    }
    return posted;
}

void LegacyControlMessageThread::Handle::submit(std::function<void()> fn, int timeoutMs,
                                                std::function<void(CallResult)> completion) const
{
    auto shared = shared_;
    auto state = std::make_shared<LegacyAsyncCallState>();
    state->expiresAt = Clock::now() + std::chrono::milliseconds(std::max(timeoutMs, 0));
    state->completion = std::move(completion);

    std::function<void(CallResult)> immediateCompletion;
    CallResult immediateResult = CallResult::NotPosted;
    {
        std::unique_lock<std::mutex> lock(shared->mutex);
        if (!fn) {
            immediateCompletion = std::move(state->completion);
        } else if (!shared->alive.load()) {
            immediateCompletion = std::move(state->completion);
            immediateResult = CallResult::Stopped;
        } else {
            state->deadline = shared->deadlines.emplace(state->expiresAt, state);
            const bool posted = juce::MessageManager::callAsync([shared, state, fn = std::move(fn)] {
                std::function<void(CallResult)> expiredCompletion;
                bool expired = false;
                {
                    std::lock_guard<std::mutex> lock(shared->mutex);
                    if (state->phase != LegacyAsyncCallState::Phase::Queued)
                        return;
                    shared->deadlines.erase(state->deadline);
                    expired = Clock::now() >= state->expiresAt;
                    if (expired) {
                        state->phase = LegacyAsyncCallState::Phase::TimedOut;
                        expiredCompletion = std::move(state->completion);
                    } else {
                        state->phase = LegacyAsyncCallState::Phase::Running;
                    }
                }
                shared->changed.notify_all();
                if (expired) {
                    completeAsync(std::move(expiredCompletion), CallResult::TimedOut);
                    return;
                }

                bool threw = false;
                try {
                    fn();
                } catch (...) {
                    threw = true;
                }

                std::function<void(CallResult)> finishedCompletion;
                {
                    std::lock_guard<std::mutex> lock(shared->mutex);
                    state->phase = LegacyAsyncCallState::Phase::Finished;
                    finishedCompletion = std::move(state->completion);
                }
                completeAsync(std::move(finishedCompletion), threw ? CallResult::Failed : CallResult::Done);
            });
            if (!posted) {
                shared->deadlines.erase(state->deadline);
                state->phase = LegacyAsyncCallState::Phase::Finished;
                immediateCompletion = std::move(state->completion);
            }
        }
    }
    shared->changed.notify_all();
    completeAsync(std::move(immediateCompletion), immediateResult);
}

void LegacyControlMessageThread::timeoutLoop(std::shared_ptr<Shared> shared)
{
    std::unique_lock<std::mutex> lock(shared->mutex);
    for (;;) {
        if (!shared->alive.load())
            return;
        if (shared->deadlines.empty()) {
            shared->changed.wait(lock);
            continue;
        }

        const auto first = shared->deadlines.begin();
        const auto state = first->second;
        if (Clock::now() < first->first) {
            const auto deadline = first->first;
            shared->changed.wait_until(lock, deadline);
            continue;
        }

        shared->deadlines.erase(first);
        state->phase = LegacyAsyncCallState::Phase::TimedOut;
        auto completion = std::move(state->completion);
        lock.unlock();
        completeAsync(std::move(completion), CallResult::TimedOut);
        lock.lock();
    }
}

void LegacyControlMessageThread::close()
{
    jassert(juce::MessageManager::existsAndIsCurrentThread());
    auto shared = shared_;
    std::vector<std::function<void(CallResult)>> completions;
    std::vector<std::function<void()>> postStops;
    LegacyAsyncDeadlines pendingDeadlines;
    {
        std::lock_guard<std::mutex> lock(shared->mutex);
        if (shared->alive.exchange(false)) {
            for (const auto& state : shared->posts) {
                state->phase = LegacyPostedCallState::Phase::Stopped;
                if (state->onStopped)
                    postStops.push_back(std::move(state->onStopped));
                state->fn = {};
            }
            shared->posts.clear();
            pendingDeadlines.swap(shared->deadlines);
            for (auto& entry : pendingDeadlines) {
                entry.second->phase = LegacyAsyncCallState::Phase::Stopped;
                completions.push_back(std::move(entry.second->completion));
            }
        }
    }
    shared->changed.notify_all();
    for (auto& onStopped : postStops)
        runPosted(std::move(onStopped));
    for (auto& completion : completions)
        completeAsync(std::move(completion), CallResult::Stopped);
}

void LegacyControlMessageThread::stop()
{
    jassert(juce::MessageManager::existsAndIsCurrentThread());
    auto worker = std::move(deadlineThread_);
    close();
    if (worker.joinable())
        worker.join();
}

bool LegacyControlMessageThread::Handle::isAlive() const
{
    return shared_ && shared_->alive.load();
}

void trace(const char* message)
{
    std::fprintf(stderr, "%s\n", message);
    std::fflush(stderr);
}

struct ProtocolSample
{
    bool aTimedOut = false;
    int aCompletions = 0;
    bool aExecuted = false;
    std::thread::id aCompletionThread;
    bool bTimedOut = false;
    int bCompletions = 0;
    bool bExecuted = false;
    bool bCompletedBeforeRelease = false;
    std::thread::id bCompletionThread;
};

template <typename Control>
ProtocolSample runTimeoutRace(typename Control::Handle handle, bool& correct)
{
    using Result = typename Control::CallResult;
    constexpr int admissionTimeout = std::numeric_limits<int>::max();

    std::mutex mutex;
    std::condition_variable changed;
    bool hStarted = false;
    bool releaseH = false;
    bool aEntered = false;
    bool releaseA = false;
    bool markerReached = false;
    bool aExited = false;
    bool aExecuted = false;
    bool bExecuted = false;
    bool bCompletedBeforeRelease = false;
    Result aResult = Result::NotPosted;
    Result bResult = Result::NotPosted;
    int aCompletions = 0;
    int bCompletions = 0;
    std::thread::id aCompletionThread;
    std::thread::id bCompletionThread;

    // H occupies the message thread until the driver releases it.
    handle.submit([&] {
        std::unique_lock<std::mutex> lock(mutex);
        hStarted = true;
        changed.notify_all();
        changed.wait(lock, [&] { return releaseH; });
    }, admissionTimeout, [](Result) {});

    {
        std::unique_lock<std::mutex> lock(mutex);
        changed.wait(lock, [&] { return hStarted; });
    }
    trace("hStarted");

    // A times out on the deadline worker, whose completion then blocks the worker itself.
    handle.submit([&] { aExecuted = true; }, 0, [&](Result value) {
        std::unique_lock<std::mutex> lock(mutex);
        correct &= value == Result::TimedOut;
        aResult = value;
        ++aCompletions;
        aCompletionThread = std::this_thread::get_id();
        aEntered = true;
        changed.notify_all();
        changed.wait(lock, [&] { return releaseA; });
        aExited = true;
        changed.notify_all();
    });
    {
        std::unique_lock<std::mutex> lock(mutex);
        changed.wait(lock, [&] { return aEntered; });
    }
    trace("aEntered");

    // B is queued behind H with timeout 0; its message callback runs only after H releases.
    handle.submit([&] { bExecuted = true; }, 0, [&](Result value) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            correct &= value == Result::TimedOut;
            bResult = value;
            ++bCompletions;
            bCompletionThread = std::this_thread::get_id();
        }
        changed.notify_all();
    });
    handle.post([&] {
        {
            std::lock_guard<std::mutex> lock(mutex);
            markerReached = true;
        }
        changed.notify_all();
    });
    {
        std::lock_guard<std::mutex> lock(mutex);
        releaseH = true;
    }
    changed.notify_all();

    {
        std::unique_lock<std::mutex> lock(mutex);
        changed.wait(lock, [&] { return markerReached; });
        bCompletedBeforeRelease = bCompletions > 0;
        releaseA = true;
    }
    changed.notify_all();
    trace("marker released A");

    {
        std::unique_lock<std::mutex> lock(mutex);
        changed.wait(lock, [&] { return aExited && bCompletions >= 1; });
    }
    trace("settled");

    ProtocolSample sample;
    sample.aTimedOut = aResult == Result::TimedOut;
    sample.aCompletions = aCompletions;
    sample.aExecuted = aExecuted;
    sample.aCompletionThread = aCompletionThread;
    sample.bTimedOut = bResult == Result::TimedOut;
    sample.bCompletions = bCompletions;
    sample.bExecuted = bExecuted;
    sample.bCompletedBeforeRelease = bCompletedBeforeRelease;
    sample.bCompletionThread = bCompletionThread;
    return sample;
}

bool sameProtocol(const ProtocolSample& lhs, const ProtocolSample& rhs)
{
    return lhs.aTimedOut == rhs.aTimedOut
        && lhs.aCompletions == rhs.aCompletions
        && lhs.aExecuted == rhs.aExecuted
        && lhs.bTimedOut == rhs.bTimedOut
        && lhs.bCompletions == rhs.bCompletions
        && lhs.bExecuted == rhs.bExecuted;
}

} // namespace

int main()
{
    juce::ScopedJuceInitialiser_GUI gui;
    auto* messages = juce::MessageManager::getInstance();
    const auto messageId = std::this_thread::get_id();

    OpenTune::ControlMessageThread production;
    const auto productionHandle = production.handle();
    LegacyControlMessageThread legacy;
    const auto legacyHandle = legacy.handle();

    bool correct = true;
    ProtocolSample newSample;
    ProtocolSample oldSample;

    std::thread driver([&] {
        trace("new start");
        newSample = runTimeoutRace<OpenTune::ControlMessageThread>(productionHandle, correct);
        trace("old start");
        oldSample = runTimeoutRace<LegacyControlMessageThread>(legacyHandle, correct);
        trace("post stop");
        productionHandle.post([&] {
            trace("stop task");
            production.stop();
            legacy.stop();
            messages->stopDispatchLoop();
            trace("stopped");
        });
    });

    messages->runDispatchLoop();
    driver.join();

    bool ok = correct;
    ok &= sameProtocol(oldSample, newSample);
    ok &= newSample.aTimedOut && newSample.bTimedOut;
    ok &= oldSample.aTimedOut && oldSample.bTimedOut;
    ok &= newSample.aCompletions == 1 && newSample.bCompletions == 1;
    ok &= oldSample.aCompletions == 1 && oldSample.bCompletions == 1;
    ok &= !newSample.aExecuted && !newSample.bExecuted;
    ok &= !oldSample.aExecuted && !oldSample.bExecuted;
    // AP-10: the protocol result is unchanged; only the completing thread moves off the message thread.
    ok &= newSample.bCompletedBeforeRelease == false;
    ok &= oldSample.bCompletedBeforeRelease == true;
    ok &= newSample.aCompletionThread != messageId;
    ok &= oldSample.aCompletionThread != messageId;
    ok &= newSample.bCompletionThread != messageId;
    ok &= newSample.bCompletionThread == newSample.aCompletionThread;
    ok &= oldSample.bCompletionThread == messageId;

    return ok ? 0 : 1;
}

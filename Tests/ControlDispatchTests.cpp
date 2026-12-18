// SPDX-License-Identifier: AGPL-3.0-or-later
#include "../Source/Control/ControlMessageThread.h"

#include <juce_events/juce_events.h>

#include <condition_variable>
#include <limits>
#include <mutex>
#include <thread>

int main()
{
    using OpenTune::ControlMessageThread;
    using Result = ControlMessageThread::CallResult;
    juce::ScopedJuceInitialiser_GUI gui;
    auto* messages = juce::MessageManager::getInstance();
    const auto messageId = std::this_thread::get_id();
    ControlMessageThread control;
    const auto handle = control.handle();
    // Positive timeout permits admission. Barriers and stop(), not elapsed time, drive the test.
    constexpr int admissionTimeout = std::numeric_limits<int>::max();
    std::mutex mutex;
    std::condition_variable changed;
    bool started = false;
    bool timedOut = false;
    bool executed = false;
    int completed = 0;
    int cancelled = 0;
    int timeouts = 0;
    bool correct = true;

    handle.submit([&] {
        std::unique_lock<std::mutex> lock(mutex);
        started = true;
        changed.notify_one();
        changed.wait(lock, [&] { return timedOut; });
    }, admissionTimeout, [&](Result value) {
        correct &= value == Result::Done && std::this_thread::get_id() == messageId;
        ++completed;
        control.stop();
        messages->stopDispatchLoop();
    });

    std::thread submitter([&] {
        {
            std::unique_lock<std::mutex> lock(mutex);
            changed.wait(lock, [&] { return started; });
        }
        handle.submit([&] { executed = true; }, admissionTimeout, [&](Result value) {
            correct &= value == Result::Stopped && std::this_thread::get_id() == messageId;
            ++cancelled;
        });
        handle.submit([&] { executed = true; }, 0, [&](Result value) {
            {
                std::lock_guard<std::mutex> lock(mutex);
                correct &= value == Result::TimedOut && std::this_thread::get_id() != messageId;
                ++timeouts;
                timedOut = true;
            }
            changed.notify_one();
        });
    });
    messages->runDispatchLoop();
    submitter.join();
    return correct && !executed && completed == 1 && cancelled == 1 && timeouts == 1 ? 0 : 1;
}

#include "../Source/Utils/RealtimeSnapshot.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <thread>

namespace {

bool testImmediatePublication()
{
    OpenTune::RealtimeSnapshot<int> snapshot;
    snapshot.publish(std::make_shared<const int>(0));
    auto held = snapshot.read();
    for (int value = 1; value <= 8; ++value)
        snapshot.publish(std::make_shared<const int>(value));

    const auto current = snapshot.read();
    if (!held || *held != 0 || !current || *current != 8 || *snapshot.latestOwner() != 8
        || snapshot.retiredCount() != 1 || snapshot.collect())
        return false;

    held = {};
    return snapshot.collect() && snapshot.retiredCount() == 0 && snapshot.hasReaders();
}

bool testIndependentGenerations()
{
    OpenTune::RealtimeSnapshot<int> snapshot;
    std::array<OpenTune::RealtimeSnapshot<int>::Read, 3> held;
    for (int i = 0; i < 3; ++i) {
        snapshot.publish(std::make_shared<const int>(i));
        held[i] = snapshot.read();
    }
    snapshot.publish(std::make_shared<const int>(3));
    held[1] = {};
    if (snapshot.collect() || snapshot.retiredCount() != 2 || *held[0] != 0 || *held[2] != 2)
        return false;
    held = {};
    return !snapshot.hasReaders() && snapshot.collect() && snapshot.retiredCount() == 0;
}

bool testClearRetainsVersionForActiveReader()
{
    OpenTune::RealtimeSnapshot<int> snapshot;
    snapshot.publish(std::make_shared<const int>(0));
    auto held = snapshot.read();
    for (int i = 1; i <= 3; ++i)
        snapshot.publish(std::make_shared<const int>(i));
    snapshot.clear();
    if (!held || *held != 0 || snapshot.read() || snapshot.latestOwner() != nullptr
        || snapshot.retiredCount() != 1)
        return false;
    held = {};
    return snapshot.collect() && snapshot.retiredCount() == 0;
}

struct DestructionLog
{
    const std::thread::id controlThread = std::this_thread::get_id();
    std::atomic<bool> wrongThread{false};
    std::atomic<int> count{0};
};

struct Payload
{
    Payload(uint64_t value, DestructionLog& log) : destroyed(log) { samples.fill(value); }

    ~Payload()
    {
        if (std::this_thread::get_id() != destroyed.controlThread)
            destroyed.wrongThread.store(true, std::memory_order_relaxed);
        destroyed.count.fetch_add(1, std::memory_order_relaxed);
    }

    std::array<uint64_t, 64> samples{};
    DestructionLog& destroyed;
};

bool testReservedPublicationDefersReclamation()
{
    DestructionLog log;
    OpenTune::RealtimeSnapshot<Payload> snapshot;
    snapshot.publish(std::make_shared<Payload>(0, log));
    auto next = std::make_shared<const Payload>(1, log);
    snapshot.ensureFreeSlots(2);
    static_assert(noexcept(snapshot.publishNoReclaim(std::move(next))));
    snapshot.publishNoReclaim(std::move(next));
    if (snapshot.retiredCount() != 1 || log.count != 0 || snapshot.read()->samples.front() != 1)
        return false;
    if (!snapshot.collect() || snapshot.retiredCount() != 0 || log.count != 1)
        return false;
    snapshot.clear();
    return log.count == 2 && !log.wrongThread;
}

template<std::size_t Count>
bool testChunkGrowth()
{
    DestructionLog log;
    OpenTune::RealtimeSnapshot<Payload> snapshot;
    std::array<OpenTune::RealtimeSnapshot<Payload>::Read, Count> held;
    for (std::size_t i = 0; i < held.size(); ++i) {
        snapshot.publish(std::make_shared<Payload>(i, log));
        held[i] = snapshot.read();
    }
    snapshot.publish(std::make_shared<Payload>(Count, log));
    if (snapshot.read()->samples.front() != Count)
        return false;
    if (snapshot.retiredCount() != held.size() || log.count != 0)
        return false;
    for (std::size_t i = 0; i < held.size(); ++i)
        if (!held[i] || held[i]->samples.front() != i)
            return false;
    std::thread reader([&held] { held = {}; });
    reader.join();
    if (log.count != 0 || !snapshot.collect() || snapshot.retiredCount() != 0
        || log.count != static_cast<int>(Count))
        return false;
    snapshot.clear();
    return log.count == static_cast<int>(Count + 1) && !log.wrongThread;
}

bool testConcurrentReadersAndContinuousPublication()
{
    DestructionLog log;
    OpenTune::RealtimeSnapshot<Payload> snapshot;
    snapshot.publish(std::make_shared<Payload>(0, log));
    std::atomic<int> ready{0};
    std::atomic<bool> finished{false};
    std::array<bool, 2> intact{true, true};
    std::array<std::thread, 2> readers;
    for (std::size_t index = 0; index < readers.size(); ++index)
        readers[index] = std::thread([&, index] {
            ready.fetch_add(1, std::memory_order_release);
            uint64_t last = 0;
            do
            {
                const auto borrowed = snapshot.read();
                if (!borrowed || borrowed->samples.front() < last) {
                    intact[index] = false;
                    break;
                }
                last = borrowed->samples.front();
                for (const auto value : borrowed->samples)
                    intact[index] = intact[index] && value == last;
            }
            while (!finished.load(std::memory_order_acquire));
        });

    while (ready.load(std::memory_order_acquire) != static_cast<int>(readers.size()))
        std::this_thread::yield();
    bool bounded = true;
    constexpr int finalValue = 8192;
    for (int value = 1; value <= finalValue; ++value)
    {
        snapshot.publish(std::make_shared<Payload>(value, log));
        snapshot.collect();
        bounded = bounded && snapshot.retiredCount() <= readers.size();
    }
    finished.store(true, std::memory_order_release);
    for (auto& reader : readers)
        reader.join();

    const bool collected = snapshot.collect();
    const bool latest = snapshot.latestOwner()->samples.front() == finalValue;
    snapshot.clear();
    return collected && bounded && latest && intact[0] && intact[1]
        && !log.wrongThread && log.count == finalValue + 1;
}

} // namespace

int main()
{
    if (!testImmediatePublication()) {
        std::fputs("FAIL: reader blocked latest publication\n", stderr);
        return 1;
    }
    if (!testIndependentGenerations()) {
        std::fputs("FAIL: generations did not retire independently\n", stderr);
        return 1;
    }
    if (!testClearRetainsVersionForActiveReader()) {
        std::fputs("FAIL: clear did not immediately publish the empty view\n", stderr);
        return 1;
    }
    if (!testReservedPublicationDefersReclamation()) {
        std::fputs("FAIL: reserved publication reclaimed an owner during commit\n", stderr);
        return 1;
    }
    if (!testChunkGrowth<12>() || !testChunkGrowth<300>()) {
        std::fputs("FAIL: chunk growth or control-thread reclamation across chunks\n", stderr);
        return 1;
    }
    if (!testConcurrentReadersAndContinuousPublication()) {
        std::fputs("FAIL: continuous publication preserves borrowed data and control-thread reclamation\n", stderr);
        return 1;
    }
    std::puts("All RealtimeSnapshot tests passed.");
    return 0;
}

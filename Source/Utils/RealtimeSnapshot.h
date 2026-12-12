#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <utility>

namespace OpenTune {

// Readers borrow the published raw pointer. publish(), collect(), and clear()
// require external writer serialization; the snapshot must outlive every Read.
template<class T>
class RealtimeSnapshot
{
    static_assert(std::atomic<uint64_t>::is_always_lock_free);

public:
    using Owner = std::shared_ptr<const T>;

    class Read
    {
    public:
        Read() noexcept = default;
        ~Read() { release(); }

        Read(const Read&) = delete;
        Read& operator=(const Read&) = delete;

        Read(Read&& other) noexcept
            : value_(std::exchange(other.value_, nullptr)),
              exits_(std::exchange(other.exits_, nullptr))
        {
        }

        Read& operator=(Read&& other) noexcept
        {
            if (this == &other)
                return *this;
            release();
            value_ = std::exchange(other.value_, nullptr);
            exits_ = std::exchange(other.exits_, nullptr);
            return *this;
        }

        const T* get() const noexcept { return value_; }
        const T* operator->() const noexcept { return value_; }
        const T& operator*() const noexcept { return *value_; }
        explicit operator bool() const noexcept { return value_ != nullptr; }

    private:
        friend class RealtimeSnapshot;

        Read(const T* value, std::atomic<uint64_t>* exits) noexcept
            : value_(value), exits_(exits)
        {
        }

        void release() noexcept
        {
            if (exits_ != nullptr)
                exits_->fetch_add(1, std::memory_order_release);
        }

        const T* value_ = nullptr;
        std::atomic<uint64_t>* exits_ = nullptr;
    };

    RealtimeSnapshot() noexcept
    {
        chunks_[0].store(inlineChunk_.data(), std::memory_order_relaxed);
        for (std::size_t i = 1; i < kMaxChunks; ++i)
            chunks_[i].store(nullptr, std::memory_order_relaxed);
    }

    ~RealtimeSnapshot()
    {
        for (std::size_t i = 1; i < chunkCount_; ++i)
            delete[] chunks_[i].load(std::memory_order_relaxed);
    }

    RealtimeSnapshot(const RealtimeSnapshot&) = delete;
    RealtimeSnapshot& operator=(const RealtimeSnapshot&) = delete;

    Read read() const noexcept
    {
        // Claim the generation and register the borrow in a single operation.
        const auto previous = published_.fetch_add(1, std::memory_order_acq_rel);
        const auto index = stateSlot(previous);
        if (index == kEmptySlot)
            return {};
        auto* slot = slotAt(index);
        return Read(slot->value, &slot->exits);
    }

    // A serialized writer owns every slot except the current and retired ones.
    // Reserve before entering a commit that cannot allocate or release owners.
    void ensureFreeSlots(std::size_t required)
    {
        collect();
        const auto occupied = retiredCount_ + (currentIdx_ != kEmptySlot);
        while (totalSlots() - occupied < required)
            allocateNextChunk();
    }

    void publish(Owner owner)
    {
        collect();
        if (owner && findFreeSlot() == kEmptySlot)
            allocateNextChunk();
        publishNoReclaim(std::move(owner));
        collect();
    }

    // Each non-empty publication consumes one slot reserved by ensureFreeSlots().
    void publishNoReclaim(Owner owner) noexcept
    {
        auto next = kEmptySlot;
        if (owner) {
            next = findFreeSlot();
            assert(next != kEmptySlot);
            auto* slot = slotAt(next);
            slot->owner = std::move(owner);
            slot->value = slot->owner.get();
        }

        // The exchange closes admission to the old slot. Its final enter count
        // includes even readers that have not yet loaded the value pointer.
        const auto previous = published_.exchange(makeState(next), std::memory_order_acq_rel);
        currentIdx_ = next;
        const auto index = stateSlot(previous);
        if (index == kEmptySlot)
            return;

        auto& old = *slotAt(index);
        old.expectedEnters = previous & kEnterMask;
        old.retired = true;
        ++retiredCount_;
    }

    // Readers of the current version never delay reclamation of older ones.
    bool collect() noexcept
    {
        for (uint32_t i = 0; retiredCount_ != 0 && i < totalSlots(); ++i) {
            auto& slot = *slotAt(i);
            if (slot.retired && slot.exits.load(std::memory_order_acquire) == slot.expectedEnters) {
                resetSlot(slot);
                --retiredCount_;
            }
        }
        return retiredCount_ == 0;
    }

    void clear() { publish(Owner{}); }

    // All state queries are writer-side.
    const Owner& latestOwner() const noexcept
    {
        return currentIdx_ == kEmptySlot ? emptyOwner_ : slotAt(currentIdx_)->owner;
    }

    std::size_t retiredCount() const noexcept { return retiredCount_; }

    bool hasReaders() const noexcept
    {
        const auto state = published_.load(std::memory_order_acquire);
        if (currentIdx_ != kEmptySlot
            && slotAt(currentIdx_)->exits.load(std::memory_order_acquire) != (state & kEnterMask))
            return true;
        for (uint32_t i = 0; i < totalSlots(); ++i) {
            const auto& slot = *slotAt(i);
            if (slot.retired && slot.exits.load(std::memory_order_acquire) != slot.expectedEnters)
                return true;
        }
        return false;
    }

private:
    struct Slot
    {
        Owner owner;
        const T* value = nullptr;
        std::atomic<uint64_t> exits{0};
        uint64_t expectedEnters = 0;
        bool retired = false;
    };
    static_assert(std::atomic<Slot*>::is_always_lock_free);

    static constexpr unsigned kSlotBits = 20;
    static constexpr unsigned kEnterBits = 64 - kSlotBits;
    static constexpr uint32_t kEmptySlot = (uint32_t{1} << kSlotBits) - 1;
    static constexpr uint64_t kEmptyState = uint64_t{kEmptySlot} << kEnterBits;
    static constexpr uint64_t kEnterMask = (uint64_t{1} << kEnterBits) - 1;
    static constexpr uint32_t kInlineSize = 8;
    static constexpr uint32_t kMaxChunks = 18;

    static uint32_t stateSlot(uint64_t state) noexcept { return static_cast<uint32_t>(state >> kEnterBits); }
    static uint64_t makeState(uint32_t index) noexcept { return uint64_t{index} << kEnterBits; }

    static constexpr unsigned highestBit(uint32_t value) noexcept
    {
        unsigned bit = 0;
        for (unsigned shift = 16; shift != 0; shift >>= 1) {
            if (value >= (uint32_t{1} << shift)) {
                value >>= shift;
                bit += shift;
            }
        }
        return bit;
    }

    uint32_t totalSlots() const noexcept
    {
        return std::min<uint32_t>(kEmptySlot, kInlineSize << (chunkCount_ - 1));
    }

    Slot* slotAt(uint32_t index) const noexcept
    {
        if (index < kInlineSize)
            return &inlineChunk_[index];
        // Heap chunks start at powers of two: 8, 16, 32, ...
        const auto bit = highestBit(index);
        return chunks_[bit - 2].load(std::memory_order_acquire) + (index - (uint32_t{1} << bit));
    }

    // Newly constructed and reclaimed slots have identical zeroed counters.
    static void resetSlot(Slot& slot) noexcept
    {
        slot.owner.reset();
        slot.value = nullptr;
        slot.exits.store(0, std::memory_order_relaxed);
        slot.expectedEnters = 0;
        slot.retired = false;
    }

    uint32_t findFreeSlot() const noexcept
    {
        for (uint32_t i = 0; i < totalSlots(); ++i) {
            const auto& slot = *slotAt(i);
            if (i != currentIdx_ && !slot.owner && !slot.retired)
                return i;
        }
        return kEmptySlot;
    }

    void allocateNextChunk()
    {
        if (chunkCount_ == kMaxChunks)
            throw std::length_error("RealtimeSnapshot: all generation slots are occupied");
        const auto size = kInlineSize << (chunkCount_ - 1);
        chunks_[chunkCount_].store(new Slot[size], std::memory_order_release);
        ++chunkCount_;
    }

    mutable std::array<Slot, kInlineSize> inlineChunk_{};
    std::array<std::atomic<Slot*>, kMaxChunks> chunks_{};
    mutable std::atomic<uint64_t> published_{kEmptyState};
    uint32_t chunkCount_ = 1;
    uint32_t currentIdx_ = kEmptySlot;
    std::size_t retiredCount_ = 0;
    Owner emptyOwner_{};
};

} // namespace OpenTune

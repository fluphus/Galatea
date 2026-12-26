// Single-producer / single-consumer bounded "latest N" queue with drop-oldest.
//
// Contract:
//   * Exactly one producer thread (the WGC FrameArrived callback thread).
//   * Exactly one consumer thread (the compose/GPU thread).
//   * Capacity slots; when the producer is full it drops the OLDEST value and
//     keeps the newest, so latency never accumulates (drop-oldest back
//     pressure, capacity 3 = 1 in flight + 2 queued).
//   * Fixed storage, including one private slot each for producer and consumer.
//
// The spin lock serializes slot ownership and FIFO order. Payload construction,
// move assignment and destruction run on the slot's owner thread outside the
// lock. A dropped WGC frame can close on the producer while the consumer pops.
#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <thread>
#include <utility>

namespace wp {

template <typename T, size_t Capacity>
class LatestQueue {
    static_assert(Capacity >= 2, "LatestQueue needs at least two slots");

public:
    LatestQueue() = default;
    LatestQueue(const LatestQueue&) = delete;
    LatestQueue& operator=(const LatestQueue&) = delete;

    ~LatestQueue() { Clear(); }

    // Producer thread. Moves `value` into the queue, dropping the oldest value
    // when full. Returns true when a value was dropped.
    bool Push(T&& value) {
        entries_[producer_slot_].emplace(std::move(value));
        Lock();
        const bool dropped = count_ == Capacity;
        if (dropped) {
            // On a full ring, tail is the oldest queued slot. The producer
            // takes ownership of that payload as it publishes the new one.
            std::swap(queued_slots_[tail_], producer_slot_);
            head_ = (head_ + 1) % Capacity;
            dropped_.fetch_add(1, std::memory_order_relaxed);
        } else {
            queued_slots_[tail_] = producer_slot_;
            producer_slot_ = free_slots_[--free_count_];
            ++count_;
        }
        tail_ = (tail_ + 1) % Capacity;
        pushed_.fetch_add(1, std::memory_order_relaxed);
        Unlock();
        entries_[producer_slot_].reset();
        return dropped;
    }

    // Consumer thread. Moves the oldest value into `out`.
    bool Pop(T& out) {
        Lock();
        if (count_ == 0) {
            Unlock();
            return false;
        }
        free_slots_[free_count_++] = consumer_slot_;
        consumer_slot_ = queued_slots_[head_];
        head_ = (head_ + 1) % Capacity;
        --count_;
        popped_.fetch_add(1, std::memory_order_relaxed);
        Unlock();

        auto& entry = entries_[consumer_slot_];
        try {
            out = std::move(*entry);
        } catch (...) {
            entry.reset();
            throw;
        }
        entry.reset();
        return true;
    }

    // Number of queued values (thread-safe hint).
    size_t Pending() const {
        Lock();
        const size_t count = count_;
        Unlock();
        return count;
    }

    // Only safe after both producer and consumer have stopped.
    void Clear() {
        std::array<size_t, Capacity> discarded{};
        Lock();
        const size_t count = count_;
        for (size_t i = 0; i < count; ++i) {
            discarded[i] = queued_slots_[(head_ + i) % Capacity];
        }
        head_ = 0;
        tail_ = 0;
        count_ = 0;
        Unlock();

        for (size_t i = 0; i < count; ++i) {
            entries_[discarded[i]].reset();
        }

        Lock();
        for (size_t i = 0; i < count; ++i) {
            free_slots_[free_count_++] = discarded[i];
        }
        Unlock();
    }

    uint64_t pushed() const { return pushed_.load(std::memory_order_relaxed); }
    uint64_t popped() const { return popped_.load(std::memory_order_relaxed); }
    uint64_t dropped() const { return dropped_.load(std::memory_order_relaxed); }

private:
    void Lock() const noexcept {
        int spins = 0;
        while (lock_.test_and_set(std::memory_order_acquire)) {
            // The critical section only transfers slot ownership.
            if (++spins > 64) {
                std::this_thread::yield();
            }
        }
    }
    void Unlock() const noexcept { lock_.clear(std::memory_order_release); }

    mutable std::atomic_flag lock_ = ATOMIC_FLAG_INIT;
    std::array<std::optional<T>, Capacity + 2> entries_{};
    std::array<size_t, Capacity> queued_slots_{};
    std::array<size_t, Capacity> free_slots_ = [] {
        std::array<size_t, Capacity> slots{};
        for (size_t i = 0; i < Capacity; ++i) {
            slots[i] = i;
        }
        return slots;
    }();
    size_t free_count_ = Capacity;
    size_t producer_slot_ = Capacity;
    size_t consumer_slot_ = Capacity + 1;
    size_t head_ = 0;  // index of the oldest entry
    size_t tail_ = 0;  // index where the next push writes
    size_t count_ = 0;
    std::atomic<uint64_t> pushed_{0};
    std::atomic<uint64_t> popped_{0};
    std::atomic<uint64_t> dropped_{0};
};

}  // namespace wp

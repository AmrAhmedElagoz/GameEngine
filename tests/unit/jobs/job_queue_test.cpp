// F6.4: the queues on their own, through the private header. run_test.cpp has the jobs
// that go through them.

#include <doctest/doctest.h>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <memory>
#include <thread>
#include <vector>

#include "JobQueue.h"
#include "ge/base/Bits.h"
#include "ge/os/Thread.h"

using ge::u32;
using ge::u64;
using ge::jobs::Counter;
using ge::jobs::JobOptions;
using ge::jobs::JobStack;
using ge::jobs::Priority;
using ge::jobs::detail::InjectionQueue;
using ge::jobs::detail::JobDeque;
using ge::jobs::detail::JobSlot;
using ge::jobs::detail::ThreadMask;

namespace {

// A slot whose eight words all follow from its number, so that a mixed copy shows.
JobSlot queue_test_slot(u64 number)
{
    u64 words[8];
    for (u64 i = 0; i < 8; ++i) {
        words[i] = number * 8 + i;
    }
    JobSlot slot;
    std::memcpy(&slot, words, sizeof(slot));
    return slot;
}

// The slot's number, or ~0 if its words do not belong together.
u64 queue_test_number(const JobSlot& slot)
{
    u64 words[8];
    std::memcpy(words, &slot, sizeof(slot));
    for (u64 i = 0; i < 8; ++i) {
        if (words[i] != words[0] + i) {
            return ~u64{0};
        }
    }
    return words[0] / 8;
}

struct QueueTestDeque {
    std::vector<u64> words;
    JobDeque deque;

    explicit QueueTestDeque(u32 capacity) : words(ge::usize{capacity} * JobDeque::kWords)
    {
        deque.init(words.data(), capacity);
    }
    [[nodiscard]] bool push(u64 first, u32 count)
    {
        return deque.push(count, [&](u32 i) { return queue_test_slot(first + i); });
    }
};

}  // namespace

TEST_CASE("job slot: counter, options and function share it with the capture")
{
    Counter counter;
    for (const Priority priority : {Priority::high, Priority::normal, Priority::low}) {
        for (const JobStack stack : {JobStack::small, JobStack::large}) {
            JobSlot slot = {};
            slot.tail = JobSlot::make_tail(&counter, {.priority = priority, .stack = stack});
            CHECK(slot.counter() == &counter);
            CHECK(slot.needs_large_stack() == (stack == JobStack::large));
            CHECK((slot.tail & JobSlot::kPriorityMask) == static_cast<std::uintptr_t>(priority));
            slot.tail = JobSlot::make_tail(nullptr, {.priority = priority, .stack = stack}) | JobSlot::kIsDecl;
            CHECK(slot.counter() == nullptr);
        }
    }
}

TEST_CASE("job deque: the owner takes the newest job, a thief the oldest")
{
    QueueTestDeque queue(8);
    JobSlot job;
    CHECK_FALSE(queue.deque.pop(job));
    CHECK(queue.deque.steal(job) == JobDeque::Steal::empty);
    REQUIRE(queue.push(10, 5));
    CHECK(queue.deque.size() == 5);
    REQUIRE(queue.deque.pop(job));
    CHECK(queue_test_number(job) == 14);
    REQUIRE(queue.deque.steal(job) == JobDeque::Steal::taken);
    CHECK(queue_test_number(job) == 10);
    REQUIRE(queue.deque.steal(job) == JobDeque::Steal::taken);
    CHECK(queue_test_number(job) == 11);
    REQUIRE(queue.deque.pop(job));
    CHECK(queue_test_number(job) == 13);
    REQUIRE(queue.deque.pop(job));  // the last one
    CHECK(queue_test_number(job) == 12);
    CHECK_FALSE(queue.deque.pop(job));
    CHECK(queue.deque.steal(job) == JobDeque::Steal::empty);
    CHECK(queue.deque.size() == 0);
}

TEST_CASE("job deque: holds exactly its capacity, also after wrapping around; the peak stays")
{
    QueueTestDeque queue(8);
    JobSlot job;
    CHECK_FALSE(queue.push(0, 9));
    CHECK(queue.deque.size() == 0);
    u64 next = 0;
    u64 oldest = 0;
    for (int round = 0; round < 50; ++round) {
        REQUIRE(queue.push(next, 3));
        next += 3;
        while (queue.deque.size() < 8) {
            REQUIRE(queue.push(next, 1));
            ++next;
        }
        CHECK_FALSE(queue.push(next, 1));
        for (int i = 0; i < 5; ++i) {
            REQUIRE(queue.deque.steal(job) == JobDeque::Steal::taken);
            CHECK(queue_test_number(job) == oldest++);
        }
    }
#if defined(GE_BUILD_SHIPPING)
    CHECK(queue.deque.peak() == 0);
#else
    CHECK(queue.deque.peak() == 8);
#endif
}

namespace {

// An owner that adds and takes, and thieves: every job is taken once, and in one piece.
struct QueueTestRace {
    static constexpr u32 kThieves = 3;
    static constexpr u32 kJobs = 200'000;

    QueueTestDeque queue{16};  // small, so that slots are reused all the time
    std::unique_ptr<std::atomic<ge::u8>[]> taken = std::make_unique<std::atomic<ge::u8>[]>(kJobs);
    // What a job refers to: plain data, written before the push. The deque has to make it
    // visible to the thief, which ThreadSanitizer checks.
    std::unique_ptr<u32[]> data = std::make_unique<u32[]>(kJobs);
    std::atomic<u32> faults{0};
    std::atomic<u32> stolen{0};
    std::atomic<bool> done{false};

    void take(const JobSlot& job)
    {
        const u64 number = queue_test_number(job);
        if (number >= kJobs || taken[number].fetch_add(1, std::memory_order_relaxed) != 0
            || data[number] != number + 1) {
            ++faults;
        }
    }
};

void queue_test_thief(void* user_data)
{
    auto& race = *static_cast<QueueTestRace*>(user_data);
    JobSlot job;
    while (!race.done.load(std::memory_order_acquire)) {
        if (race.queue.deque.steal(job) == JobDeque::Steal::taken) {
            race.take(job);
            ++race.stolen;
        }
    }
}

}  // namespace

TEST_CASE("job deque: an owner and thieves take every job once")
{
    QueueTestRace race;
    ge::os::Thread thieves[QueueTestRace::kThieves];
    for (ge::os::Thread& thief : thieves) {
        REQUIRE(thief.create({.entry = &queue_test_thief, .user_data = &race, .name = "thief"}));
    }
    // The first job is left to the thieves, so that some are stolen even on one CPU.
    race.data[0] = 1;
    REQUIRE(race.queue.push(0, 1));
    while (race.queue.deque.size() != 0) {
        ge::os::this_thread::yield();
    }
    JobSlot job;
    u32 random = 7;
    for (u32 next = 1; next < QueueTestRace::kJobs;) {
        random = random * 1664525 + 1013904223;
        u32 count = 1 + (random >> 16) % 4;
        count = count < QueueTestRace::kJobs - next ? count : QueueTestRace::kJobs - next;
        for (u32 i = next; i < next + count; ++i) {
            race.data[i] = i + 1;
        }
        while (!race.queue.push(next, count)) {
            if (race.queue.deque.pop(job)) {
                race.take(job);
            }
        }
        next += count;
        for (u32 pops = (random >> 20) % 5; pops != 0; --pops) {
            if (race.queue.deque.pop(job)) {
                race.take(job);
            }
        }
    }
    while (race.queue.deque.size() != 0) {
        if (race.queue.deque.pop(job)) {
            race.take(job);
        }
    }
    race.done.store(true, std::memory_order_release);
    for (ge::os::Thread& thief : thieves) {
        thief.join();
    }
    u32 missing = 0;
    for (u32 i = 0; i < QueueTestRace::kJobs; ++i) {
        missing += race.taken[i].load() == 1 ? 0 : 1;
    }
    CHECK(missing == 0);
    CHECK(race.faults == 0);
    CHECK(race.stolen > 0);
}

TEST_CASE("injection queue: first in, first out, up to its capacity, also after wrapping around")
{
    std::vector<JobSlot> slots(8);
    InjectionQueue queue;
    queue.init(slots.data(), 8);
    const auto push = [&](u64 first, u32 count) {
        return queue.push(count, [&](u32 i) { return queue_test_slot(first + i); });
    };
    JobSlot job;
    CHECK(queue.empty());
    CHECK_FALSE(queue.pop(job));
    CHECK_FALSE(push(0, 9));
    CHECK(queue.empty());
    u64 next = 0;
    u64 oldest = 0;
    for (int round = 0; round < 20; ++round) {
        while (push(next, 1)) {
            ++next;
        }
        CHECK(next - oldest == 8);
        for (int i = 0; i < 5; ++i) {
            REQUIRE(queue.pop(job));
            CHECK(queue_test_number(job) == oldest++);
        }
        CHECK_FALSE(queue.empty());
        REQUIRE(push(next, 3));
        next += 3;
    }
    while (queue.pop(job)) {
        CHECK(queue_test_number(job) == oldest++);
    }
    CHECK(oldest == next);
    CHECK(queue.empty());
#if defined(GE_BUILD_SHIPPING)
    CHECK(queue.peak() == 0);
#else
    CHECK(queue.peak() == 8);
#endif
}

TEST_CASE("injection queue: starts anew with other memory, wherever the last run ended")
{
    std::vector<JobSlot> large(64);
    std::vector<JobSlot> small(4);
    InjectionQueue queue;
    queue.init(large.data(), 64);
    JobSlot job;
    for (u64 i = 0; i < 40; ++i) {
        REQUIRE(queue.push(1, [&](u32) { return queue_test_slot(i); }));
        REQUIRE(queue.pop(job));
    }
    queue.init(small.data(), 4);
    CHECK(queue.empty());
    CHECK(queue.peak() == 0);
    REQUIRE(queue.push(1, [&](u32) { return queue_test_slot(77); }));
    REQUIRE(queue.pop(job));
    CHECK(queue_test_number(job) == 77);
}

TEST_CASE("thread mask: one bit per thread, and one caller clears it")
{
    ThreadMask mask;
    for (const u32 thread : {0U, 1U, 63U, 64U, ge::jobs::kMaxWorkers}) {
        CHECK_FALSE(mask.test(thread));
        CHECK_FALSE(mask.clear(thread));
        mask.set(thread);
        CHECK(mask.test(thread));
        CHECK_FALSE(mask.test(thread ^ 2));
        CHECK(mask.clear(thread));
        CHECK_FALSE(mask.clear(thread));
    }
}

TEST_CASE("thread mask: claim clears the lowest bits of a word, never more than asked for")
{
    ThreadMask mask;
    for (const u32 thread : {0U, 2U, 3U, 7U, 63U, 65U}) {
        mask.set(thread);
    }
    const u64 main_thread = ThreadMask::bit(0);
    CHECK(mask.claim(0, 0, main_thread) == 0);
    CHECK(mask.claim(0, 2, main_thread) == (ThreadMask::bit(2) | ThreadMask::bit(3)));
    CHECK(mask.test(7));
    CHECK(mask.claim(0, 100, main_thread) == (ThreadMask::bit(7) | ThreadMask::bit(63)));
    CHECK(mask.claim(0, 1, main_thread) == 0);
    CHECK(mask.test(0));
    CHECK(mask.claim(0, 1, 0) == main_thread);
    CHECK(mask.test(65));  // the other word is as it was
    CHECK(mask.claim(1, 5, 0) == ThreadMask::bit(65));
}

TEST_CASE("thread mask: of two threads that claim at once, each gets what it asked for, and no bit twice")
{
    // Eight bits, and four for each: both want the lowest ones.
    ThreadMask mask;
    std::atomic<u32> round{0};
    std::atomic<u32> finished{0};
    u64 claimed[2] = {};
    constexpr u32 kRounds = 20'000;
    const auto claim_each_round = [&](u32 self) {
        for (u32 i = 1; i <= kRounds; ++i) {
            for (u32 spins = 0; round.load() != i; ++spins) {
                if (spins % 1024 == 1023) {
                    std::this_thread::yield();
                }
            }
            claimed[self] = mask.claim(0, 4, 0);
            ++finished;
        }
    };
    std::thread other(claim_each_round, 1);
    std::thread one(claim_each_round, 0);
    u32 wrong = 0;
    for (u32 i = 1; i <= kRounds; ++i) {
        for (u32 bit = 0; bit < 8; ++bit) {
            mask.set(bit * 9);
        }
        finished = 0;
        round = i;
        while (finished.load() != 2) {
            std::this_thread::yield();
        }
        const bool right = ge::popcount(claimed[0]) == 4 && ge::popcount(claimed[1]) == 4
            && (claimed[0] & claimed[1]) == 0 && mask.words[0].load() == 0;
        wrong += right ? 0 : 1;
    }
    one.join();
    other.join();
    CHECK(wrong == 0);
}

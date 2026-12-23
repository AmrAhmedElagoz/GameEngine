// F5.7: ge/os/Futex.h.

#include <doctest/doctest.h>

#include <atomic>
#include <chrono>
#include <thread>
#include <vector>

#include "ge/os/Futex.h"

#if defined(_WIN32)
#    include <windows.h>
#endif

using ge::u32;
using ge::u64;
using std::chrono::milliseconds;
using std::chrono::steady_clock;

namespace {

constexpr u64 kMillisecond = 1'000'000;

struct WakeCounts {
    u32 after_zero = 0;  // threads awake after futex_wake(value, 0)
    u32 after_wake = 0;  // threads awake after the wake that is tested
};

// kSleepers threads each wait once, without a loop, so that a wake can be counted.
constexpr u32 kSleepers = 4;

template <class Wake>
WakeCounts count_woken(Wake wake)
{
    std::atomic<u32> value{0};
    std::atomic<u32> started{0};
    std::atomic<u32> awake{0};

    std::vector<std::thread> threads;
    threads.reserve(kSleepers);
    for (u32 i = 0; i < kSleepers; ++i) {
        threads.emplace_back([&] {
            started.fetch_add(1);
            ge::os::futex_wait(value, 0);
            awake.fetch_add(1);
        });
    }
    while (started.load() != kSleepers) {
        std::this_thread::yield();
    }
    std::this_thread::sleep_for(milliseconds(50));  // nothing tells when they are asleep

    WakeCounts counts;
    ge::os::futex_wake(value, 0);
    std::this_thread::sleep_for(milliseconds(20));
    counts.after_zero = awake.load();
    wake(value);
    std::this_thread::sleep_for(milliseconds(50));
    counts.after_wake = awake.load();

    value.store(1);
    ge::os::futex_wake_all(value);
    for (std::thread& thread : threads) {
        thread.join();
    }
    return counts;
}

// Wine 6 wakes every thread for any count above 0. Allowed, since a wait may return early.
bool wakes_too_many()
{
#if defined(_WIN32)
    return GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "wine_get_version") != nullptr;
#else
    return false;
#endif
}

// On a busy machine a thread may not be asleep, or not awake again, in time. A right
// result in one of a few tries is enough: a wrong wake count is wrong every time.
template <class Wake>
bool wakes(u32 expected, Wake wake)
{
    for (int attempt = 0; attempt < 10; ++attempt) {
        const WakeCounts counts = count_woken(wake);
        const bool right_count = counts.after_wake == expected
            || (wakes_too_many() && expected > 0 && counts.after_wake > expected);
        if (counts.after_zero == 0 && right_count) {
            return true;
        }
    }
    return false;
}

}  // namespace

TEST_CASE("futex_wait returns at once if the value is not the expected one")
{
    const std::atomic<u32> value{7};
    ge::os::futex_wait(value, 6);
    CHECK(ge::os::futex_wait_for(value, 6, 60'000 * kMillisecond));
}

TEST_CASE("futex_wait_for reports a timeout, never too early")
{
    const std::atomic<u32> value{7};
    const steady_clock::time_point start = steady_clock::now();
    while (ge::os::futex_wait_for(value, 7, 20 * kMillisecond)) {  // an early return is allowed
    }
    CHECK(steady_clock::now() - start >= milliseconds(19));

    // Shorter than a millisecond, and no time at all.
    while (ge::os::futex_wait_for(value, 7, 1)) {
    }
    while (ge::os::futex_wait_for(value, 7, 0)) {
    }
}

TEST_CASE("futex_wait_for accepts the longest time")
{
    std::atomic<u32> value{0};
    std::thread waker([&] {
        std::this_thread::sleep_for(milliseconds(10));
        value.store(1);
        ge::os::futex_wake_all(value);
    });
    while (value.load() == 0) {
        CHECK(ge::os::futex_wait_for(value, 0, ~u64{0}));
    }
    waker.join();
}

TEST_CASE("futex_wake wakes as many threads as asked")
{
    CHECK(wakes(0, [](std::atomic<u32>&) {}));  // and a count of 0 wakes nobody
    CHECK(wakes(1, [](std::atomic<u32>& value) { ge::os::futex_wake(value, 1); }));
    CHECK(wakes(3, [](std::atomic<u32>& value) { ge::os::futex_wake(value, 3); }));
}

TEST_CASE("futex_wake with a huge count, and futex_wake_all, wake every thread")
{
    CHECK(wakes(kSleepers, [](std::atomic<u32>& value) { ge::os::futex_wake(value, 0x7FFF'FFFF); }));
    CHECK(wakes(kSleepers, [](std::atomic<u32>& value) { ge::os::futex_wake(value, 0x8000'0000); }));
    CHECK(wakes(kSleepers, [](std::atomic<u32>& value) { ge::os::futex_wake(value, 0xFFFF'FFFF); }));
    CHECK(wakes(kSleepers, [](std::atomic<u32>& value) { ge::os::futex_wake_all(value); }));
}

TEST_CASE("Two threads hand a value back and forth without losing a wake")
{
    constexpr u32 kRounds = 20'000;
    std::atomic<u32> turn{0};
    const auto play = [&](u32 me) {
        for (u32 i = 0; i < kRounds; ++i) {
            const u32 mine = i * 2 + me;
            for (u32 now = turn.load(std::memory_order_acquire); now != mine;
                 now = turn.load(std::memory_order_acquire)) {
                ge::os::futex_wait(turn, now);
            }
            turn.store(mine + 1, std::memory_order_release);
            ge::os::futex_wake(turn, 1);
        }
    };
    std::thread other(play, 1);
    play(0);
    other.join();
    CHECK(turn.load() == kRounds * 2);
}

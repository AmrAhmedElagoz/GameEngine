// Smoke tests for the vendored single-file libraries (F0.1, D1).
// They prove each library compiles with the engine's flags and behaves, not
// the libraries' full feature sets.

#include <doctest/doctest.h>

#include <ankerl/unordered_dense.h>
#include <nanobench.h>  // declarations only: compiles under the engine flags (D16)
#include <rapidhash.h>

#include <cstddef>
#include <cstdint>
#include <cstring>

TEST_CASE("doctest runs and reports checks")
{
    CHECK(1 + 1 == 2);
}

TEST_CASE("unordered_dense: insert, find, erase")
{
    ankerl::unordered_dense::map<std::uint32_t, std::uint32_t> map;
    for (std::uint32_t i = 0; i < 1000; ++i) {
        map[i] = i * 3u;
    }
    CHECK(map.size() == 1000u);
    REQUIRE(map.find(500u) != map.end());
    CHECK(map.find(500u)->second == 1500u);
    CHECK(map.find(5000u) == map.end());
    CHECK(map.erase(500u) == 1u);
    CHECK(map.size() == 999u);
}

TEST_CASE("rapidhash: deterministic and input-sensitive")
{
    const char a[] = "game engine";
    const char b[] = "game enginf";
    const std::uint64_t ha1 = rapidhash(a, std::strlen(a));
    const std::uint64_t ha2 = rapidhash(a, std::strlen(a));
    const std::uint64_t hb = rapidhash(b, std::strlen(b));
    CHECK(ha1 == ha2);
    CHECK(ha1 != hb);
    // Fixed test vectors against the pinned version come with ge::hash (F3.5).
}

#if defined(GE_TEST_HAS_FCONTEXT)
// Boost.Context fcontext, System V x86-64 (D11 Linux fallback). Declarations
// match the vendored assembly: jump returns {context, data} in rax:rdx.
extern "C" {
using fcontext_t = void*;
struct transfer_t {
    fcontext_t fctx;
    void* data;
};
transfer_t jump_fcontext(fcontext_t to, void* data);
fcontext_t make_fcontext(void* stack_top, std::size_t size, void (*entry)(transfer_t));
}

namespace {
void fiber_entry(transfer_t t)
{
    auto* counter = static_cast<int*>(t.data);
    for (;;) {
        ++*counter;
        t = jump_fcontext(t.fctx, counter);  // back to the caller, then resumed
    }
}
}  // namespace

TEST_CASE("fcontext: switch into a fiber and back, repeatedly")
{
    alignas(64) static unsigned char stack[64 * 1024];
    fcontext_t fiber = make_fcontext(stack + sizeof(stack), sizeof(stack), &fiber_entry);
    int counter = 0;
    for (int i = 1; i <= 3; ++i) {
        const transfer_t back = jump_fcontext(fiber, &counter);
        fiber = back.fctx;
        CHECK(counter == i);
    }
}
#endif

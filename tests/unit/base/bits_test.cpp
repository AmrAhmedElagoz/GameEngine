// F1.1: bit utilities, at compile time and at run time (the run-time path uses
// the compiler builtins; on MSVC the constant-evaluated path differs).

#include <doctest/doctest.h>

#include <limits>

#include "ge/base/Bits.h"

using ge::u16;
using ge::u32;
using ge::u64;
using ge::u8;

// Compile time.
static_assert(ge::countr_zero(u32{0}) == 32 && ge::countr_zero(u8{0}) == 8);
static_assert(ge::countr_zero(u64{0x100}) == 8 && ge::countr_zero(u64{1} << 63) == 63);
static_assert(ge::countl_zero(u32{0}) == 32 && ge::countl_zero(u16{1}) == 15);
static_assert(ge::countl_zero(u8{0x80}) == 0 && ge::countl_zero(u64{1}) == 63);
static_assert(ge::popcount(u64{0}) == 0 && ge::popcount(~u64{0}) == 64 && ge::popcount(u8{0xA5}) == 4);
static_assert(ge::has_single_bit(u32{64}) && !ge::has_single_bit(u32{0}) && !ge::has_single_bit(u32{96}));
static_assert(ge::bit_width(u32{0}) == 0 && ge::bit_width(u32{5}) == 3 && ge::bit_width(~u64{0}) == 64);
static_assert(ge::bit_ceil(u32{0}) == 1 && ge::bit_ceil(u32{5}) == 8 && ge::bit_ceil(u32{64}) == 64);
static_assert(ge::bit_ceil(u8{100}) == 128);
static_assert(ge::bit_floor(u32{0}) == 0 && ge::bit_floor(u32{5}) == 4 && ge::bit_floor(~u64{0}) == u64{1} << 63);
static_assert(ge::rotl(u8{0x81}, 1) == 0x03 && ge::rotr(u8{0x81}, 1) == 0xC0);
static_assert(ge::rotl(u32{0x80000001u}, 4) == 0x00000018u && ge::rotl(u32{7}, 0) == 7 && ge::rotl(u32{7}, 32) == 7);
static_assert(ge::align_up(u64{13}, u64{8}) == 16 && ge::align_up(u64{16}, u64{8}) == 16);
static_assert(ge::align_down(u64{13}, u64{8}) == 8 && ge::is_aligned(u64{64}, u64{16}));
static_assert(!ge::is_aligned(u64{65}, u64{16}));

namespace {
// Values the optimizer cannot fold, so the builtins run.
template <class T>
T opaque(T value)
{
    volatile T v = value;
    return v;
}
}  // namespace

TEST_CASE("bit counting at run time matches compile time")
{
    for (int bit = 0; bit < 64; ++bit) {
        const u64 one = opaque(u64{1} << bit);
        CHECK(ge::countr_zero(one) == bit);
        CHECK(ge::countl_zero(one) == 63 - bit);
        CHECK(ge::popcount(one) == 1);
        CHECK(ge::has_single_bit(one));
        CHECK(ge::bit_width(one) == bit + 1);
        CHECK(ge::bit_floor(one | (one >> 1)) == one);
    }
    CHECK(ge::countr_zero(opaque(u32{0})) == 32);
    CHECK(ge::countl_zero(opaque(u64{0})) == 64);
    CHECK(ge::countl_zero(opaque(u8{1})) == 7);
    CHECK(ge::countl_zero(opaque(u16{0x0100})) == 7);
    CHECK(ge::popcount(opaque(u32{0xF0F0F0F0u})) == 16);
    CHECK(ge::bit_ceil(opaque(u64{1000})) == 1024);
    CHECK(ge::rotr(opaque(u64{1}), 1) == u64{1} << 63);
}

TEST_CASE("pointer alignment")
{
    alignas(64) unsigned char buffer[256] = {};
    unsigned char* p = buffer + 3;
    CHECK(ge::align_up(p, 16) == buffer + 16);
    CHECK(ge::align_down(p, 16) == buffer);
    CHECK(ge::is_aligned(buffer + 32, 32));
    CHECK_FALSE(ge::is_aligned(p, 2));
}

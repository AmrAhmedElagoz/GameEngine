// F3.5: ge::hash and ge::hash_combine (D6).
//
// The byte vectors below were computed with the reference rapidhash V3 header
// (third_party/rapidhash, the commit in deps.lock) called directly, seed 0, on
// the bytes data[i] = i * 31 + 7: one length per branch of rapidhash, from the
// empty input past its 112-byte loop. The integer and combine vectors were
// computed from their formulas (Hash.h) by a separate program. CI runs this on Linux and Windows (Clang,
// clang-cl, MSVC, GCC), so a value that differs on one OS or compiler, or after a
// rapidhash update, fails here before it reaches cooked data. Never edit a value
// to make the test pass: a changed value is a format change (D6).

#include <doctest/doctest.h>

#include <algorithm>

#include "ge/base/Bits.h"
#include "ge/base/Hash.h"

using ge::u64;
using ge::usize;

namespace {

struct BytesVector {
    usize size;
    u64 hash;
};

constexpr BytesVector kBytes[] = {
    {0, 0x0338dc4be2cecdaeull},   {1, 0x5c2caf7d68f06d3eull},    {2, 0xae51663c7995f8f8ull},
    {3, 0x3bd769fd1eeff68bull},   {4, 0x94c4e44cba1be502ull},    {5, 0x20b60f776813eba8ull},
    {7, 0x3402f3bff7d5ef0full},   {8, 0xefd148285045d1f3ull},    {9, 0x2f8407ca55d0192dull},
    {15, 0x94192c8d95e7a5a5ull},  {16, 0x0811971e7cf397baull},   {17, 0x6d84939d31572677ull},
    {31, 0x8371afa501b0cd07ull},  {32, 0xba48299a836e97daull},   {33, 0xaf3a3a115f66dba3ull},
    {48, 0xb647c688e65ab5d9ull},  {49, 0xeb24b4c29d6da81eull},   {64, 0xecac72effb517b5dull},
    {65, 0x45f05f1baab30c17ull},  {80, 0x533c9fc90f0516dcull},   {81, 0x0f7545b5c1c5b9c6ull},
    {96, 0xe2fc8588a9bfb097ull},  {97, 0xc343800740e6176bull},   {112, 0x7fe548224c71702aull},
    {113, 0xdd9a928d4d5f38beull}, {128, 0xf0339dece659fbb5ull},  {200, 0x109243db406cd749ull},
    {224, 0xb58fdb872bdb4e42ull}, {225, 0x5e32d5a5f2c4ba73ull},  {240, 0x3157f1e0a4a2a1d0ull},
    {500, 0x7160c57b167f4db0ull}, {1000, 0xa43ecd1f34504ec6ull}, {1024, 0x87c79f2b00c6eed9ull},
};

struct IntegerVector {
    u64 value;
    u64 hash;
};

constexpr IntegerVector kIntegers[] = {
    {0x0000000000000000ull, 0x0000000000000000ull}, {0x0000000000000001ull, 0x8bb84b93962eacc9ull},
    {0x0000000000000002ull, 0x177097272c5d5993ull}, {0x00000000000000ffull, 0x2c934802987e1cbcull},
    {0x00000000ffffffffull, 0x0a766135e26918a4ull}, {0x123456789abcdef0ull, 0x6c243cf865f0f7ceull},
    {0xffffffffffffffffull, 0xffffffffffffffffull}, {0x8000000000000000ull, 0xc5dc25c9cb175664ull},
};

struct CombineVector {
    u64 a;
    u64 b;
    u64 hash;
};

constexpr CombineVector kCombines[] = {
    {0x0000000000000000ull, 0x0000000000000000ull, 0xca813bf4c7abf0a9ull},
    {0x0000000000000001ull, 0x0000000000000002ull, 0xb84cebf106fdbf28ull},
    {0x0000000000000002ull, 0x0000000000000001ull, 0xa4c432ae41a4135dull},
    {0x123456789abcdef0ull, 0xffffffffffffffffull, 0x01d05f3b08331b5eull},
};

struct Data {
    unsigned char bytes[1024];
    Data() noexcept
    {
        for (usize i = 0; i < sizeof(bytes); ++i) {
            bytes[i] = static_cast<unsigned char>(i * 31 + 7);
        }
    }
};

// The integer and combine paths are constexpr: the vectors hold at compile time too.
static_assert(ge::hash(u64{0x123456789abcdef0ull}) == 0x6c243cf865f0f7ceull);
static_assert(ge::hash_combine(1, 2) == 0xb84cebf106fdbf28ull);

enum class Small : unsigned char { a = 2 };
enum Plain : int { minus_one = -1 };

}  // namespace

TEST_CASE("hash: fixed vectors for bytes, one per rapidhash branch")
{
    const Data data;
    for (const BytesVector& v : kBytes) {
        CAPTURE(v.size);
        CHECK(ge::hash(data.bytes, v.size) == v.hash);
    }
    CHECK(ge::hash(nullptr, 0) == kBytes[0].hash);
}

TEST_CASE("hash: the inline path is rapidhash, for every length up to 112 and any alignment")
{
    const Data data;
    for (usize offset = 0; offset < 8; ++offset) {
        for (usize size = 0; size <= 113; ++size) {
            CAPTURE(offset);
            CAPTURE(size);
            CHECK(ge::hash(data.bytes + offset, size) == ge::detail::hash_long(data.bytes + offset, size));
        }
    }
}

TEST_CASE("hash: integers hash as their value, whatever their type")
{
    for (const IntegerVector& v : kIntegers) {
        CAPTURE(v.value);
        CHECK(ge::hash(v.value) == v.hash);
    }
    CHECK(ge::hash(int{2}) == ge::hash(u64{2}));
    CHECK(ge::hash(static_cast<unsigned char>(0xff)) == ge::hash(u64{0xff}));
    CHECK(ge::hash(-1) == ge::hash(~u64{0}));  // a signed value widens with its sign
    CHECK(ge::hash(true) == ge::hash(u64{1}));
    CHECK(ge::hash(Small::a) == ge::hash(u64{2}));
    CHECK(ge::hash(minus_one) == ge::hash(~u64{0}));
}

TEST_CASE("hash: every input bit of an integer flips about half the output bits")
{
    // The hash map (F3.3) uses the hash's bits directly, high ones and low ones,
    // so the one-multiply integer hash must avalanche: over 1000 random values,
    // flipping any single input bit flips 32 output bits on average, and no
    // output bit flips much more or less often than half the time.
    u64 x = 0x9e3779b97f4a7c15ull;
    constexpr int kSamples = 1000;
    int output_flips[64] = {};
    for (int bit = 0; bit < 64; ++bit) {
        long total = 0;
        for (int i = 0; i < kSamples; ++i) {
            x = x * 6364136223846793005ull + 1442695040888963407ull;
            const u64 diff = ge::hash(x) ^ ge::hash(x ^ (u64{1} << bit));
            total += ge::popcount(diff);
            for (int out = 0; out < 64; ++out) {
                output_flips[out] += static_cast<int>((diff >> out) & 1);
            }
        }
        CAPTURE(bit);
        const double average = static_cast<double>(total) / kSamples;
        CHECK(average > 28.0);
        CHECK(average < 36.0);
    }
    for (int out = 0; out < 64; ++out) {
        CAPTURE(out);
        const double rate = static_cast<double>(output_flips[out]) / (64.0 * kSamples);
        CHECK(rate > 0.40);
        CHECK(rate < 0.60);
    }
}

TEST_CASE("hash_combine: fixed vectors; the order matters")
{
    for (const CombineVector& v : kCombines) {
        CHECK(ge::hash_combine(v.a, v.b) == v.hash);
    }
    CHECK(ge::hash_combine(1, 2) != ge::hash_combine(2, 1));
}

TEST_CASE("hash: pointers hash their address; distinct inputs give distinct hashes")
{
    int a = 0;
    int b = 0;
    CHECK(ge::hash(&a) == ge::hash(reinterpret_cast<usize>(&a)));
    CHECK(ge::hash(&a) != ge::hash(&b));

    // No collision among the integers 0 to 9999 and the first 1, 2 and 3 bytes of data.
    const Data data;
    u64 seen[10000 + 3];
    usize count = 0;
    for (u64 i = 0; i < 10000; ++i) {
        seen[count++] = ge::hash(i);
    }
    for (usize n = 1; n <= 3; ++n) {
        seen[count++] = ge::hash(data.bytes, n);
    }
    std::sort(seen, seen + count);
    CHECK(std::adjacent_find(seen, seen + count) == seen + count);
}

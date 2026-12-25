#pragma once

// ge::hash (F3.5, D6): the engine's one hash function, rapidhash V3 at the
// commit pinned in third_party/deps.lock, with a fixed seed. The values are
// the same on every OS, compiler and run: cooked data and save files may store
// them, and the fixed test vectors in tests/unit/base/hash_test.cpp, run on
// every OS in CI, keep it that way.
//
//   const ge::u64 h = ge::hash(bytes.data(), bytes.size());     // any bytes
//   const ge::u64 k = ge::hash(entity_id);                       // an integer, enum or pointer
//   ge::u64 key = ge::hash(mesh_id);
//   key = ge::hash_combine(key, ge::hash(material_id));          // several values, in order
//
// - Bytes: rapidhash(data, size) with seed kHashSeed (0, upstream's default, so
//   tools can reproduce a value with the reference implementation). Up to 112
//   bytes inline: rapidhash's paths without a loop, written out here (names,
//   paths and small keys: the hash map's common case, where a call cost up to
//   50 %); longer inputs out of line in src/hash/Hash.cpp, the only file that
//   includes rapidhash.h (D19).
// - Integers, enums and bool: the value as a u64, mixed by one 64x64->128-bit
//   multiply with rapidhash's second secret (rapid_mix): hash(int{5}) ==
//   hash(u64{5}), and an enum hashes like its underlying value. Like any single
//   multiply by a constant (unordered_dense's integer hash too), hash(0) == 0,
//   hash(~0) == ~0 and powers of two hash to rotations of the constant: fine for
//   tables, which the avalanche test checks; never a secret.
//   Not rapidhash of the 8 bytes, which takes two multiplies: the hash map's
//   budget (plan 2.1, 3 % over its backend) leaves no room for 25 % more per key
//   (2026-12-25). Inline and constexpr.
// - Pointers hash their address: fine inside one run, never stored. A char
//   pointer does not compile (it would hash the address, not the text).
// - hash_combine(a, b) mixes two hashes, in order: hash_combine(a, b) !=
//   hash_combine(b, a). constexpr.
// - Floating-point values have no overload: -0.0 and 0.0 compare equal but
//   differ in bits, and NaN is not equal to itself. Hash a normalized integer
//   form instead (a quantized position, an id).
// - Fast, not secret: a fixed seed lets anyone build colliding keys. Phase 5
//   revisits it for servers that hash keys sent by players (D6).

#include <cstring>
#include <type_traits>

#include "ge/base/Compiler.h"
#include "ge/base/Types.h"
#include "ge/base/api.h"

#if GE_COMPILER_MSVC && !defined(__SIZEOF_INT128__)
// Declared here rather than through <intrin.h>, which D19 keeps out of core headers.
extern "C" unsigned __int64 _umul128(unsigned __int64 a, unsigned __int64 b, unsigned __int64* high);
#    pragma intrinsic(_umul128)
#endif

namespace ge {

// The seed of every engine hash (D6). Changing it changes every stored hash.
inline constexpr u64 kHashSeed = 0;

namespace detail {

// rapidhash(data, size) with kHashSeed, out of line; used for size > 112.
[[nodiscard]] GE_BASE_API u64 hash_long(const void* data, usize size) noexcept;

// rapidhash V3's secret (rapid_secret), the entries the short paths use.
inline constexpr u64 kHashSecret0 = 0x2d358dccaa6c78a5ull;
inline constexpr u64 kHashSecret1 = 0x8bb84b93962eacc9ull;
inline constexpr u64 kHashSecret2 = 0x4b33a62ed433d4a3ull;
inline constexpr u64 kHashSecret7 = 0xaaaaaaaaaaaaaaaaull;

// The 128-bit product of a and b: returns the low half, stores the high half.
[[nodiscard]] GE_FORCEINLINE constexpr u64 mul128(u64 a, u64 b, u64& high) noexcept
{
#if defined(__SIZEOF_INT128__)
    const __uint128_t product = static_cast<__uint128_t>(a) * b;
    high = static_cast<u64>(product >> 64);
    return static_cast<u64>(product);
#else
    if (!std::is_constant_evaluated()) {
        return _umul128(a, b, &high);
    }
    const u64 a_lo = a & 0xffffffffu;
    const u64 a_hi = a >> 32;
    const u64 b_lo = b & 0xffffffffu;
    const u64 b_hi = b >> 32;
    const u64 lo_lo = a_lo * b_lo;
    const u64 hi_lo = a_hi * b_lo;
    const u64 lo_hi = a_lo * b_hi;
    const u64 cross = (lo_lo >> 32) + (hi_lo & 0xffffffffu) + lo_hi;
    high = a_hi * b_hi + (hi_lo >> 32) + (cross >> 32);
    return (cross << 32) | (lo_lo & 0xffffffffu);
#endif
}

// rapid_mix: the two halves of a * b, xor-ed.
[[nodiscard]] GE_FORCEINLINE constexpr u64 hash_mix(u64 a, u64 b) noexcept
{
    u64 high = 0;
    const u64 low = mul128(a, b, high);
    return low ^ high;
}

// rapidhash_internal's seed after its first step, with kHashSeed.
inline constexpr u64 kHashSeedMixed = kHashSeed ^ hash_mix(kHashSeed ^ kHashSecret2, kHashSecret1);

[[nodiscard]] GE_FORCEINLINE u64 read64(const unsigned char* p) noexcept
{
    u64 value;
    std::memcpy(&value, p, sizeof(value));
    return value;
}
[[nodiscard]] GE_FORCEINLINE u64 read32(const unsigned char* p) noexcept
{
    u32 value;
    std::memcpy(&value, p, sizeof(value));
    return value;
}

// rapidhash_internal's last step, for len <= 112.
[[nodiscard]] GE_FORCEINLINE u64 hash_finish(u64 a, u64 b, u64 seed, usize len) noexcept
{
    u64 high = 0;
    const u64 low = mul128(a ^ kHashSecret1, b ^ seed, high);
    return hash_mix(low ^ kHashSecret7, high ^ kHashSecret1 ^ len);
}

// rapidhash_internal for len <= 16 (x86-64 is little endian, as rapidhash's
// reads assume there). The tests compare it with the reference for every length
// and several alignments.
[[nodiscard]] GE_FORCEINLINE u64 hash_short(const unsigned char* p, usize len) noexcept
{
    u64 seed = kHashSeedMixed;
    u64 a = 0;
    u64 b = 0;
    if (len >= 4) {
        seed ^= len;
        if (len >= 8) {
            a = read64(p);
            b = read64(p + len - 8);
        } else {
            a = read32(p);
            b = read32(p + len - 4);
        }
    } else if (len > 0) {
        a = (u64{p[0]} << 45) | p[len - 1];
        b = p[len >> 1];
    }
    return hash_finish(a, b, seed, len);
}

// rapidhash_internal for 16 < len <= 112: a chain of up to six mixes, no loop.
// Its own function, so the short path above stays small where both are inlined.
[[nodiscard]] inline u64 hash_medium(const unsigned char* p, usize len) noexcept
{
    u64 seed = hash_mix(read64(p) ^ kHashSecret2, read64(p + 8) ^ kHashSeedMixed);
    if (len > 32) {
        seed = hash_mix(read64(p + 16) ^ kHashSecret2, read64(p + 24) ^ seed);
        if (len > 48) {
            seed = hash_mix(read64(p + 32) ^ kHashSecret1, read64(p + 40) ^ seed);
            if (len > 64) {
                seed = hash_mix(read64(p + 48) ^ kHashSecret1, read64(p + 56) ^ seed);
                if (len > 80) {
                    seed = hash_mix(read64(p + 64) ^ kHashSecret2, read64(p + 72) ^ seed);
                    if (len > 96) {
                        seed = hash_mix(read64(p + 80) ^ kHashSecret1, read64(p + 88) ^ seed);
                    }
                }
            }
        }
    }
    return hash_finish(read64(p + len - 16) ^ len, read64(p + len - 8), seed, len);
}

// The integer hash: one multiply.
[[nodiscard]] GE_FORCEINLINE constexpr u64 hash_u64(u64 value) noexcept
{
    return hash_mix(value, kHashSecret1);
}

}  // namespace detail

// rapidhash(data, size) with kHashSeed. data may be null when size is 0.
[[nodiscard]] GE_FORCEINLINE u64 hash(const void* data, usize size) noexcept
{
    const auto* bytes = static_cast<const unsigned char*>(data);
    if (GE_LIKELY(size <= 16)) {
        return detail::hash_short(bytes, size);
    }
    if (size <= 112) {
        return detail::hash_medium(bytes, size);
    }
    return detail::hash_long(data, size);
}

// An integer, enum or bool: its value as a u64, mixed.
template <class T>
    requires std::is_integral_v<T> || std::is_enum_v<T>
[[nodiscard]] GE_FORCEINLINE constexpr u64 hash(T value) noexcept
{
    if constexpr (std::is_enum_v<T>) {
        return detail::hash_u64(static_cast<u64>(static_cast<std::underlying_type_t<T>>(value)));
    } else {
        return detail::hash_u64(static_cast<u64>(value));
    }
}

// A pointer's address. Valid within one run only: never store it.
template <class T>
[[nodiscard]] GE_FORCEINLINE u64 hash(T* pointer) noexcept
{
    using Pointee = std::remove_cv_t<T>;
    static_assert(!std::is_same_v<Pointee, char> && !std::is_same_v<Pointee, char8_t>,
                  "ge::hash of a char pointer would hash its address: use hash(text, length) for the characters");
    return detail::hash_u64(reinterpret_cast<usize>(pointer));
}

// Two hashes mixed into one; the order matters.
[[nodiscard]] GE_FORCEINLINE constexpr u64 hash_combine(u64 a, u64 b) noexcept
{
    return detail::hash_mix(a ^ detail::kHashSecret0, b ^ detail::kHashSecret1);
}

}  // namespace ge

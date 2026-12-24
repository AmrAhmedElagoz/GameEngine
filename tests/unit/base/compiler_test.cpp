// F1.1: compiler and CPU detection, attribute macros, types and NonCopyable.

#include <doctest/doctest.h>

#include <type_traits>

#include "ge/base/Compiler.h"
#include "ge/base/NonCopyable.h"
#include "ge/base/Types.h"

// Exactly one compiler; clang-cl counts as Clang.
static_assert(GE_COMPILER_CLANG + GE_COMPILER_GCC + GE_COMPILER_MSVC == 1);
static_assert(!GE_COMPILER_CLANG_CL || GE_COMPILER_CLANG);
static_assert(GE_ARCH_X64 == 1);
static_assert(GE_CACHE_LINE == 64);
static_assert(GE_FALSE_SHARING_SIZE == 128 && GE_FALSE_SHARING_SIZE % GE_CACHE_LINE == 0);

// Types.
static_assert(sizeof(ge::u8) == 1 && sizeof(ge::u16) == 2 && sizeof(ge::u32) == 4 && sizeof(ge::u64) == 8);
static_assert(sizeof(ge::i8) == 1 && sizeof(ge::i16) == 2 && sizeof(ge::i32) == 4 && sizeof(ge::i64) == 8);
static_assert(std::is_unsigned_v<ge::u64> && std::is_signed_v<ge::i64>);
static_assert(std::is_same_v<ge::usize, decltype(sizeof(int))>);
static_assert(std::is_floating_point_v<ge::f32> && sizeof(ge::f32) == 4 && sizeof(ge::f64) == 8);

// D7: an empty member takes no space on every compiler, the MSVC ABI included.
namespace {
struct EmptyPolicy {};
struct WithEmptyMember {
    GE_NO_UNIQUE_ADDRESS EmptyPolicy policy;
    void* data;
};
}  // namespace
static_assert(sizeof(WithEmptyMember) == sizeof(void*));

// Cache-line alignment.
namespace {
struct alignas(GE_CACHE_LINE) PerThreadCounter {
    ge::u64 value;
};
}  // namespace
static_assert(alignof(PerThreadCounter) == 64 && sizeof(PerThreadCounter) == 64);

// False-sharing separation: one line pair per writer.
namespace {
struct alignas(GE_FALSE_SHARING_SIZE) PerThreadSlot {
    ge::u64 value;
};
}  // namespace
static_assert(alignof(PerThreadSlot) == 128 && sizeof(PerThreadSlot) == 128);

// NonCopyable: movable, not copyable, no size. NonMovable: neither.
namespace {
struct Handle : ge::NonCopyable {
    int id = 0;
};
struct Pinned : ge::NonMovable {
    int id = 0;
};
}  // namespace
static_assert(!std::is_copy_constructible_v<Handle> && !std::is_copy_assignable_v<Handle>);
static_assert(std::is_nothrow_move_constructible_v<Handle> && std::is_nothrow_move_assignable_v<Handle>);
static_assert(!std::is_copy_constructible_v<Pinned> && !std::is_move_constructible_v<Pinned>);
static_assert(!std::is_move_assignable_v<Pinned>);
static_assert(sizeof(Handle) == sizeof(int) && sizeof(Pinned) == sizeof(int));

namespace {
GE_NOINLINE int not_inlined(int x)
{
    return x * 3;
}
GE_FORCEINLINE int inlined(int x)
{
    return x + 1;
}
}  // namespace

TEST_CASE("optimizer hints keep their meaning")
{
    int values[4] = {1, 2, 3, 4};
    int* GE_RESTRICT p = values;
    int hits = 0;
    for (int v : values) {
        if (GE_LIKELY(v > 0)) {
            ++hits;
        }
        if (GE_UNLIKELY(v > 3)) {
            ++hits;
        }
    }
    CHECK(hits == 5);
    GE_ASSUME(p != nullptr);
    CHECK(p[3] == 4);
    CHECK(not_inlined(inlined(2)) == 9);
}

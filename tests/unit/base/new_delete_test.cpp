// Global operator new/delete replacement (F0.3; D13, D20, R16): every form goes
// to the engine heap in ge_base, in the static and the shared build. Not in
// sanitizer builds (GE_REPLACE_NEW_DELETE off), where the standard operator new
// must stay.

#include <doctest/doctest.h>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <new>
#include <string>
#include <vector>

#include "ge/base/detail/global_heap.h"

#if GE_REPLACE_NEW_DELETE

namespace {

struct alignas(64) Aligned64 {
    unsigned char bytes[64];
};

bool aligned_to(const void* ptr, std::size_t alignment)
{
    return reinterpret_cast<std::uintptr_t>(ptr) % alignment == 0;
}

}  // namespace

TEST_CASE("every operator new form allocates from the engine heap")
{
    int* single = new int(7);
    CHECK(ge::detail::heap_owns(single));
    delete single;  // sized delete with Clang/GCC

    int* array = new int[100];
    CHECK(ge::detail::heap_owns(array));
    delete[] array;

    int* nothrow_single = new (std::nothrow) int(1);
    REQUIRE(nothrow_single != nullptr);
    CHECK(ge::detail::heap_owns(nothrow_single));
    delete nothrow_single;

    auto* over_aligned = new Aligned64;
    CHECK(aligned_to(over_aligned, 64));
    CHECK(ge::detail::heap_owns(over_aligned));
    delete over_aligned;

    auto* over_aligned_array = new Aligned64[3];
    CHECK(aligned_to(over_aligned_array, 64));
    CHECK(ge::detail::heap_owns(over_aligned_array));
    delete[] over_aligned_array;

    auto* nothrow_aligned = new (std::nothrow) Aligned64;
    REQUIRE(nothrow_aligned != nullptr);
    CHECK(aligned_to(nothrow_aligned, 64));
    CHECK(ge::detail::heap_owns(nothrow_aligned));
    delete nothrow_aligned;

    void* raw = ::operator new(0);  // size 0 still gives a unique pointer
    CHECK(raw != nullptr);
    CHECK(ge::detail::heap_owns(raw));
    ::operator delete(raw);
}

TEST_CASE("standard containers allocate from the engine heap")
{
    std::vector<int> values(1000, 3);
    CHECK(ge::detail::heap_owns(values.data()));

    auto shared = std::make_shared<std::string>(200, 'x');
    CHECK(ge::detail::heap_owns(shared->data()));
}

TEST_CASE("memory allocated inside the standard library comes from the engine heap")
{
    // lexically_normal() is compiled into libstdc++ (libstdc++.so in the shared
    // build): its result is allocated by library code, which reaches our
    // operator new only if the replacement has default visibility (R16).
    const std::filesystem::path messy(
        "some/long/directory/name/../to/defeat/the/small/string/buffer/./file.txt");
    const std::filesystem::path clean = messy.lexically_normal();
    CHECK(clean.native().size() > 32);
    CHECK(ge::detail::heap_owns(clean.native().data()));
}

TEST_CASE("heap_owns rejects memory outside the engine heap")
{
    int on_stack = 0;
    CHECK_FALSE(ge::detail::heap_owns(&on_stack));
}

#else

TEST_CASE("sanitizer build: operator new is not replaced")
{
    // Nothing to check: ge_new_delete is not built (D20).
}

#endif

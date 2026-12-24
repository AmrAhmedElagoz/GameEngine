// Global operator new/delete replacement (F0.3; D13, D20, R16): every form goes
// to the engine heap in ge_base, in the static and the shared build. Not in
// sanitizer builds (GE_REPLACE_NEW_DELETE off), where the standard operator new
// must stay.
//
// Counting (F2.3): in Debug and Development (GE_MEMORY_DETAIL) each block carries a
// header with its tag (the active tag scope's) and size, so it is counted per tag
// and the delete takes it from that tag; Profile and Shipping count every block
// under MemoryTag::unknown by its usable size. Totals are compared before and after,
// for tags the rest of this program does not allocate under.

#include <doctest/doctest.h>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <new>
#include <string>
#include <thread>
#include <vector>

#include "ge/base/MemoryTag.h"
#include "ge/base/ThreadHooks.h"
#include "ge/base/detail/GlobalHeap.h"
#include "ge/test/DeathTest.h"

#if GE_REPLACE_NEW_DELETE

namespace {

struct alignas(64) Aligned64 {
    unsigned char bytes[64];
};

bool aligned_to(const void* ptr, std::size_t alignment)
{
    return reinterpret_cast<std::uintptr_t>(ptr) % alignment == 0;
}

struct alignas(4096) Aligned4096 {
    unsigned char bytes[4096];
};

// Runs body on a new engine thread, which has a context (tag scopes need one).
template <class Body>
void on_engine_thread(Body body)
{
    std::thread thread([&] {
        ge::on_thread_start("new");
        body();
        ge::on_thread_exit();
    });
    thread.join();
}

ge::MemoryTagStats stats(ge::MemoryTag tag)
{
    return ge::memory_tag_stats(tag);
}

// The compiler may remove a new/delete pair whose pointer goes nowhere (C++14
// allocation elision), and then the replacement is never called. Storing the
// pointer here keeps every allocation real.
void* volatile g_escape = nullptr;

template <class T>
T* escape(T* ptr)
{
    g_escape = ptr;
    return ptr;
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
    const std::filesystem::path messy("some/long/directory/name/../to/defeat/the/small/string/buffer/./file.txt");
    const std::filesystem::path clean = messy.lexically_normal();
    CHECK(clean.native().size() > 32);
    CHECK(ge::detail::heap_owns(clean.native().data()));
}

TEST_CASE("heap_owns rejects memory outside the engine heap")
{
    int on_stack = 0;
    CHECK_FALSE(ge::detail::heap_owns(&on_stack));
}

#    if GE_MEMORY_DETAIL

TEST_CASE("Debug/Development: operator new counts a block against the scope's tag, and delete takes it from there")
{
    on_engine_thread([] {
        const ge::MemoryTagStats before = stats(ge::MemoryTag::jobs);
        int* value = nullptr;
        {
            GE_MEMORY_TAG_SCOPE(ge::MemoryTag::jobs);
            value = escape(new int(5));
        }
        const ge::MemoryTagStats during = stats(ge::MemoryTag::jobs);
        {
            GE_MEMORY_TAG_SCOPE(ge::MemoryTag::platform);  // another scope at the delete
            delete value;
        }
        const ge::MemoryTagStats after = stats(ge::MemoryTag::jobs);
        CHECK(during.bytes - before.bytes == static_cast<ge::i64>(sizeof(int)));  // the size asked for
        CHECK(during.blocks - before.blocks == 1);
        CHECK(after.bytes == before.bytes);
        CHECK(after.blocks == before.blocks);
    });
}

TEST_CASE("Debug/Development: over-aligned blocks keep their alignment behind the header, and are counted exactly")
{
    on_engine_thread([] {
        GE_MEMORY_TAG_SCOPE(ge::MemoryTag::jobs);
        const ge::MemoryTagStats before = stats(ge::MemoryTag::jobs);
        auto* a64 = escape(new Aligned64);
        auto* a4096 = escape(new Aligned4096);
        auto* array = escape(new Aligned64[3]);
        const ge::MemoryTagStats during = stats(ge::MemoryTag::jobs);
        const bool aligned = aligned_to(a64, 64) && aligned_to(a4096, 4096) && aligned_to(array, 64);
        delete a64;
        delete a4096;
        delete[] array;
        const ge::MemoryTagStats after = stats(ge::MemoryTag::jobs);
        CHECK(aligned);
        CHECK(during.blocks - before.blocks == 3);
        CHECK(during.bytes - before.bytes >= static_cast<ge::i64>(64 + 4096 + 3 * 64));  // new[] may add a cookie
        CHECK(after.bytes == before.bytes);
        CHECK(after.blocks == before.blocks);
    });
}

TEST_CASE("Debug/Development: without a scope, or on a thread without a context, the tag is unknown")
{
    std::thread foreign([] {  // no context: the shared bucket, tag unknown
        const ge::MemoryTagStats before = stats(ge::MemoryTag::unknown);
        auto* text = escape(new char[100]);
        const ge::MemoryTagStats during = stats(ge::MemoryTag::unknown);
        delete[] text;
        const ge::MemoryTagStats after = stats(ge::MemoryTag::unknown);
        CHECK(during.bytes - before.bytes == 100);
        CHECK(after.bytes == before.bytes);
    });
    foreign.join();
}

#        if GE_ENABLE_ASSERTS
TEST_CASE("Debug/Development: deleting a block whose header was overwritten is asserted")
{
    GE_EXPECT_DEATH(
        {
            void* block = escape(::operator new(32));
            // The byte before the block: the header's check value. Read back through the
            // volatile pointer, so the compiler does not know it lies before a 32-byte
            // allocation (GCC would warn about an out-of-bounds write).
            static_cast<unsigned char*>(g_escape)[-1] = 0;
            ::operator delete(block);
        },
        "operator delete:");
}
#        endif

#    else  // Profile and Shipping

TEST_CASE("Profile/Shipping: operator new counts under unknown by usable size, whatever the scope")
{
    on_engine_thread([] {
        GE_MEMORY_TAG_SCOPE(ge::MemoryTag::jobs);  // has no effect on operator new here
        const ge::MemoryTagStats jobs_before = stats(ge::MemoryTag::jobs);
        const ge::MemoryTagStats before = stats(ge::MemoryTag::unknown);
        auto* text = escape(new char[100]);
        auto* a4096 = escape(new Aligned4096);
        const ge::MemoryTagStats during = stats(ge::MemoryTag::unknown);
        const ge::MemoryTagStats jobs_during = stats(ge::MemoryTag::jobs);
        delete[] text;
        delete a4096;
        const ge::MemoryTagStats after = stats(ge::MemoryTag::unknown);
        CHECK(during.blocks - before.blocks == 2);
        CHECK(during.bytes - before.bytes >= 100 + 4096);  // usable sizes: at least what was asked for
        CHECK(after.bytes == before.bytes);
        CHECK(after.blocks == before.blocks);
        CHECK(jobs_during.bytes == jobs_before.bytes);
    });
}

#    endif

#else

TEST_CASE("sanitizer build: operator new is not replaced")
{
    // Nothing to check: ge_new_delete is not built (D20).
}

#endif

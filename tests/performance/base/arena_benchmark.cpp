// F2.7: frame and stack arenas (FrameAlloc, StackArena) with more than a few small
// blocks. The cost of one small block is in heap_benchmark.cpp ("frame", "stack").
//
//   frame array   an Array<u32, FrameAlloc> that grows to 1 M elements (4 MB) without
//                 reserve(), a new frame each time; per element
//   stack array   the same on StackAlloc, in a scope of its own
//   frame block   one 1 MB block per frame, one write per page; per block
//   stack block   the same in a scope
//   heap array, heap block   HeapAlloc, for comparison
//
// Every arena has its memory before the first measurement: these are steady frames.
// Use Profile or Shipping.

#include "bench_pages.h"
#include "ge/base/Allocator.h"
#include "ge/base/Array.h"
#include "ge/base/MemoryTag.h"
#include "ge/base/PageAllocator.h"
#include "ge/base/StackAlloc.h"
#include "ge/base/ThreadHooks.h"
#include "ge/bench/Bench.h"

using ge::u32;
using ge::usize;

namespace {

constexpr u32 kElements = 1u << 20;
constexpr usize kBlock = usize{1} << 20;
constexpr usize kPage = 4096;

volatile u32 g_result = 0;

template <class Alloc>
void grow_array(Alloc alloc)
{
    ge::Array<u32, Alloc> values{alloc};
    for (u32 i = 0; i < kElements; ++i) {
        values.push_back(i);
    }
    g_result = values[kElements / 2];
}

void touch_pages(void* block)
{
    for (usize at = 0; at < kBlock; at += kPage) {
        static_cast<volatile char*>(block)[at] = 1;
    }
}

}  // namespace

int main(int argc, char** argv)
{
    ge::bench::Session session(argc, argv, {.name = "base_arena", .title = "frame and stack arenas"});
    ge::bench::install_os_pages();
    ge::on_thread_start("main");
    {
        ge::StackArena arena(ge::MemoryTag::core);
        session.time("frame array", kElements, [] {
            static_cast<void>(ge::advance_frame());
            grow_array(ge::FrameAlloc{});
        });
        session.time("stack array", kElements, [&arena] {
            const ge::StackScope scope(arena);
            grow_array(ge::StackAlloc(arena));
        });
        session.time("heap array", kElements, [] { grow_array(ge::HeapAlloc<>{}); });
        session.time("frame block", 1, [] {
            static_cast<void>(ge::advance_frame());
            touch_pages(ge::FrameAlloc{}.allocate(kBlock, 64));
        });
        session.time("stack block", 1, [&arena] {
            const ge::StackScope scope(arena);
            touch_pages(arena.allocate(kBlock, 64));
        });
        session.time("heap block", 1, [] {
            ge::HeapAlloc<> heap;
            void* block = heap.allocate(kBlock, 64);
            touch_pages(block);
            heap.deallocate(block, kBlock);
        });
    }
    ge::uninstall_page_allocator();
    ge::on_thread_exit();
    return 0;
}

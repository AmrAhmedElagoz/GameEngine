#pragma once

// The vendored Boost.Context fcontext functions (third_party/boost_context), for the
// tests that need a bare fiber before the engine's own (F5.8): the fiber and heap
// migration tests. One declaration, so a unity build can put both tests in one file.

#include <cstddef>

extern "C" {
using fcontext_t = void*;
struct transfer_t {
    fcontext_t fctx;
    void* data;
};
transfer_t jump_fcontext(fcontext_t to, void* data);
fcontext_t make_fcontext(void* stack_top, std::size_t size, void (*entry)(transfer_t));
}

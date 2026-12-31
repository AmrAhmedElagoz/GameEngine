#pragma once

// The memory of one arena (F2.7): a reserved range of address space that is committed
// from its start as the arena grows. The functions are in src/memory/PageRegion.h; this
// is only the state, for the arenas in public headers.

#include "ge/base/Types.h"

namespace ge::detail {

struct PageRegion {
    char* base = nullptr;  // null: nothing reserved yet
    usize committed = 0;   // bytes from base that may be used
    usize reserved = 0;
    bool large_pages = false;  // all of it committed at once, in large pages
};

}  // namespace ge::detail

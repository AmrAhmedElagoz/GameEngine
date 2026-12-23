#pragma once

// Memory tags (F2.2; reviewed with F2.1): every allocation is counted against one.
// HeapAlloc<Tag> carries its tag statically; a tag scope sets it for code that
// allocates through operator new (the per-fiber context, F1.6). F2.2 adds the
// counters and GE_MEMORY_TAG_SCOPE; later subsystems add their tags here.

#include "ge/base/Types.h"

namespace ge {

enum class MemoryTag : u16 {
    unknown = 0,  // no tag scope, a thread the engine did not create, or before main()
    core,
    platform,
    jobs,
    containers,
    strings,
    log,
    count,  // number of tags; not a tag
};

}  // namespace ge

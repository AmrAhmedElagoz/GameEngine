// ge::hash for more than 112 bytes (F3.5, D6): rapidhash V3 with kHashSeed (up
// to 112 bytes it is inline in Hash.h). The only file that includes rapidhash.h,
// so its configuration is decided here, once: the default RAPIDHASH_FAST.
// RAPIDHASH_PROTECTED gives other values (41 of the 45 test vectors change);
// RAPIDHASH_UNROLLED gives the same values (checked), with more code for long
// inputs. A value change breaks the test vectors in tests/unit/base/hash_test.cpp,
// and with them cooked data.

#if defined(RAPIDHASH_PROTECTED)
#    error "ge::hash is rapidhash with RAPIDHASH_FAST (D6): PROTECTED changes every stored hash"
#endif

#include <rapidhash.h>

#include "ge/base/Hash.h"

namespace ge::detail {

u64 hash_long(const void* data, usize size) noexcept
{
    return rapidhash_withSeed(data, size, kHashSeed);
}

}  // namespace ge::detail

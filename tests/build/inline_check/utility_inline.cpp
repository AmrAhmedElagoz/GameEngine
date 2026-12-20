// Build test "build.utility_inlined" (tests/build/check_inlined.py): uses every
// utility of ge/base/Utility.h, so an out-of-line copy of any of them would be
// a symbol of this object. Compiled with the engine's flags, in every
// configuration; checked in Debug and Development.

#include "ge/base/Utility.h"

namespace {

struct Pair {
    int values[4];
};

template <class T>
int sink(T&& value)
{
    return static_cast<int>(sizeof(value));
}

template <class T>
int relay(T&& value)
{
    return sink(ge::forward<T>(value));
}

}  // namespace

// Positive control: a call that must stay a call, so the check proves it can
// see call targets by name (check_inlined.py --callee).
extern "C" GE_NOINLINE int ge_inline_check_callee(int value)
{
    return value * 7 + 1;
}

extern "C" int ge_inline_check_entry(int x, int y)
{
    Pair p{{x, y, 0, 0}};
    Pair q = ge::move(p);
    int a = x;
    int b = y;
    ge::swap(a, b);
    int result = relay(a) + relay(ge::move(b)) + q.values[0];
    result += ge::min(a, b) + ge::max(a, b);
    result += static_cast<int>(ge::bit_cast<unsigned>(static_cast<float>(result)) & 1u);
    result += ge_inline_check_callee(result);
    return result ^ x;
}

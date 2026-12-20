// Build test "build.result_nodiscard" (F1.3, D4): discarding a Result must not
// compile in engine code (-Werror=unused-result, /we4834).

#include "ge/base/Result.h"

ge::Result<int> make_result();

int main()
{
    make_result();  // must fail: the error would be ignored
    return 0;
}

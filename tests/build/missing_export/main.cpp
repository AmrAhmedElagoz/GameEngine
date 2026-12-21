// D13: calling a function the library did not export must fail to link, on
// Linux as on Windows (test "build.missing_export").

#include "ge_test_export/api.h"

extern "C" GE_TEST_EXPORT_API int ge_test_exported_fn();
extern "C" int ge_test_hidden_fn();

int main()
{
    return ge_test_exported_fn() + ge_test_hidden_fn() == 3 ? 0 : 1;
}

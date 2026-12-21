// D13: a shared library whose second function is not exported. The library is
// built with the engine's flags: hidden visibility on Linux, so the function
// stays private there exactly as it does in a Windows DLL.

#include "ge_test_export/api.h"

extern "C" GE_TEST_EXPORT_API int ge_test_exported_fn()
{
    return 1;
}

extern "C" int ge_test_hidden_fn()
{
    return 2;
}

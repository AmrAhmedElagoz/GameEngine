// this_thread on Windows (F5.7). See ge/os/Thread.h. Only what SpinLock needs so far.

#include "ge/os/Thread.h"

#include <windows.h>

namespace ge::os::this_thread {

void yield() noexcept
{
    SwitchToThread();
}

}  // namespace ge::os::this_thread

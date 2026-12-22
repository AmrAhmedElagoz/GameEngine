// this_thread on Linux (F5.7). See ge/os/Thread.h. Only what SpinLock needs so far.

#include "ge/os/Thread.h"

#include <sched.h>

namespace ge::os::this_thread {

void yield() noexcept
{
    sched_yield();
}

}  // namespace ge::os::this_thread

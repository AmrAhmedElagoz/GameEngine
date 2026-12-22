// Mutex on Windows: an SRWLOCK (F5.7). See ge/os/Sync.h.

#include "ge/os/Sync.h"

#include <windows.h>

namespace ge::os {
namespace {

static_assert(sizeof(SRWLOCK) == sizeof(void*) && alignof(SRWLOCK) == alignof(void*));

SRWLOCK* srw(void*& lock) noexcept
{
    return reinterpret_cast<SRWLOCK*>(&lock);
}

}  // namespace

void Mutex::lock() noexcept
{
    AcquireSRWLockExclusive(srw(m_lock));
}

bool Mutex::try_lock() noexcept
{
    return TryAcquireSRWLockExclusive(srw(m_lock)) != 0;
}

void Mutex::unlock() noexcept
{
    ReleaseSRWLockExclusive(srw(m_lock));
}

}  // namespace ge::os

// The global operator new/delete replacement: the ge_new_delete OBJECT library
// (F0.3; D13, D20, R16).
//
// Every replaceable form is defined (plain, array, nothrow, aligned, sized) and
// forwards to the one engine heap in ge_base. None throws: out of memory is
// fatal inside heap_new, so the nothrow forms never return null either.
//
// Linked into every executable (ge_add_program, ge_add_test) and, in the shared
// build, into every module's .so/.dll (ge_add_module). Not built in sanitizer
// builds (GE_REPLACE_NEW_DELETE off).
//   - An OBJECT library, because a definition inside a static library beats the
//     standard library's only if the linker happens to see it first.
//   - Default visibility on Linux (target property, engine/core/base/
//     CMakeLists.txt): one definition wins for the whole process there, and
//     libstdc++.so must use it too, or memory it allocates would reach our
//     delete without coming from our heap.
//   - Windows binds every module to its own copy; all copies forward to ge_base,
//     so memory can be freed in a different DLL than the one that allocated it.

#include <cstddef>
#include <new>

// Declared here, not through ge/base/detail/global_heap.h: these objects are
// also linked into ge_base's own DLL, where GE_BASE_API would mean dllimport for
// a function defined in the same DLL. A plain declaration links in both cases.
namespace ge::detail {
void* heap_new(std::size_t size) noexcept;
void* heap_new_aligned(std::size_t size, std::size_t alignment) noexcept;
void heap_delete(void* ptr) noexcept;
}  // namespace ge::detail

using ge::detail::heap_delete;
using ge::detail::heap_new;
using ge::detail::heap_new_aligned;

// --- new ---------------------------------------------------------------------

void* operator new(std::size_t size)
{
    return heap_new(size);
}
void* operator new[](std::size_t size)
{
    return heap_new(size);
}
void* operator new(std::size_t size, const std::nothrow_t&) noexcept
{
    return heap_new(size);
}
void* operator new[](std::size_t size, const std::nothrow_t&) noexcept
{
    return heap_new(size);
}
void* operator new(std::size_t size, std::align_val_t alignment)
{
    return heap_new_aligned(size, static_cast<std::size_t>(alignment));
}
void* operator new[](std::size_t size, std::align_val_t alignment)
{
    return heap_new_aligned(size, static_cast<std::size_t>(alignment));
}
void* operator new(std::size_t size, std::align_val_t alignment, const std::nothrow_t&) noexcept
{
    return heap_new_aligned(size, static_cast<std::size_t>(alignment));
}
void* operator new[](std::size_t size, std::align_val_t alignment, const std::nothrow_t&) noexcept
{
    return heap_new_aligned(size, static_cast<std::size_t>(alignment));
}

// --- delete ------------------------------------------------------------------
// The size and alignment are not needed to free; F2.3's header records the size.

void operator delete(void* ptr) noexcept
{
    heap_delete(ptr);
}
void operator delete[](void* ptr) noexcept
{
    heap_delete(ptr);
}
void operator delete(void* ptr, const std::nothrow_t&) noexcept
{
    heap_delete(ptr);
}
void operator delete[](void* ptr, const std::nothrow_t&) noexcept
{
    heap_delete(ptr);
}
void operator delete(void* ptr, std::size_t) noexcept
{
    heap_delete(ptr);
}
void operator delete[](void* ptr, std::size_t) noexcept
{
    heap_delete(ptr);
}
void operator delete(void* ptr, std::align_val_t) noexcept
{
    heap_delete(ptr);
}
void operator delete[](void* ptr, std::align_val_t) noexcept
{
    heap_delete(ptr);
}
void operator delete(void* ptr, std::align_val_t, const std::nothrow_t&) noexcept
{
    heap_delete(ptr);
}
void operator delete[](void* ptr, std::align_val_t, const std::nothrow_t&) noexcept
{
    heap_delete(ptr);
}
void operator delete(void* ptr, std::size_t, std::align_val_t) noexcept
{
    heap_delete(ptr);
}
void operator delete[](void* ptr, std::size_t, std::align_val_t) noexcept
{
    heap_delete(ptr);
}

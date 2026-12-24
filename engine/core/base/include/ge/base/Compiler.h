#pragma once

// Compiler and CPU detection, and the attribute macros every engine file uses
// (F1.1).
//
// Compiler and CPU only: no OS macros here or anywhere else in base (blueprint
// rule; the platform layer owns them). Detect a compiler with __clang__ or
// __GNUC__, never with "not _MSC_VER": clang-cl defines _MSC_VER too.

// --- Compiler -------------------------------------------------------------------
// Exactly one of GE_COMPILER_CLANG, GE_COMPILER_GCC and GE_COMPILER_MSVC is 1.
// GE_COMPILER_CLANG covers clang-cl too; GE_COMPILER_CLANG_CL tells them apart.
// GE_COMPILER_MSVC means Microsoft's own compiler only (the compatibility build).

#if defined(__clang__)
#    define GE_COMPILER_CLANG 1
#    define GE_COMPILER_GCC 0
#    define GE_COMPILER_MSVC 0
#    if defined(_MSC_VER)
#        define GE_COMPILER_CLANG_CL 1
#    else
#        define GE_COMPILER_CLANG_CL 0
#    endif
#elif defined(__GNUC__)
#    define GE_COMPILER_CLANG 0
#    define GE_COMPILER_GCC 1
#    define GE_COMPILER_MSVC 0
#    define GE_COMPILER_CLANG_CL 0
#elif defined(_MSC_VER)
#    define GE_COMPILER_CLANG 0
#    define GE_COMPILER_GCC 0
#    define GE_COMPILER_MSVC 1
#    define GE_COMPILER_CLANG_CL 0
#else
#    error "Unsupported compiler: the engine builds with Clang, clang-cl, GCC or MSVC (D2)"
#endif

// --- CPU ----------------------------------------------------------------------------
// x86-64 only (D10). ARM64EC also defines _M_X64, so it is excluded explicitly.

#if (defined(__x86_64__) || defined(_M_X64)) && !defined(_M_ARM64EC)
#    define GE_ARCH_X64 1
#else
#    error "Unsupported CPU: the engine targets x86-64 (D10)"
#endif

// Cache line size of every supported x86-64 CPU. Use it for layout: data that
// should fit in one line, or start on one.
#define GE_CACHE_LINE 64

// How far apart to keep data written by different threads: alignas(GE_FALSE_SHARING_SIZE).
// Intel's L2 spatial prefetcher fetches cache lines in 128-byte-aligned pairs, so two
// threads writing neighboring 64-byte lines still slow each other down. Not
// std::hardware_destructive_interference_size: libstdc++ and MSVC say 64, and GCC
// warns when it is used in a header (-Winterference-size).
#define GE_FALSE_SHARING_SIZE 128

// --- Inlining -----------------------------------------------------------------------
// GE_FORCEINLINE inlines even in Debug (Clang and GCC honor always_inline at -O0;
// MSVC ignores __forceinline at /Od, see GE_MSVC_INTRINSIC). Use it for tiny
// functions whose call would cost more than their body. GE_NOINLINE keeps cold
// paths (assert failures, error reporting) out of hot code.

#if GE_COMPILER_CLANG || GE_COMPILER_GCC
#    define GE_FORCEINLINE __attribute__((always_inline)) inline
#    define GE_NOINLINE __attribute__((noinline))
#else
#    define GE_FORCEINLINE __forceinline
#    define GE_NOINLINE __declspec(noinline)
#endif

// GE_COLD: a function that rarely runs (assert failures, error reporting). The
// optimizer moves it and the paths that call it away from hot code. MSVC has no
// equivalent; GE_NOINLINE still keeps the body out of the caller.
#if GE_COMPILER_CLANG || GE_COMPILER_GCC
#    define GE_COLD [[gnu::cold]]
#else
#    define GE_COLD
#endif

// MSVC only (17.5+): a function whose body is a single static_cast of its
// argument is replaced by that cast even at /Od, as std::move is. Used by
// ge::move and ge::forward (D19). Empty elsewhere: Clang and GCC inline them
// through GE_FORCEINLINE, and Clang would warn about the unknown attribute.
#if GE_COMPILER_MSVC && _MSC_VER >= 1935
#    define GE_MSVC_INTRINSIC [[msvc::intrinsic]]
#else
#    define GE_MSVC_INTRINSIC
#endif

// --- Optimizer hints ----------------------------------------------------------------
// GE_LIKELY / GE_UNLIKELY wrap a condition: if (GE_UNLIKELY(ptr == nullptr)).
// GE_ASSUME(cond) lets the optimizer rely on cond; if cond is false the behavior
// is undefined. cond must have no side effects (GCC evaluates it, Clang and MSVC
// do not). GE_RESTRICT promises the pointer is the only way to reach its data.

#if GE_COMPILER_CLANG || GE_COMPILER_GCC
#    define GE_LIKELY(cond) __builtin_expect(!!(cond), 1)
#    define GE_UNLIKELY(cond) __builtin_expect(!!(cond), 0)
#else
#    define GE_LIKELY(cond) (!!(cond))
#    define GE_UNLIKELY(cond) (!!(cond))
#endif

#if GE_COMPILER_CLANG
#    define GE_ASSUME(cond) __builtin_assume(cond)
#elif GE_COMPILER_GCC
#    define GE_ASSUME(cond) (static_cast<bool>(cond) ? static_cast<void>(0) : __builtin_unreachable())
#else
#    define GE_ASSUME(cond) __assume(cond)
#endif

#define GE_RESTRICT __restrict

// --- Layout and linkage ---------------------------------------------------------
// GE_NO_UNIQUE_ADDRESS: an empty member takes no space (D7: stateless allocator
// policies). The MSVC ABI (MSVC and clang-cl) ignores the standard attribute and
// needs its own; without it every container on Windows would grow by 8 bytes.
#if defined(_MSC_VER)
#    define GE_NO_UNIQUE_ADDRESS [[msvc::no_unique_address]]
#else
#    define GE_NO_UNIQUE_ADDRESS [[no_unique_address]]
#endif

// GE_USED: keep a definition even if the optimizer sees no use, e.g. a variable
// named only inside inline assembly (F1.6). Empty on MSVC, which can warn about
// unknown attributes (C5030, an error under warnings as errors) and never needs
// it: its build uses the out-of-line accessor (R15).
#if GE_COMPILER_CLANG || GE_COMPILER_GCC
#    define GE_USED [[gnu::used]]
#else
#    define GE_USED
#endif

// GE_ASAN: 1 when AddressSanitizer instruments this build (the linux-clang-asan
// preset). Allocators that hand out pieces of larger blocks poison what is not in use
// (F2.4, F2.8), so ASan also catches use after a reset.
#if defined(__SANITIZE_ADDRESS__)
#    define GE_ASAN 1
#elif defined(__has_feature)
#    if __has_feature(address_sanitizer)
#        define GE_ASAN 1
#    endif
#endif
#if !defined(GE_ASAN)
#    define GE_ASAN 0
#endif

// GE_COMPILER_BARRIER(): the compiler may not move memory accesses across it, keep
// values in registers across it, or drop a store before it. No instruction. For
// stores that code it cannot see reads: replaceable operator new is treated as a
// builtin that touches no memory the program can see, so a tag scope's store around a
// single new expression would be removed (F2.3).
#if GE_COMPILER_CLANG || GE_COMPILER_GCC
#    define GE_COMPILER_BARRIER() __asm__ __volatile__("" ::: "memory")
#else
extern "C" void _ReadWriteBarrier(void);
#    pragma intrinsic(_ReadWriteBarrier)
#    define GE_COMPILER_BARRIER() _ReadWriteBarrier()
#endif

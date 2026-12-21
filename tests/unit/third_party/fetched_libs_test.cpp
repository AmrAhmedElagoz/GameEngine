// Smoke tests for the fetched libraries (F0.1, D1): {fmt}, Tracy, mimalloc, SDL3.
// cpptrace is in exceptions/cpptrace_test.cpp (compiled with exceptions, D4).

#include <doctest/doctest.h>

#include <fmt/base.h>      // D3/D19: the only {fmt} header public engine headers may use
#include <tracy/TracyC.h>  // R17: Tracy's C API, light enough for core headers
#include <SDL3/SDL.h>

#if defined(GE_TEST_HAS_MIMALLOC)
#    include <mimalloc.h>
#endif

#include <cstdint>
#include <cstring>

// D3: {fmt} is configured without exceptions and without locale, for every includer.
static_assert(FMT_EXCEPTIONS == 0, "fmt must be built with FMT_EXCEPTIONS=0 (D3)");
static_assert(FMT_USE_LOCALE == 0, "fmt must be built with FMT_USE_LOCALE=0 (D3)");

TEST_CASE("fmt: compile-time checked formatting into a caller buffer, base.h only")
{
    char buffer[64];
    const auto result = fmt::format_to_n(buffer, sizeof(buffer) - 1, "{}-{:04x}-{}", 42, 255u, "ok");
    *result.out = '\0';
    CHECK(std::strcmp(buffer, "42-00ff-ok") == 0);
}

TEST_CASE("Tracy: enabled exactly where profiling is (off in Shipping, D21)")
{
#if defined(GE_ENABLE_PROFILING) && GE_ENABLE_PROFILING
#    if !defined(TRACY_ENABLE) || !defined(TRACY_ON_DEMAND) || !defined(TRACY_FIBERS) || !defined(TRACY_MANUAL_LIFETIME)
#        error "Tracy defines do not match the engine configuration (R17)"
#    endif
    // Taking the address forces the client library to link; with
    // TRACY_MANUAL_LIFETIME nothing starts until the engine calls it (F1.5).
    void (*startup)() = &___tracy_startup_profiler;
    CHECK(startup != nullptr);
#else
#    if defined(TRACY_ENABLE)
#        error "TRACY_ENABLE must be off when profiling is compiled out (Shipping)"
#    endif
    CHECK(true);
#endif
}

#if defined(GE_TEST_HAS_MIMALLOC)
TEST_CASE("mimalloc: allocate, query, free (no malloc override, R14)")
{
    CHECK(mi_version() >= 300);  // v3.x is pinned
    void* p = mi_malloc_aligned(64, 64);
    REQUIRE(p != nullptr);
    if (p == nullptr) {
        return;  // a failed REQUIRE does not stop the test here (D5 gotcha)
    }
    CHECK((reinterpret_cast<std::uintptr_t>(p) & 63u) == 0u);
    CHECK(mi_usable_size(p) >= 64u);
    mi_free(p);
}
#endif

TEST_CASE("SDL3: pinned version and the video drivers the gate needs are built in")
{
    CHECK(SDL_GetVersion() == SDL_VERSION);
    bool offscreen = false;
    bool x11 = false;
    bool wayland = false;
    bool windows = false;
    for (int i = 0; i < SDL_GetNumVideoDrivers(); ++i) {
        const char* name = SDL_GetVideoDriver(i);
        offscreen |= std::strcmp(name, "offscreen") == 0;
        x11 |= std::strcmp(name, "x11") == 0;
        wayland |= std::strcmp(name, "wayland") == 0;
        windows |= std::strcmp(name, "windows") == 0;
    }
    CHECK(offscreen);  // F7.2 scripted input test
#if defined(__linux__)
    CHECK(x11);        // D15: both display servers
    CHECK(wayland);
    static_cast<void>(windows);
#elif defined(_WIN32)
    CHECK(windows);
    static_cast<void>(x11);
    static_cast<void>(wayland);
#endif
}

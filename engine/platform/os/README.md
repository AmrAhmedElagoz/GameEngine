# OS abstraction (`ge::os`)

**Layer:** platform · **Depends on:** base

- Application and windows (DPI, multi-monitor, fullscreen)
- Input: keyboard, mouse, raw input, gamepads, haptics, IME text input
- File system: UTF-8 forward-slash paths, async I/O (IoRing / io_uring), memory-mapped files, file watching
- Threads, affinity, priorities, atomics, mutexes, fibers
- High-resolution time, frame pacing
- Dynamic libraries (module hot reload)
- Crash handling (minidumps, Crashpad), system info (CPUID, memory, GPUs)
- Backends in src/sdl3, src/windows, src/linux
- every SDL call stays behind engine interfaces
- The only place OS #ifdefs are allowed

See `docs/plan.md` for the full design.

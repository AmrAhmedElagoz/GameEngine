# Base (`ge::base`)

**Layer:** core

- Foundation types: containers (array, small-vector, Swiss-table hash map, sparse set, ring buffer, intrusive lists, fixed-capacity)
- Strings: UTF-8, interned names, formatting
- Math: SIMD vectors/matrices/quaternions/transforms, bounds and ray tests, random, half floats, double-precision world positions
- Memory: one allocator interface with subsystem tags
- linear/frame, stack, pool, buddy, TLSF, per-thread caches (mimalloc base)
- Generational handles, delegates, multicast events, message bus
- Logging (categories, verbosity, sinks) and assert/verify/ensure with call stacks
- Config (INI/TOML, per-platform overrides), console variables and commands
- Profiling markers (Tracy) from the first commit
- Must stay OS-free: no platform includes

See `docs/plan.md` for the full design.

# Third-party code

Pinned dependencies, per decision D1 of the
[phase 1 plan](../docs/phases/phase-1-foundations.md#4-week-0-decisions).
Nothing is fetched at configure time.

| Kind | Where | Libraries |
| --- | --- | --- |
| Vendored (committed) | `third_party/<lib>/` with its license | doctest, nanobench, `ankerl::unordered_dense`, rapidhash, Boost.Context `fcontext` assembly |
| Fetched by `scripts/deps.py` | `third_party/_src/<lib>/` (git-ignored) | SDL3, mimalloc, Tracy, {fmt}, cpptrace, libdwarf, zstd (F0.1, step 3) |

- **`deps.lock`** (JSON) pins every library: version, upstream commit, SPDX
  license, owning module and a SHA-256 per file (vendored) or over the extracted
  file tree (fetched, R19). Change it only together with the files it describes.
- **`CMakeLists.txt`** defines the `ge3p::<lib>` targets, with `SYSTEM` includes.
  It is added after `cmake/GECompilerSettings.cmake`, so dependencies get the
  engine's codegen flags (CPU baseline, sanitizers, ThinLTO) but keep their own
  warnings (R12).
- Each library is linked into **exactly one** engine module (D1); header-only
  libraries without global state (`unordered_dense`, rapidhash) may be used by
  any module.
- rapidhash's output is part of cooked data: never update it without a
  migration plan (D6).

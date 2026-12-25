# Third-party code

Pinned dependencies, per decision D1 of the
[phase 1 plan](../docs/phases/phase-1-foundations.md#4-week-0-decisions).
Nothing is fetched at configure time.

| Kind | Where | Libraries |
| --- | --- | --- |
| Vendored (committed) | `third_party/<lib>/` with its license | doctest, nanobench, `ankerl::unordered_dense`, rapidhash, Boost.Context `fcontext` assembly |
| Fetched by `scripts/deps.py` | `third_party/_src/<lib>/` (git-ignored) | {fmt} 12.2.1, mimalloc v3.7.2, Tracy v0.15.1, SDL3 3.4.22, cpptrace v1.0.4, libdwarf-lite v2.1.0 (Linux only) |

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

## Working with dependencies

```sh
python3 scripts/deps.py fetch          # once after cloning, and after deps.lock changes
python3 scripts/deps.py verify         # re-hash everything on disk against deps.lock
python3 scripts/deps.py pin fmt --repo https://github.com/fmtlib/fmt.git --ref 12.2.2
                                       # upgrade (or add, with --spdx, --owner-module,
                                       # --used-for, --license-file)
python3 scripts/deps.py notices        # regenerate THIRD_PARTY_NOTICES.txt (CI checks it)
```

Configure never downloads anything: it only checks the stamp `deps.py` writes
after verifying a fetch, and stops with the command to run if a dependency is
missing or outdated. Upgrade a library in its own PR, with the lock, the notices
and a dated entry in `cmake/KT.md`.

### Patched fetched dependencies

A fetched entry may list `patch_files`: unified diffs under `third_party/patches/<name>/`,
applied in order with `git apply` after the upstream tree is verified. Its
`tree_sha256` stays the upstream tree's hash; `patched_tree_sha256` is the hash of
what lands in `_src/<name>/`, which `verify`, the stamp and configure check. Each
patch starts with a text header saying why it exists and what checks it. To add or
change a patch, edit the file and run `deps.py pin <name>` with the same `--repo` and
`--ref`: it refetches, applies the patches and writes both hashes. On an upgrade,
`pin` stops if a patch no longer applies. Today: mimalloc
(`patches/mimalloc/0001-opaque-thread-local-reads.patch`, `engine/core/base/KT.md`).

## Linux build packages

SDL3 needs the X11 and Wayland development headers; configure stops if either
video driver is missing (D15). On Ubuntu:

```sh
sudo apt-get install libx11-dev libxext-dev libxrandr-dev libxcursor-dev libxi-dev \
  libxss-dev libxfixes-dev libxtst-dev libwayland-dev wayland-protocols \
  libxkbcommon-dev libdecor-0-dev libegl-dev libudev-dev libdbus-1-dev \
  libibus-1.0-dev pkg-config
```

The libraries themselves are loaded at run time (`SDL_DEPS_SHARED`), so shipped
binaries still need only glibc (D2).


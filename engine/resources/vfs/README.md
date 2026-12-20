# Virtual file system (`ge::vfs`)

**Layer:** resources · **Depends on:** base, os

- Mounts loose folders and packed archives behind one path space
- Large archives with zstd/LZ4 compression
- DirectStorage / io_uring async loading
- Patch-friendly layout and DLC chunks

See `docs/plan.md` for the full design.

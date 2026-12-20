# Asset database and loading (`ge::assets`)

**Layer:** resources · **Depends on:** vfs, jobs, reflection, serialization

- GUID per asset
- GUID references survive renames and moves
- Dependency graph (rebuilds, packaging, find references)
- Async loading with priorities and reference counting

See `docs/plan.md` for the full design.

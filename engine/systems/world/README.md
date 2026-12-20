# World and streaming (`ge::world`)

**Layer:** systems · **Depends on:** ecs, streaming, renderer, physics

- World partition grid, cell streaming, one file per actor
- Large-world coordinates (64-bit CPU, camera-relative GPU)
- Data layers, HLOD
- Terrain (heightfield, virtual texturing, holes, optional voxels)
- Foliage instancing, GPU procedural generation (PCG)

See `docs/plan.md` for the full design.

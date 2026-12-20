# Asset pipeline (`ge::asset_pipeline`)

**Layer:** tools · **Depends on:** assets, serialization, renderer

- Importers: glTF (fastgltf), FBX (ufbx), USD, PNG/TGA/EXR/PSD, WAV/FLAC, TTF/OTF
- Texture mips and BC/ASTC compression
- Opus/Vorbis encoding
- Import settings stored next to sources
- Derived data cache (local + shared)
- Per-platform cooking: strip editor data, shader permutations, navmesh and HLOD baking

See `docs/plan.md` for the full design.

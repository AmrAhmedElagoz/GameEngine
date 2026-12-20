# Renderer (`ge::renderer`)

**Layer:** systems · **Depends on:** rhi, assets, streaming, ecs

- Render graph, GPU scene, two-pass Hi-Z GPU culling, visibility buffer
- Virtualized geometry (cluster DAG, software raster), skinned/morph/WPO, LODs, impostors
- Layered PBR materials, node material graph -> Slang, virtual textures
- Many-light sampling (ReSTIR DI), virtual shadow maps, ray-traced shadows
- Hybrid GI (SDF + surface cache, HW RT, ReSTIR GI), reflections, path tracer, baked lighting
- Sky, clouds, fog, water, decals, translucency, GPU particles
- TAA/upscaler, post-processing, HDR
- DLSS/FSR/XeSS via plugins
- Neural rendering hooks
- scalability tiers and dynamic resolution

See `docs/plan.md` for the full design.

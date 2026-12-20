# Rendering hardware interface (`ge::rhi`)

**Layer:** platform · **Depends on:** base, os

- Thin modern API over Vulkan and D3D12
- the renderer never calls a graphics API directly
- Bindless resources (descriptor heap, fallback to descriptor indexing), buffer device addresses
- Dynamic rendering, synchronization2-style barriers driven by the render graph
- Parallel command recording
- graphics, async compute and copy queues
- Pipeline state cache, GPU memory sub-allocation, transient resource aliasing, budgets
- Debug names, validation, GPU crash breadcrumbs (Aftermath, DRED)
- Feature queries: mesh shaders, ray tracing, device-generated commands, work graphs, cooperative vectors, VRS, sampler feedback

See `docs/plan.md` for the full design.

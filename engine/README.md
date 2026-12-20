# Engine layers

Six layers, each allowed to call only the layers beneath it. `ge_add_module`
enforces this at configure time.

| # | Layer | Modules | Role |
| - | --- | --- | --- |
| 5 | tools | `editor`, `asset_pipeline` (+ programs in `tools/`) | Editor and pipelines |
| 4 | gameplay | `framework`, `abilities`, `scripting`, `scripting_csharp`, `scripting_lua`, `visual_scripting`, `runtime` | What designers touch |
| 3 | systems | `renderer`, `physics`, `animation`, `audio`, `ai`, `network`, `ui`, `world`, `debug` | Run as parallel jobs |
| 2 | resources | `vfs`, `assets`, `streaming`, `hotreload` | Load, stream, reload |
| 1 | core | `base`, `jobs`, `reflection`, `serialization`, `ecs` | Used by every layer |
| 0 | platform | `os`, `rhi`, `rhi_vulkan`, `rhi_d3d12`, `rhi_null` | Only OS- and GPU-API-specific code |

**Core exception.** The blueprint marks core as "used by every layer", so any
module may depend on a core module, including platform modules (they need
containers, logging and asserts). `base` must therefore stay OS-free. Core
modules that need OS services (`jobs` uses threads and fibers) may depend on
`os`.

**Design first.** `jobs`, `reflection`, `ecs` and `rhi` shape every other
system, so they are designed before the rest.

**Platform rule.** Only platform-layer modules see the `GE_PLATFORM_WINDOWS` /
`GE_PLATFORM_LINUX` macros; there are no OS `#ifdef`s anywhere else.

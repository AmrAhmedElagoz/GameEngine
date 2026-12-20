# GameEngine

A modern C++ game engine for Windows and Ubuntu: Vulkan-first, data-oriented,
parallel by default, with everything reflected.

## Repository layout

```
GameEngine/
├── cmake/                 Build helpers: options, build configs, compiler settings, ge_add_module
├── engine/                Runtime engine, one folder per layer (see engine/README.md)
│   ├── platform/          L0  os, rhi, rhi_vulkan, rhi_d3d12, rhi_null
│   ├── core/              L1  base, jobs, reflection, serialization, ecs
│   ├── resources/         L2  vfs, assets, streaming, hotreload
│   ├── systems/           L3  renderer, physics, animation, audio, ai, network, ui, world, debug
│   └── gameplay/          L4  framework, abilities, scripting(+csharp, lua, visual), runtime
├── editor/                L5  editor library (Dear ImGui, asset editors, level tools)
├── tools/                 L5  header_tool, shader_compiler, asset_pipeline, cook
├── plugins/               Optional features and third-party SDK wrappers (upscalers, audio, online, ML)
├── apps/                  Executables: game, editor, server
├── shaders/               Engine shaders (Slang)
├── content/engine/        Engine content: default materials, fonts, icons
├── samples/               One small game per roadmap phase (phase 4 onward)
├── tests/                 unit, functional, rendering (golden images), performance
├── third_party/           Vendored libraries not taken from a package manager
├── scripts/               Developer scripts (bootstrap, formatting, CI helpers)
└── docs/                  Design documents
```

Each module has `include/ge/<module>/` (public headers), `src/` (private code),
a `CMakeLists.txt`, a `README.md` describing its scope.


## Building

Requires CMake 3.28+ and Ninja. Configurations: `debug`, `development`,
`profile`, `shipping`.

```sh
# Ubuntu
cmake --preset linux-clang            # or linux-gcc
cmake --build --preset linux-clang-development

# Windows (from a VS x64 developer prompt)
cmake --preset windows-msvc         # or windows-clang-cl
cmake --build --preset windows-msvc-development
```

Sanitizer presets on Linux: `linux-gcc-asan`, `linux-gcc-tsan`.

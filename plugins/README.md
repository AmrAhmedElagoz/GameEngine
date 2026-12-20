# Plugins

Optional features that are not part of the engine's identity or that wrap
third-party/proprietary SDKs. Each plugin is a folder with its own
`CMakeLists.txt` (picked up automatically), using `ge_add_module` with the layer
it belongs to.

Planned plugins from the blueprint:

| Plugin | Purpose |
| --- | --- |
| `upscaler_dlss`, `upscaler_fsr`, `upscaler_xess` | Upscaling and frame generation |
| `audio_steam_audio` | Physics-based acoustics (HRTF, occlusion, reflections) |
| `audio_fmod`, `audio_wwise` | Middleware support for studios that use it |
| `online_steam`, `online_eos` | Accounts, friends, matchmaking, lobbies, achievements, cloud saves |
| `ml_onnx` | ONNX Runtime for trained models (agents, ML deformers, denoisers) |
| `ai_llm_dialogue` | LLM-driven dialogue and characters, with design controls |
| `editor_mcp` | MCP server over reflection so AI agents can inspect and change scenes and assets |
| `gpu_crash_aftermath` | NVIDIA Aftermath GPU crash breadcrumbs |

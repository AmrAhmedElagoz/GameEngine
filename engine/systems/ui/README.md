# UI (`ge::ui`)

**Layer:** systems · **Depends on:** renderer, assets

- Retained in-game widget tree: flexbox layout, styles, animation, data binding
- Batched quads, SDF text, vector shapes, 9-slice, world-space UI
- Gamepad focus navigation, accessibility
- HarfBuzz/FreeType shaping, RTL and complex scripts, ICU localization
- Editor/debug UI uses Dear ImGui (see editor/)

See `docs/plan.md` for the full design.

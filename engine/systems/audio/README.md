# Audio (`ge::audio`)

**Layer:** systems · **Depends on:** os, assets, jobs

- Real-time mixer on its own thread
- lock-free command queue
- Voice management, streaming, Opus/Vorbis/ADPCM
- Bus graph, sends, ducking, snapshots
- DSP node graph (procedural sound) and effects
- Spatial audio: panning, HRTF, Ambisonics, occlusion, reverb, Steam Audio
- Sound events, containers, switches, RTPCs

See `docs/plan.md` for the full design.

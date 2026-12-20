# Job system (`ge::jobs`)

**Layer:** core · **Depends on:** base, os

- One worker per core, jobs with dependencies
- Fiber-based waiting, work stealing, priorities (frame vs streaming)
- Dedicated threads only for I/O and audio
- Frame task graph: input -> gameplay -> physics -> animation -> render prep -> GPU submit
- Game and render threads pipelined one frame apart

See `docs/plan.md` for the full design.

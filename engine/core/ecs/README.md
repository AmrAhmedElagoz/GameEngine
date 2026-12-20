# ECS world (`ge::ecs`)

**Layer:** core · **Depends on:** base, jobs, reflection

- Entities are IDs
- components are plain data in archetype tables (SoA)
- Systems run over matching components as parallel jobs
- Relationships, hierarchies, queries (study flecs / EnTT)

See `docs/plan.md` for the full design.

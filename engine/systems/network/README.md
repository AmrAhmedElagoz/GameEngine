# Networking (`ge::network`)

**Layer:** systems · **Depends on:** ecs, serialization

- UDP transport with reliability channels, encryption, authentication
- Reflection-driven replication: change masks, relevancy, priority, quantization, delta compression
- RPCs
- client prediction, interpolation, lag compensation
- Rollback mode for deterministic games
- Dedicated (headless Linux), listen and P2P servers

See `docs/plan.md` for the full design.

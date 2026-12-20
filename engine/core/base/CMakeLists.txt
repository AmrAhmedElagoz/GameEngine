# ge::build_config carries the configuration macros (GE_BUILD_*, GE_ENABLE_ASSERTS,
# GE_ENABLE_PROFILING). It is public here because base's public headers expand
# them (GE_ASSERT, GE_LOG), so every target that includes them sees the same
# values (phase 1 review fix R13).
ge_add_module(base
    LAYER core
    LIBS ge::build_config)

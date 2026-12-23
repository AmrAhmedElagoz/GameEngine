// Windows shared build only (D10, D13, R18): the ge_exe_init OBJECT library,
// linked into every executable by cmake/GEModule.cmake.
//
// In the shared build the CPU check runs in ge_base.dll's initializers, inside
// the loader. When the loader has initialized every DLL it resumes the main
// thread from its initial register state, MXCSR and the x87 control word included,
// so the floating-point mode the check set is lost before the executable's own startup code runs. This
// object sets it again from the executable's earliest initializers. The check
// itself already ran: on an unsupported CPU the process ended in ge_base.dll.
// Not needed on Linux, where shared-library initializers run on the main thread
// and their register state stays, nor in the static build, where the check runs
// inside the executable.

extern "C" void ge_cpu_check_apply_float_mode();  // ge_base (baseline/cpu_check.cpp)

namespace {

#pragma warning(disable : 4074)  // "initializers put in compiler reserved initialization area": intended
#pragma init_seg(compiler)

struct FloatModeRunner {
    FloatModeRunner() { ge_cpu_check_apply_float_mode(); }
};
FloatModeRunner g_float_mode_runner;

}  // namespace

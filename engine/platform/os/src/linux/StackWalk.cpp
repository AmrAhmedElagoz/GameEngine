// Stack walks and module lookup on Linux (F5.14). See src/stack/StackTraceDetail.h.
//
// libgcc's unwinder reads the .eh_frame tables, so it walks code without frame
// pointers too (libc, drivers). GCC 12's libgcc finds the table of an address with
// _dl_find_object (glibc 2.35), which takes no lock: that is what makes this usable
// in a signal handler. build.binary_policy checks that the linked unwinder uses it.

#include <dlfcn.h>
#include <elf.h>
#include <link.h>
#include <sys/auxv.h>
#include <ucontext.h>
#include <unistd.h>
#include <unwind.h>

#include <cerrno>
#include <cstring>

#include "common/Sanitizers.h"
#include "ge/base/Compiler.h"
#include "stack/StackTraceDetail.h"

namespace ge::os::detail {
namespace {

struct Walk {
    FrameVisitor visit;
    void* user_data;
    u32 skip;
    u64 fault_address;  // with a crash context: frames before this one are the handler's
    bool fault_found;
    u64 last_cfa;  // 0: no frame yet, or the walk just crossed a signal frame
};

_Unwind_Reason_Code step(_Unwind_Context* context, void* arg)
{
    auto& walk = *static_cast<Walk*>(arg);
    int before_instruction = 0;  // 1 for the frame a signal interrupted
    const u64 address = _Unwind_GetIPInfo(context, &before_instruction);
    if (address == 0) {
        return _URC_END_OF_STACK;
    }
    // The stack pointer must move outward, or a corrupted stack could loop. Not across
    // a signal frame: the alternate signal stack can lie anywhere in memory.
    const u64 cfa = _Unwind_GetCFA(context);
    if (walk.last_cfa != 0 && before_instruction == 0 && cfa <= walk.last_cfa) {
        return _URC_END_OF_STACK;
    }
    walk.last_cfa = cfa;

    if (walk.fault_address != 0 && !walk.fault_found) {
        if (address != walk.fault_address) {
            return _URC_NO_REASON;
        }
        walk.fault_found = true;
    } else if (walk.skip > 0) {
        --walk.skip;
        return _URC_NO_REASON;
    }
    return walk.visit(walk.user_data, address) ? _URC_NO_REASON : _URC_END_OF_STACK;
}

void copy_path(char* out, const char* path)
{
    usize length = std::strlen(path);
    if (length >= CrashModule::kMaxPathSize) {
        length = CrashModule::kMaxPathSize - 1;
    }
    std::memcpy(out, path, length);
    out[length] = 0;
}

bool is_executable(const link_map* map)
{
    return map->l_name == nullptr || map->l_name[0] == 0;  // the loader keeps no name for it
}

// The GNU build ID, from the module's notes in memory: plain reads, no system call.
// _dl_find_object's mapping range is no help in finding the program headers: for the
// executable it can start at the code segment, past the ELF header.
// GE_OS_NO_ASAN: the notes are the loader's mapping of the file. In ASan builds an
// instrumented note (SDL3's .note.dlopen) has poisoned padding after it, which the walk
// reads as note headers; the build ID note itself is the linker's, never poisoned.
GE_OS_NO_ASAN u8 read_build_id(const link_map* map, u8* out)
{
    const u64 bias = map->l_addr;
    const Elf64_Phdr* segments = nullptr;
    u64 segment_count = 0;
    if (is_executable(map)) {
        // The kernel's table for the executable: also right if it is not PIE.
        segments = reinterpret_cast<const Elf64_Phdr*>(getauxval(AT_PHDR));
        segment_count = getauxval(AT_PHNUM);
    } else {
        // A shared object's first segment starts at address 0, with its ELF header.
        const auto* header = reinterpret_cast<const Elf64_Ehdr*>(bias);
        if (std::memcmp(header->e_ident, ELFMAG, SELFMAG) != 0 || header->e_ident[EI_CLASS] != ELFCLASS64
            || header->e_type != ET_DYN || header->e_phentsize != sizeof(Elf64_Phdr)) {
            return 0;
        }
        segments = reinterpret_cast<const Elf64_Phdr*>(bias + header->e_phoff);
        segment_count = header->e_phnum;
    }
    if (segments == nullptr) {
        return 0;
    }
    for (u64 i = 0; i < segment_count; ++i) {
        if (segments[i].p_type != PT_NOTE) {
            continue;
        }
        const auto* note = reinterpret_cast<const u8*>(bias + segments[i].p_vaddr);
        const u8* notes_end = note + segments[i].p_memsz;
        while (note + sizeof(Elf64_Nhdr) <= notes_end) {
            const auto* note_header = reinterpret_cast<const Elf64_Nhdr*>(note);
            const u8* name = note + sizeof(Elf64_Nhdr);
            const u8* desc = name + ((note_header->n_namesz + 3) & ~3u);
            const u8* next = desc + ((note_header->n_descsz + 3) & ~3u);
            if (next > notes_end) {
                break;
            }
            if (note_header->n_type == NT_GNU_BUILD_ID && note_header->n_namesz == 4
                && std::memcmp(name, "GNU", 4) == 0) {
                const u32 size = note_header->n_descsz < CrashModule::kMaxBuildIdSize ? note_header->n_descsz
                                                                                      : CrashModule::kMaxBuildIdSize;
                std::memcpy(out, desc, size);
                return static_cast<u8>(size);
            }
            note = next;
        }
    }
    return 0;
}

}  // namespace

GE_NOINLINE void walk_stack(const void* context, u32 skip, FrameVisitor visit, void* user_data) noexcept
{
    Walk walk{visit, user_data, skip + 1, 0, false, 0};  // + 1: this function
    if (context != nullptr) {
        const auto* registers = static_cast<const ucontext_t*>(context);
        walk.fault_address = static_cast<u64>(registers->uc_mcontext.gregs[REG_RIP]);
    }
    _Unwind_Backtrace(&step, &walk);
    if (walk.fault_address != 0 && !walk.fault_found) {
        // The unwinder did not get through the signal frame. Keep the faulting
        // address, then whatever it can walk from here, handler frames included.
        if (visit(user_data, walk.fault_address)) {
            Walk again{visit, user_data, 1, 0, false, 0};
            _Unwind_Backtrace(&step, &again);
        }
    }
}

bool find_module_range(u64 address, ModuleRange& range) noexcept
{
    dl_find_object found;
    if (_dl_find_object(reinterpret_cast<void*>(address), &found) != 0) {
        return false;
    }
    range.base = found.dlfo_link_map->l_addr;
    range.start = reinterpret_cast<u64>(found.dlfo_map_start);
    range.end = reinterpret_cast<u64>(found.dlfo_map_end);
    return true;
}

bool describe_module(u64 address, CrashModule& module) noexcept
{
    dl_find_object found;
    if (_dl_find_object(reinterpret_cast<void*>(address), &found) != 0) {
        return false;
    }
    const link_map* map = found.dlfo_link_map;
    module.base = map->l_addr;
    module.build_id_size = read_build_id(map, module.build_id);
    if (!is_executable(map)) {
        copy_path(module.path, map->l_name);
    } else {
        // The executable: the loader keeps no name for it.
        const ssize_t length = readlink("/proc/self/exe", module.path, CrashModule::kMaxPathSize - 1);
        module.path[length > 0 ? length : 0] = 0;
    }
    return true;
}

void write_stderr(const char* text, usize length) noexcept
{
    const int saved_errno = errno;
    while (length > 0) {
        const ssize_t written = write(STDERR_FILENO, text, length);
        if (written < 0 && errno == EINTR) {
            continue;
        }
        if (written <= 0) {
            break;
        }
        text += written;
        length -= static_cast<usize>(written);
    }
    errno = saved_errno;
}

}  // namespace ge::os::detail

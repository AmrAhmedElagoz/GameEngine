// Stack walks and module lookup on Windows (F5.14). See src/stack/StackTraceDetail.h.
//
// The walk is RtlVirtualUnwind over the .pdata tables, bounded by the stack limits in
// the TIB, which the fiber switch keeps right. RtlCaptureStackBackTrace has no such
// bound: under Wine it ran past the end of a fiber's stack, whose fcontext entry has
// no unwind data. Modules are found in the loader's list without the loader lock
// (GetModuleFileName takes it, and a crash may happen while another thread holds it).

#include <windows.h>
#include <winternl.h>

#include <cstring>

#include "ge/base/Compiler.h"
#include "stack/StackTraceDetail.h"

namespace ge::os::detail {
namespace {

// Image size from the PE header; 0 if the header does not look like one.
u64 image_size(u64 base)
{
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) {
        return 0;
    }
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + static_cast<u64>(dos->e_lfanew));
    return nt->Signature == IMAGE_NT_SIGNATURE ? nt->OptionalHeader.SizeOfImage : 0;
}

// The PDB's GUID and age, from the CodeView record of the debug directory.
u8 read_build_id(u64 base, u8* out)
{
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + static_cast<u64>(dos->e_lfanew));
    const IMAGE_DATA_DIRECTORY& directory = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_DEBUG];
    const auto* entries = reinterpret_cast<const IMAGE_DEBUG_DIRECTORY*>(base + directory.VirtualAddress);
    for (u32 i = 0; i < directory.Size / sizeof(IMAGE_DEBUG_DIRECTORY); ++i) {
        if (entries[i].Type != IMAGE_DEBUG_TYPE_CODEVIEW || entries[i].AddressOfRawData == 0
            || entries[i].SizeOfData < 24) {
            continue;
        }
        const auto* record = reinterpret_cast<const u8*>(base + entries[i].AddressOfRawData);
        if (std::memcmp(record, "RSDS", 4) == 0) {
            std::memcpy(out, record + 4, 20);  // GUID, then age
            return 20;
        }
    }
    return 0;
}

// UTF-16 to UTF-8, cut off at a whole character if it does not fit.
void copy_path(char* out, const wchar_t* path, usize length)
{
    usize written = 0;
    for (usize i = 0; i < length; ++i) {
        u32 code = path[i];
        if (code >= 0xD800 && code < 0xDC00 && i + 1 < length && path[i + 1] >= 0xDC00 && path[i + 1] < 0xE000) {
            code = 0x10000 + ((code - 0xD800) << 10) + (static_cast<u32>(path[i + 1]) - 0xDC00);
            ++i;
        }
        char bytes[4];
        usize size = 0;
        if (code < 0x80) {
            bytes[size++] = static_cast<char>(code);
        } else if (code < 0x800) {
            bytes[size++] = static_cast<char>(0xC0 | (code >> 6));
            bytes[size++] = static_cast<char>(0x80 | (code & 0x3F));
        } else if (code < 0x10000) {
            bytes[size++] = static_cast<char>(0xE0 | (code >> 12));
            bytes[size++] = static_cast<char>(0x80 | ((code >> 6) & 0x3F));
            bytes[size++] = static_cast<char>(0x80 | (code & 0x3F));
        } else {
            bytes[size++] = static_cast<char>(0xF0 | (code >> 18));
            bytes[size++] = static_cast<char>(0x80 | ((code >> 12) & 0x3F));
            bytes[size++] = static_cast<char>(0x80 | ((code >> 6) & 0x3F));
            bytes[size++] = static_cast<char>(0x80 | (code & 0x3F));
        }
        if (written + size >= CrashModule::kMaxPathSize) {
            break;
        }
        std::memcpy(out + written, bytes, size);
        written += size;
    }
    out[written] = 0;
}

// The loader's entry for the module that contains address, or null. Reads the list
// without its lock: a module loaded or unloaded at this moment may be missed.
const LDR_DATA_TABLE_ENTRY* find_entry(u64 address, u64& base, u64& size)
{
    const PEB* peb = NtCurrentTeb()->ProcessEnvironmentBlock;
    if (peb == nullptr || peb->Ldr == nullptr) {
        return nullptr;
    }
    const LIST_ENTRY* head = &peb->Ldr->InMemoryOrderModuleList;
    u32 guard = 0;  // a list that changes under us must not loop forever
    for (const LIST_ENTRY* link = head->Flink; link != head && link != nullptr && guard < 65536;
         link = link->Flink, ++guard) {
        const auto* entry = CONTAINING_RECORD(link, LDR_DATA_TABLE_ENTRY, InMemoryOrderLinks);
        const u64 entry_base = reinterpret_cast<u64>(entry->DllBase);
        if (entry_base == 0 || address < entry_base) {
            continue;
        }
        const u64 entry_size = image_size(entry_base);
        if (address - entry_base < entry_size) {
            base = entry_base;
            size = entry_size;
            return entry;
        }
    }
    return nullptr;
}

}  // namespace

GE_NOINLINE void walk_stack(const void* context, u32 skip, FrameVisitor visit, void* user_data) noexcept
{
    CONTEXT registers;
    bool exact = false;  // the first address faulted; the others are return addresses
    if (context != nullptr) {
        registers = *static_cast<const EXCEPTION_POINTERS*>(context)->ContextRecord;
        exact = true;
        skip = 0;
    } else {
        RtlCaptureContext(&registers);
        skip += 1;  // this function
    }
    const auto* tib = reinterpret_cast<const NT_TIB*>(NtCurrentTeb());
    const u64 low = reinterpret_cast<u64>(tib->StackLimit);
    const u64 high = reinterpret_cast<u64>(tib->StackBase);

    while (registers.Rip != 0 && registers.Rsp >= low && registers.Rsp < high) {
        const u64 address = registers.Rip;
        const u64 stack_pointer = registers.Rsp;
        if (skip > 0) {
            --skip;
        } else if (!visit(user_data, address)) {
            return;
        }
        // A return address can lie just past the end of the function that called,
        // after a call to a function that does not return.
        DWORD64 image_base = 0;
        PRUNTIME_FUNCTION function = RtlLookupFunctionEntry(exact ? address : address - 1, &image_base, nullptr);
        if (function != nullptr) {
            void* handler_data = nullptr;
            DWORD64 establisher_frame = 0;
            RtlVirtualUnwind(UNW_FLAG_NHANDLER, image_base, address, function, &registers, &handler_data,
                             &establisher_frame, nullptr);
        } else {
            // No unwind data: a leaf function, whose return address is on top of the
            // stack, but only as the first frame and inside a module. Anything else is
            // code without unwind data, such as a fiber's entry: the end of the walk.
            u64 base = 0;
            u64 size = 0;
            if (!exact || find_entry(address, base, size) == nullptr) {
                return;
            }
            registers.Rip = *reinterpret_cast<const DWORD64*>(registers.Rsp);
            registers.Rsp += 8;
        }
        if (registers.Rsp <= stack_pointer) {
            return;  // the stack pointer must move outward
        }
        exact = false;
    }
}

bool find_module_range(u64 address, ModuleRange& range) noexcept
{
    u64 base = 0;
    u64 size = 0;
    if (find_entry(address, base, size) == nullptr) {
        return false;
    }
    range = {base, base, base + size};
    return true;
}

bool describe_module(u64 address, CrashModule& module) noexcept
{
    u64 base = 0;
    u64 size = 0;
    const LDR_DATA_TABLE_ENTRY* entry = find_entry(address, base, size);
    if (entry == nullptr) {
        return false;
    }
    module.base = base;
    module.build_id_size = read_build_id(base, module.build_id);
    copy_path(module.path, entry->FullDllName.Buffer, entry->FullDllName.Length / sizeof(wchar_t));
    return true;
}

void write_stderr(const char* text, usize length) noexcept
{
    const HANDLE error = GetStdHandle(STD_ERROR_HANDLE);
    while (length > 0 && error != nullptr && error != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        const DWORD chunk = length < 0x10000000 ? static_cast<DWORD>(length) : 0x10000000;
        if (!WriteFile(error, text, chunk, &written, nullptr) || written == 0) {
            break;
        }
        text += written;
        length -= written;
    }
}

}  // namespace ge::os::detail

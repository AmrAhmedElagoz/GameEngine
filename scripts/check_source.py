#!/usr/bin/env python3
"""Check the engine's source rules (F0.9; D19, D24, R18).

Scans .h and .cpp files and fails on any of these:

  D19     base's core public headers (include/ and abi/*/include/) include only
          <cstddef> <cstdint> <cstring> <type_traits> <new> <initializer_list>
          <limits> <atomic> <fmt/base.h> <tracy/TracyC.h> (R17) and engine
          headers, written "ge/...". An opt-in heavy header (HashMap.h) may add
          its own list; a core header never includes an opt-in one.
  base    no OS or SDL header and no OS macro (_WIN32, __linux__, ...) in any
          base file: base stays OS-free. One exception, R18: the D10 CPU check,
          baseline/cpu_check.cpp, which reports with LoadLibraryA/MessageBoxA.
  os      os's public headers (include/ge/os/) include no OS or SDL header and
          name no OS or SDL type (HANDLE, DWORD, pthread_t, SDL_Window, ...).
          OS macros are allowed there: a layout may differ per OS.
  D24     no locale-dependent function in product code (engine/, editor/,
          tools/, apps/, plugins/, samples/): <cctype> and <cwctype>
          classification and case mapping, ato*/strto*/wcsto*, the scanf family,
          setlocale and friends, std::sto*/to_string, std::locale, and a
          printf-family call whose literal format has a floating-point
          conversion (%f %e %g %a). Use std::from_chars/std::to_chars or {fmt}.
          Tests are not product code and are not scanned.

Comments and string literals are ignored (an include's own path excepted).
Output: one "path:line: [rule] message" per finding. Exit 0 when clean, 1 on a
finding, 2 on a setup error. --self-test checks that every rule fires on known
bad code and stays quiet on good code. Standard library only, Python 3.10+ (D18).
"""

import argparse
import re
import sys
from dataclasses import dataclass
from pathlib import Path, PurePosixPath

ROOT = Path(__file__).resolve().parent.parent
SOURCE_SUFFIXES = {".h", ".hpp", ".inl", ".c", ".cpp"}

# --- the rules' data ----------------------------------------------------------------

BASE = "engine/core/base/"
OS_PUBLIC = "engine/platform/os/include/ge/os/"
PRODUCT_DIRS = ("engine/", "editor/", "tools/", "apps/", "plugins/", "samples/")

# D19: what a core public header of base may include (besides "ge/...").
CORE_INCLUDES = {
    "cstddef", "cstdint", "cstring", "type_traits", "new", "initializer_list",
    "limits", "atomic", "fmt/base.h", "tracy/TracyC.h",
}
# Opt-in heavy headers (D19) and what each may add. HashMap.h (F3.3, D6) is
# included only where a hash container is used.
OPT_IN = {
    "ge/base/HashMap.h": {"ankerl/unordered_dense.h", "algorithm", "concepts", "utility"},
}

# R18: the one base file that may use OS headers and macros.
BASE_OS_EXCEPTIONS = {"engine/core/base/baseline/cpu_check.cpp"}

OS_MACROS = re.compile(
    r"\b(_WIN32|_WIN64|__CYGWIN__|__MINGW32__|__MINGW64__|__linux__|__linux|__gnu_linux__|"
    r"__unix__|__unix|__APPLE__|__MACH__|__ANDROID__|__FreeBSD__|GE_PLATFORM_[A-Z0-9_]+)\b")

# OS and SDL headers: Windows, POSIX and Linux system headers, SDL.
OS_HEADERS = re.compile(
    r"^(windows\.h|winbase\.h|winnt\.h|windef\.h|winuser\.h|winsock2?\.h|ws2tcpip\.h|"
    r"processthreadsapi\.h|synchapi\.h|memoryapi\.h|sysinfoapi\.h|handleapi\.h|"
    r"dbghelp\.h|psapi\.h|shlobj\.h|objbase\.h|combaseapi\.h|io\.h|direct\.h|process\.h|"
    r"unistd\.h|pthread\.h|sched\.h|semaphore\.h|dlfcn\.h|fcntl\.h|poll\.h|termios\.h|"
    r"ucontext\.h|execinfo\.h|link\.h|elf\.h|dirent\.h|syscall\.h|"
    r"(sys|linux|asm|bits|netinet|arpa)/.+|SDL\d*/.+|SDL\.h)$")

# Types an os public header must not name. SDL: anything SDL_*.
OS_TYPES = re.compile(
    r"\b(HANDLE|HMODULE|HINSTANCE|HWND|HDC|HKEY|HRESULT|DWORD|DWORD_PTR|DWORD64|WORD|BYTE|BOOL|"
    r"UINT|ULONG|ULONG_PTR|LONG|LONG_PTR|LONGLONG|ULONGLONG|SIZE_T|SSIZE_T|WCHAR|TCHAR|"
    r"LPVOID|LPCVOID|LPSTR|LPCSTR|LPWSTR|LPCWSTR|LARGE_INTEGER|ULARGE_INTEGER|FILETIME|"
    r"CRITICAL_SECTION|SRWLOCK|CONDITION_VARIABLE|OVERLAPPED|SYSTEM_INFO|"
    r"EXCEPTION_POINTERS|EXCEPTION_RECORD|LPTHREAD_START_ROUTINE|SECURITY_ATTRIBUTES|"
    r"pthread_t|pthread_attr_t|pthread_mutex_t|pthread_cond_t|pthread_key_t|pthread_once_t|"
    r"pid_t|uid_t|gid_t|off_t|off64_t|ssize_t|mode_t|cpu_set_t|sem_t|sigset_t|siginfo_t|"
    r"stack_t|ucontext_t|mcontext_t|Dl_info|"
    r"SDL_\w+)\b")

# D24: locale-dependent functions. Called bare, as std::name or as ::name; a member
# call (x.name(), p->name()) or another namespace's function (ge::name) is fine.
BANNED_FUNCTIONS = {
    # <cctype>, <cwctype>: classification and case mapping
    "isalnum", "isalpha", "isblank", "iscntrl", "isdigit", "isgraph", "islower",
    "isprint", "ispunct", "isspace", "isupper", "isxdigit", "tolower", "toupper",
    "iswalnum", "iswalpha", "iswblank", "iswcntrl", "iswdigit", "iswgraph", "iswlower",
    "iswprint", "iswpunct", "iswspace", "iswupper", "iswxdigit", "iswctype",
    "towlower", "towupper", "towctrans",
    # number parsing (the C standard lets other locales accept other forms)
    "atof", "atoi", "atol", "atoll",
    "strtod", "strtof", "strtold", "strtol", "strtoll", "strtoul", "strtoull",
    "strtoimax", "strtoumax",
    "wcstod", "wcstof", "wcstold", "wcstol", "wcstoll", "wcstoul", "wcstoull",
    "stod", "stof", "stold", "stoi", "stol", "stoll", "stoul", "stoull",
    "to_string", "to_wstring",
    # the scanf family
    "scanf", "fscanf", "sscanf", "vscanf", "vfscanf", "vsscanf",
    "wscanf", "fwscanf", "swscanf",
    # locale state and locale-aware text
    "setlocale", "localeconv", "newlocale", "uselocale", "strcoll", "strxfrm",
    "wcscoll", "wcsxfrm", "strftime", "wcsftime",
}
# Allowed for now, per file: the functions and why. Each entry is a to-do; the scan
# reports an entry that no longer matches anything, so the list cannot go stale.
D24_ALLOWED = {
    # Integers from /proc and /sys text; to move to std::from_chars (os/KT.md).
    "engine/platform/os/src/linux/SystemInfo.cpp": {"strtoll", "strtoul", "strtoull"},
}
BANNED_TYPES = re.compile(r"\bstd::(locale|use_facet|has_facet|ctype|numpunct|moneypunct|collate)\b")
PRINTF_FAMILY = re.compile(r"(?<![\w.>:])(?:std::|::)?(v?s?n?printf|v?fprintf|v?sw?printf|v?fwprintf|wprintf)\s*\(")
FLOAT_CONVERSION = re.compile(r"%[-+ #0]*(\d+|\*)?(\.(\d+|\*))?(L)?[fFeEgGaA]")

INCLUDE = re.compile(r'^[ \t]*#[ \t]*include[ \t]*([<"])([^>"\n]+)[>"]', re.M)
IDENTIFIER_CALL = re.compile(r"\b([A-Za-z_]\w*)\s*\(")


@dataclass(frozen=True)
class Finding:
    path: str
    line: int
    rule: str
    message: str

    def __str__(self):
        return f"{self.path}:{self.line}: [{self.rule}] {self.message}"


# --- reading C++ ------------------------------------------------------------------------

def split_code(text):
    """Two copies of text with every character's line kept: without comments
    (string literals intact, for include paths), and without comments or literals."""
    no_comments, blank = [], []
    i, n = 0, len(text)

    def put(chars, kind):
        spaces = "".join(ch if ch == "\n" else " " for ch in chars)
        no_comments.append(spaces if kind == "comment" else chars)
        blank.append(chars if kind == "code" else spaces)

    while i < n:
        c = text[i]
        if text.startswith("//", i):
            end = text.find("\n", i)
            end = n if end == -1 else end
            put(text[i:end], "comment")
            i = end
        elif text.startswith("/*", i):
            end = text.find("*/", i + 2)
            end = n if end == -1 else end + 2
            put(text[i:end], "comment")
            i = end
        elif c == '"' or c == "'":
            # A ' after a digit or letter is a digit separator (1'000), not a literal.
            if c == "'" and i > 0 and (text[i - 1].isalnum() or text[i - 1] == "_"):
                put(c, "code")
                i += 1
                continue
            raw = re.match(r'R"([^ ()\\\t\n]{0,16})\(', text[i - 1:i + 18]) if c == '"' and i > 0 and text[i - 1] == "R" else None
            if raw:
                end = text.find(")" + raw.group(1) + '"', i)
                end = n if end == -1 else end + len(raw.group(1)) + 2
            else:
                end = i + 1
                while end < n and text[end] != c and text[end] != "\n":
                    end += 2 if text[end] == "\\" else 1
                end = min(end + 1, n)
            put(text[i:end], "literal")
            i = end
        else:
            j = i
            while j < n and text[j] not in "/\"'":
                j += 1
            if j == i:
                j = i + 1
            put(text[i:j], "code")
            i = j
    return "".join(no_comments), "".join(blank)


def line_of(text, pos):
    return text.count("\n", 0, pos) + 1


# --- the rules ----------------------------------------------------------------------------

def base_public_header(rel):
    """The include name ("ge/base/X.h") of a base public header, or None."""
    p = PurePosixPath(rel)
    parts = p.parts
    if not rel.startswith(BASE) or p.suffix not in (".h", ".hpp"):
        return None
    tail = parts[3:]                       # after engine/core/base
    if tail[:1] == ("include",):
        return "/".join(tail[1:])
    if len(tail) >= 3 and tail[0] == "abi" and tail[2] == "include":
        return "/".join(tail[3:])
    return None


used_allowances = set()


def check_file(rel, text):
    findings = []
    code, blank = split_code(text)
    includes = [(m.group(1), m.group(2).strip(), line_of(code, m.start())) for m in INCLUDE.finditer(code)]

    header = base_public_header(rel)
    if header is not None:
        allowed = CORE_INCLUDES | OPT_IN.get(header, set())
        for kind, name, line in includes:
            if kind == "<" and name not in allowed:
                findings.append(Finding(rel, line, "D19", f"<{name}> is not allowed in a base public header"
                                        + ("" if header in OPT_IN else " (core set only)")))
            elif kind == '"' and not name.startswith("ge/"):
                findings.append(Finding(rel, line, "D19", f'"{name}": engine headers are included as "ge/..."'))
            elif header not in OPT_IN and name in OPT_IN:
                findings.append(Finding(rel, line, "D19", f"core header includes the opt-in heavy header {name}"))

    if rel.startswith(BASE) and rel not in BASE_OS_EXCEPTIONS:
        for kind, name, line in includes:
            if OS_HEADERS.match(name):
                findings.append(Finding(rel, line, "base", f"<{name}>: base includes no OS or SDL header"))
        for m in OS_MACROS.finditer(blank):
            findings.append(Finding(rel, line_of(blank, m.start()), "base",
                                    f"{m.group(1)}: base uses no OS macro"))

    if rel.startswith(OS_PUBLIC):
        for kind, name, line in includes:
            if OS_HEADERS.match(name):
                findings.append(Finding(rel, line, "os", f"<{name}>: os public headers include no OS or SDL header"))
        for m in OS_TYPES.finditer(blank):
            findings.append(Finding(rel, line_of(blank, m.start()), "os",
                                    f"{m.group(1)}: os public headers name no OS or SDL type"))

    if rel.startswith(PRODUCT_DIRS):
        for m in IDENTIFIER_CALL.finditer(blank):
            name = m.group(1)
            if name not in BANNED_FUNCTIONS:
                continue
            before = blank[max(0, m.start() - 64):m.start()].rstrip()
            if before.endswith((".", "->")):
                continue                    # a member function
            if before.endswith("::"):
                qualifier = re.search(r"(\w*)::$", before).group(1)
                if qualifier not in ("", "std"):
                    continue                # ge::isdigit and the like
            if name in D24_ALLOWED.get(rel, ()):
                used_allowances.add((rel, name))
                continue
            findings.append(Finding(rel, line_of(blank, m.start()), "D24",
                                    f"{name}() depends on the locale: use std::from_chars/std::to_chars or {{fmt}}"))
        for m in BANNED_TYPES.finditer(blank):
            findings.append(Finding(rel, line_of(blank, m.start()), "D24", f"{m.group(0)}: no locales in engine code"))
        for m in PRINTF_FAMILY.finditer(blank):
            # The call's first string literal, from the copy that keeps literals.
            literal = re.match(r'[^;"]*"((?:[^"\\\n]|\\.)*)"', code[m.end():m.end() + 400])
            if literal and FLOAT_CONVERSION.search(literal.group(1).replace("%%", "")):
                findings.append(Finding(rel, line_of(blank, m.start()), "D24",
                                        f"{m.group(1)}() with a floating-point conversion depends on the locale: "
                                        "use {fmt} or std::to_chars"))
    return findings


# --- scanning -------------------------------------------------------------------------------

def scanned_files(root):
    for top in sorted({d.split("/")[0] for d in PRODUCT_DIRS}):
        folder = root / top
        if not folder.is_dir():
            continue
        for path in sorted(folder.rglob("*")):
            if path.suffix in SOURCE_SUFFIXES and path.is_file():
                yield path.relative_to(root).as_posix(), path


def scan(root):
    findings, count = [], 0
    for rel, path in scanned_files(root):
        try:
            text = path.read_text(encoding="utf-8")
        except UnicodeDecodeError:
            findings.append(Finding(rel, 1, "D24", "not valid UTF-8"))
            continue
        count += 1
        findings.extend(check_file(rel, text))
    for rel, names in sorted(D24_ALLOWED.items()):
        for name in sorted(names - {n for r, n in used_allowances if r == rel}):
            findings.append(Finding(rel, 1, "D24", f"{name}() is allowed here (D24_ALLOWED) but no longer used: "
                                                   "remove the entry"))
    return findings, count


# --- self-test ------------------------------------------------------------------------------

SELF_TEST = [
    # (path, source, rules expected, in order of appearance)
    ("engine/core/base/include/ge/base/Good.h",
     '#pragma once\n#include <cstddef>\n#include "ge/base/Types.h"\n// #include <vector>\n'
     'const char* s = "#include <string>";\n', []),
    ("engine/core/base/include/ge/base/Bad.h",
     '#include <vector>\n#include "Local.h"\n#include "ge/base/HashMap.h"\n', ["D19", "D19", "D19"]),
    ("engine/core/base/include/ge/base/HashMap.h",
     "#include <ankerl/unordered_dense.h>\n#include <algorithm>\n#include <string>\n", ["D19"]),
    ("engine/core/base/abi/sysv/include/ge/base/detail/X.h", "#include <thread>\n", ["D19"]),
    ("engine/core/base/src/x/Y.cpp",
     "#include <windows.h>\n#if defined(__linux__) || GE_PLATFORM_X\n#endif\n/* _WIN32 */\n",
     ["base", "base", "base"]),
    ("engine/core/base/baseline/cpu_check.cpp", "#include <windows.h>\n#ifdef _WIN32\n#endif\n", []),
    ("engine/platform/os/include/ge/os/Bad.h",
     "#include <pthread.h>\n#if defined(_WIN32)\nHANDLE h;\n#endif\n// DWORD in a comment\nSDL_Window* w;\n",
     ["os", "os", "os"]),
    ("engine/platform/os/src/linux/Ok.cpp", "#include <pthread.h>\nHANDLE h;\n", []),
    ("engine/core/jobs/src/Parse.cpp",
     "int a = std::atoi(s);\nbool b = isdigit(c);\ndouble d = ::strtod(s, nullptr);\n"
     "bool e = ge::isdigit(c);\nauto f = text.tolower();\nint g = p->stoi();\n"
     "std::locale loc;\nstd::snprintf(buf, n, \"%.3f\", x);\nstd::snprintf(buf, n, \"%d %s %%f\", i, s);\n"
     "int h = 1'000'000;\nconst char* t = \"isdigit(\";\n",
     ["D24", "D24", "D24", "D24", "D24"]),
    ("engine/platform/os/src/linux/SystemInfo.cpp",
     "long x = std::strtoll(s, &e, 10);\ndouble y = std::strtod(s, nullptr);\n", ["D24"]),
    ("tests/unit/base/x_test.cpp", "double d = std::strtod(s, nullptr);\n", []),
    ("engine/core/jobs/src/Raw.cpp", 'const char* r = R"x(atoi( "quoted" )x";\nint z = atoi(s);\n', ["D24"]),
]


def self_test():
    failures = 0
    for rel, source, expected in SELF_TEST:
        got = [f.rule for f in check_file(rel, source)]
        if got != expected:
            failures += 1
            print(f"FAIL self-test {rel}: expected {expected}, got:")
            for f in check_file(rel, source):
                print(f"    {f}")
    print(f"self-test: {len(SELF_TEST) - failures} of {len(SELF_TEST)} cases pass")
    return 1 if failures else 0


def main(argv=None):
    ap = argparse.ArgumentParser(
        description="Check the engine's source rules: D19 header policy, OS-free base, "
                    "OS-free os public headers, no locale-dependent functions (D24).",
        epilog="Exit 0 when clean, 1 on a finding, 2 on a setup error.")
    ap.add_argument("--root", type=Path, default=ROOT, help="repository root (default: this script's)")
    ap.add_argument("--self-test", action="store_true",
                    help="check that each rule fires on known bad code, then exit")
    a = ap.parse_args(argv)
    if a.self_test:
        return self_test()
    root = a.root.resolve()
    if not (root / BASE).is_dir():
        print(f"error: {root} has no {BASE}", file=sys.stderr)
        return 2
    findings, count = scan(root)
    for f in findings:
        print(f)
    rules = sorted({f.rule for f in findings})
    if findings:
        print(f"{len(findings)} finding(s) in {count} files ({', '.join(rules)})")
        return 1
    allowed = sum(len(v) for v in D24_ALLOWED.values())
    print(f"ok: {count} files, no findings (D19, base, os, D24; {allowed} D24 allowance(s) still in use)")
    return 0


if __name__ == "__main__":
    sys.exit(main())

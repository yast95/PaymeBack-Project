#!/usr/bin/env python3
"""Parse analysis/deps.txt and optional emit loader/missing_syms.c.

Python 3 standard library only. Every shim and trampoline is driven by the
NEEDED libraries and UND symbols recorded by scripts/extract_local.ps1.
When analysis/deps.txt does not exist yet, a valid empty inventory is written.
"""

from __future__ import annotations

import argparse
import json
import re
import sys
from pathlib import Path
from typing import Dict, Iterable, List, Optional, Sequence, Set, Tuple

FAMILY_NAMES: Tuple[str, ...] = (
    "libc/libm",
    "liblog",
    "JNI",
    "libandroid",
    "EGL/GLES",
    "Vulkan",
    "AAudio/OpenSLES",
    "cxx_mangled",
    "other",
)

NEEDED_RE = re.compile(r"\(NEEDED\).*Shared library:\s*\[([^\]]+)\]")
UND_ROW_RE = re.compile(
    r"^\s*\d+:\s+\S+\s+\S+\s+(?P<type>[A-Za-z_]+)\s+\S+\s+\S+\s+UND\s+(?P<name>\S+)"
)
SHIM_SYMBOL_RE = re.compile(r'PB_SHIM_SYMBOL\(\s*"([^"]+)"')

LIB_MAP: Dict[str, str] = {
    "libc.so": "libc/libm",
    "libm.so": "libc/libm",
    "libdl.so": "libc/libm",
    "liblog.so": "liblog",
    "libnativehelper.so": "JNI",
    "libandroid.so": "libandroid",
    "libEGL.so": "EGL/GLES",
    "libGLESv1_CM.so": "EGL/GLES",
    "libGLESv2.so": "EGL/GLES",
    "libGLESv3.so": "EGL/GLES",
    "libvulkan.so": "Vulkan",
    "libaaudio.so": "AAudio/OpenSLES",
    "libOpenSLES.so": "AAudio/OpenSLES",
    "libc++_shared.so": "cxx_mangled",
    "libc++abi.so": "cxx_mangled",
    "libstdc++.so": "cxx_mangled",
}

LIBC_PREFIXES: Tuple[str, ...] = (
    "pthread_",
    "__pthread_",
    "__cxa_",
    "__gxx_",
    "__system_property_",
    "__ctype_",
    "__mem",
    "__str",
    "__vsn",
    "__sprintf",
    "__snprintf",
    "__open",
    "__read",
    "__write",
    "__stack_chk",
    "__errno",
    "__assert",
    "__register_atfork",
    "__sF",
    "__sched_",
    "__libc_",
    "arc4random",
    "dl_iterate_phdr",
    "dladdr",
    "dlopen",
    "dlsym",
    "dlclose",
    "wcs",
    "wcrtomb",
    "wctob",
    "wmem",
    "mbs",
    "mbr",
    "btowc",
    "isw",
    "tow",
    "strto",
    "wcsto",
    "localeconv",
    "newlocale",
    "freelocale",
    "uselocale",
    "mall",
    "sem_",
    "sig",
    "sched_",
    "clock_",
    "gettimeofday",
    "getpagesize",
    "getauxval",
    "getpid",
    "getppid",
    "gettid",
    "getrlimit",
    "setrlimit",
    "getaddrinfo",
    "freeaddrinfo",
    "gethost",
    "strerror",
    "strsignal",
    "strftime",
    "strxfrm",
    "strcoll",
    "wcsxfrm",
    "wcscoll",
    "sysconf",
    "syscall",
    "sysinfo",
    "syslog",
    "openlog",
    "closelog",
    "prctl",
    "ptrace",
    "madvise",
    "mmap",
    "mprotect",
    "mremap",
    "msync",
    "munmap",
    "posix_",
    "eventfd",
    "funopen",
    "open_memstream",
    "fmemopen",
    "fork",
    "waitpid",
    "connect",
    "socket",
    "send",
    "recv",
    "setsockopt",
    "select",
    "pipe",
    "dup",
    "fcntl",
    "flock",
    "ioctl",
    "uname",
    "clone",
    "nanosleep",
    "usleep",
    "sleep",
    "alarm",
    "kill",
    "raise",
    "abort",
    "exit",
    "_exit",
    "longjmp",
    "setjmp",
    "qsort",
    "bsearch",
    "rand",
    "srand",
    "atoi",
    "atoll",
    "strtol",
    "strtoul",
    "strtoll",
    "strtoull",
    "strtod",
    "strtof",
    "strtold",
    "snprintf",
    "sprintf",
    "sscanf",
    "vsnprintf",
    "vsscanf",
    "vfprintf",
    "vasprintf",
    "fprintf",
    "printf",
    "fopen",
    "fdopen",
    "fclose",
    "fread",
    "fwrite",
    "fseek",
    "fseeko",
    "ftell",
    "ftello",
    "fgets",
    "fputc",
    "fflush",
    "feof",
    "ferror",
    "fileno",
    "freopen",
    "rewind",
    "remove",
    "rename",
    "unlink",
    "truncate",
    "ftruncate",
    "lseek",
    "pread",
    "pwrite",
    "read",
    "write",
    "readv",
    "writev",
    "close",
    "open",
    "access",
    "stat",
    "lstat",
    "fstat",
    "mkdir",
    "opendir",
    "readdir",
    "closedir",
    "readlink",
    "getenv",
    "setenv",
    "unsetenv",
    "locale",
    "setlocale",
    "time",
    "localtime",
    "gmtime",
    "strdup",
    "strndup",
    "strlen",
    "strnlen",
    "strcmp",
    "strncmp",
    "strcpy",
    "strncpy",
    "strcat",
    "strncat",
    "strchr",
    "strrchr",
    "strstr",
    "strspn",
    "strcspn",
    "strpbrk",
    "strcmp",
    "memchr",
    "memcmp",
    "memcpy",
    "memmove",
    "memset",
    "malloc",
    "calloc",
    "realloc",
    "free",
    "isdigit",
    "islower",
    "isupper",
    "isxdigit",
    "isspace",
    "tolower",
    "toupper",
)

DOUBLE_FUNCTIONS: Set[str] = {
    "acos", "acosh", "asin", "asinh", "atan", "atan2", "atanh", "cbrt",
    "ceil", "copysign", "cos", "cosh", "erf", "erfc", "exp", "exp2",
    "expm1", "fabs", "fdim", "floor", "fma", "fmax", "fmin", "fmod",
    "frexp", "hypot", "ilogb", "ldexp", "lgamma", "log", "log10", "log1p",
    "log2", "logb", "modf", "nan", "nearbyint", "nextafter", "nexttoward",
    "pow", "remainder", "remquo", "rint", "round", "scalbln", "scalbn",
    "sin", "sinh", "sqrt", "tan", "tanh", "tgamma", "trunc", "strtod",
    "strtold", "wcstod", "wcstold",
}

FLOAT_FUNCTIONS: Set[str] = {
    "acosf", "acoshf", "asinf", "asinhf", "atan2f", "atanf", "atanhf",
    "cbrtf", "ceilf", "copysignf", "cosf", "coshf", "erff", "erfcf",
    "exp2f", "expf", "expm1f", "fabsf", "fdimf", "floorf", "fmaf", "fmaxf",
    "fminf", "fmodf", "frexpf", "hypotf", "ilogbf", "ldexpf", "lgammaf",
    "log10f", "log1pf", "log2f", "logbf", "logf", "modff", "nanf",
    "nearbyintf", "nextafterf", "powf", "remainderf", "remquof", "rintf",
    "roundf", "scalblnf", "scalbnf", "sinf", "sinhf", "sqrtf", "tanf",
    "tanhf", "tgammaf", "truncf", "strtof", "wcstof",
}


def classify_library(library: str) -> str:
    return LIB_MAP.get(library, "other")


def classify_symbol(name: str, version: Optional[str]) -> str:
    """Assign one deterministic family to an UND symbol."""
    if name.startswith("__android_log_"):
        return "liblog"
    if name.startswith("JNI_") or name.startswith("jni_"):
        return "JNI"
    if (
        name.startswith("_Z")
        or name.startswith("__cxa_")
        or name.startswith("__gxx_")
        or name.startswith("_Unwind_")
    ):
        return "cxx_mangled"
    if name.startswith("vk") and len(name) > 2 and name[2].isupper():
        return "Vulkan"
    if name.startswith("egl") and len(name) > 3 and name[3].isupper():
        return "EGL/GLES"
    if name.startswith("gl") and len(name) > 2 and name[2].isupper():
        return "EGL/GLES"
    if (
        name.startswith("AAudio")
        or name.startswith("SL")
        or name.startswith("slCreate")
        or name.startswith("slQuery")
    ):
        return "AAudio/OpenSLES"
    if name.startswith(
        (
            "AAsset",
            "ALooper",
            "AConfiguration",
            "ANative",
            "AInput",
            "AKeyEvent",
            "AMotionEvent",
            "ASensor",
            "AStorageManager",
            "AParcel",
            "AStatus",
            "AMedia",
            "AImage",
            "ASurface",
            "ACamera",
            "AUnity",
            "android_",
        )
    ):
        return "libandroid"
    if version in ("LIBC", "LIBM", "LIBDL"):
        return "libc/libm"
    if name in DOUBLE_FUNCTIONS or name in FLOAT_FUNCTIONS:
        return "libc/libm"
    if name.startswith(LIBC_PREFIXES):
        return "libc/libm"
    return "other"


def strip_version(raw_name: str) -> Tuple[str, Optional[str]]:
    """Split bionic version suffix such as __errno@LIBC."""
    if "@" in raw_name:
        name, version = raw_name.split("@", 1)
        version = version.lstrip("@")
        return name, version if version else None
    return raw_name, None


def parse_deps_text(text: str) -> Dict[str, object]:
    needed_set: Set[str] = set()
    und_symbols: Set[str] = set()
    needed_by: Dict[str, Set[str]] = {}
    symbol_versions: Dict[str, str] = {}
    symbol_types: Dict[str, Set[str]] = {}
    library_needed: Dict[str, Set[str]] = {}
    current_library = "unknown"

    for raw_line in text.splitlines():
        line = raw_line.rstrip("\r\n")
        library_match = re.match(r"^\[LIBRARY\s+([^\]]+)\]", line.strip())
        if library_match:
            current_library = library_match.group(1).strip()
            library_needed.setdefault(current_library, set())
            continue

        needed_match = NEEDED_RE.search(line)
        if needed_match:
            library = needed_match.group(1).strip()
            needed_set.add(library)
            needed_by.setdefault(library, set()).add(current_library)
            library_needed.setdefault(current_library, set()).add(library)
            continue

        symbol_match = UND_ROW_RE.match(line)
        if symbol_match:
            raw_symbol = symbol_match.group("name")
            symbol_type = symbol_match.group("type").upper()
            name, version = strip_version(raw_symbol)
            # Some readelf variants append a version index such as "(2)".
            if name.endswith(")") and "(" in name:
                name = name[: name.rfind("(")]
            if not name:
                continue
            und_symbols.add(name)
            if version is not None:
                symbol_versions.setdefault(name, version)
            symbol_types.setdefault(name, set()).add(symbol_type)

    final_types: Dict[str, str] = {}
    for name, types in symbol_types.items():
        if "FUNC" in types:
            final_types[name] = "FUNC"
        elif "OBJECT" in types:
            final_types[name] = "OBJECT"
        else:
            final_types[name] = sorted(types)[0] if types else "NOTYPE"

    return {
        "needed_libraries": sorted(needed_set),
        "needed_by": {k: sorted(v) for k, v in needed_by.items()},
        "und_symbols": sorted(und_symbols),
        "und_symbol_types": final_types,
        "symbol_versions": symbol_versions,
        "library_needed": {k: sorted(v) for k, v in library_needed.items()},
    }


def empty_inventory(deps_path: str) -> Dict[str, object]:
    families = {
        name: {"libraries": [], "symbols": []} for name in FAMILY_NAMES
    }
    return {
        "schema_version": 1,
        "deps_file": deps_path,
        "deps_present": False,
        "families": families,
        "needed_libraries": [],
        "und_symbols": [],
        "und_symbol_types": {},
        "summary": {
            "needed_count": 0,
            "und_count": 0,
            "family_counts": {name: 0 for name in FAMILY_NAMES},
        },
    }


def build_inventory(parsed: Dict[str, object], deps_label: str) -> Dict[str, object]:
    families: Dict[str, Dict[str, Set[str]]] = {
        name: {"libraries": set(), "symbols": set()} for name in FAMILY_NAMES
    }
    needed_libraries: List[str] = list(parsed["needed_libraries"])  # type: ignore[arg-type]
    und_symbols: List[str] = list(parsed["und_symbols"])  # type: ignore[arg-type]
    symbol_types: Dict[str, str] = dict(parsed["und_symbol_types"])  # type: ignore[arg-type]
    symbol_versions: Dict[str, str] = dict(parsed["symbol_versions"])  # type: ignore[arg-type]

    for library in needed_libraries:
        families[classify_library(library)]["libraries"].add(library)
    for symbol in und_symbols:
        family = classify_symbol(symbol, symbol_versions.get(symbol))
        families[family]["symbols"].add(symbol)

    serialized_families = {
        name: {
            "libraries": sorted(families[name]["libraries"]),
            "symbols": sorted(families[name]["symbols"]),
        }
        for name in FAMILY_NAMES
    }
    family_counts = {
        name: len(serialized_families[name]["symbols"]) for name in FAMILY_NAMES
    }
    return {
        "schema_version": 1,
        "deps_file": deps_label,
        "deps_present": True,
        "families": serialized_families,
        "needed_libraries": needed_libraries,
        "und_symbols": und_symbols,
        "und_symbol_types": {k: symbol_types[k] for k in sorted(symbol_types)},
        "library_needed_by": parsed["needed_by"],
        "summary": {
            "needed_count": len(needed_libraries),
            "und_count": len(und_symbols),
            "family_counts": family_counts,
        },
    }


def find_implemented_symbols(shims_dir: Path) -> List[str]:
    implemented: Set[str] = set()
    duplicates: Set[str] = set()
    if not shims_dir.is_dir():
        return []
    for source in sorted(shims_dir.glob("*.c")):
        text = source.read_text(encoding="utf-8")
        for line in text.splitlines():
            stripped = line.lstrip()
            if stripped.startswith("//") or stripped.startswith("*"):
                continue
            for match in SHIM_SYMBOL_RE.finditer(line):
                symbol = match.group(1)
                if symbol in implemented:
                    duplicates.add(symbol)
                implemented.add(symbol)
    if duplicates:
        raise ValueError(
            "duplicate PB_SHIM_SYMBOL entries: " + ", ".join(sorted(duplicates))
        )
    return sorted(implemented)


def _c_escape(symbol: str) -> str:
    return symbol.replace("\\", "\\\\").replace('"', '\\"')


def generate_missing_syms(
    symbols: Sequence[str],
    symbol_types: Dict[str, str],
    implemented: Sequence[str],
) -> str:
    implemented_set = set(implemented)
    missing = [s for s in sorted(set(symbols)) if s not in implemented_set]
    ident_re = re.compile(r"^[A-Za-z_][A-Za-z0-9_]*$")
    for symbol in missing:
        if not ident_re.match(symbol):
            raise ValueError(f"symbol name is not a valid identifier: {symbol!r}")

    rows: List[Tuple[str, str, str]] = []
    for index, symbol in enumerate(missing, start=1):
        ident = f"{index:04d}"
        if symbol_types.get(symbol) == "OBJECT":
            kind = "OBJECT"
        elif symbol in FLOAT_FUNCTIONS:
            kind = "FLOAT"
        elif symbol in DOUBLE_FUNCTIONS:
            kind = "DOUBLE"
        else:
            kind = "INT"
        rows.append((kind, ident, symbol))

    lines: List[str] = []
    lines.append("/* AUTO-GENERATED by tools/parse_deps.py --emit-trampolines. */")
    lines.append("/* Do not edit by hand; regenerate from analysis/deps.txt. */")
    lines.append("/*")
    lines.append(" * Neutral return policy:")
    lines.append(" *   INT    -> uintptr_t 0 (NULL for pointer returns, 0 for integers)")
    lines.append(" *   FLOAT  -> 0.0f")
    lines.append(" *   DOUBLE -> 0.0")
    lines.append(" *   OBJECT -> 4096 bytes of zeroed, 16-byte-aligned storage (logged once")
    lines.append(" *             when the loader registers this table)")
    lines.append(" * Every callable trampoline logs \"[UNIMPL] <symbol_name>\" through")
    lines.append(" * pb_log_write, which writes to stderr and paymeback.log.")
    lines.append(" */")
    lines.append("")
    lines.append('#include "shim_log.h"')
    lines.append("")
    lines.append("#include <stddef.h>")
    lines.append("#include <stdint.h>")
    lines.append("")
    lines.append(f"/* Implemented shim symbols excluded here: {len(implemented_set)} */")
    lines.append(f"/* Generated unimplemented trampolines: {len(missing)} */")
    lines.append("")
    if rows:
        lines.append("#define PB_UNIMPL_LIST(X) \\")
        for index, (kind, ident, symbol) in enumerate(rows):
            suffix = " \\" if index + 1 < len(rows) else ""
            lines.append(f'    X({kind}, {ident}, "{_c_escape(symbol)}"){suffix}')
    else:
        lines.append("#define PB_UNIMPL_LIST(X)")
    lines.extend(
        [
            "",
            "#define PB_UNIMPL_CAT_(a, b) a##b",
            "#define PB_UNIMPL_CAT(a, b) PB_UNIMPL_CAT_(a, b)",
            "",
            "#define PB_UNIMPL_DEF_INT(id, sym) \\",
            "    static uintptr_t pb_unimpl_fn_##id(void) { \\",
            '        pb_log_write("UNIMPL", "[UNIMPL] %s", sym); \\',
            "        return (uintptr_t)0; \\",
            "    }",
            "",
            "#define PB_UNIMPL_DEF_FLOAT(id, sym) \\",
            "    static float pb_unimpl_fn_##id(void) { \\",
            '        pb_log_write("UNIMPL", "[UNIMPL] %s", sym); \\',
            "        return 0.0f; \\",
            "    }",
            "",
            "#define PB_UNIMPL_DEF_DOUBLE(id, sym) \\",
            "    static double pb_unimpl_fn_##id(void) { \\",
            '        pb_log_write("UNIMPL", "[UNIMPL] %s", sym); \\',
            "        return 0.0; \\",
            "    }",
            "",
            "#define PB_UNIMPL_DEF_OBJECT(id, sym) \\",
            "    static union { \\",
            "        long double align_; \\",
            "        unsigned char bytes[4096]; \\",
            "    } pb_unimpl_obj_##id;",
            "",
            "#define PB_UNIMPL_ADDR_INT(id, sym) ((void *)(uintptr_t)&pb_unimpl_fn_##id)",
            "#define PB_UNIMPL_ADDR_FLOAT(id, sym) ((void *)(uintptr_t)&pb_unimpl_fn_##id)",
            "#define PB_UNIMPL_ADDR_DOUBLE(id, sym) ((void *)(uintptr_t)&pb_unimpl_fn_##id)",
            "#define PB_UNIMPL_ADDR_OBJECT(id, sym) ((void *)&pb_unimpl_obj_##id.bytes[0])",
            "",
            "#define PB_UNIMPL_MAKE_DEF(kind, id, sym) \\",
            "    PB_UNIMPL_CAT(PB_UNIMPL_DEF_, kind)(id, sym)",
            "#define PB_UNIMPL_MAKE_ADDR(kind, id, sym) \\",
            "    PB_UNIMPL_CAT(PB_UNIMPL_ADDR_, kind)(id, sym)",
            "",
            "PB_UNIMPL_LIST(PB_UNIMPL_MAKE_DEF)",
            "",
        ]
    )
    if rows:
        lines.extend(
            [
                "const PbShimSymbol pb_shim_missing_symbols[] = {",
                "#define PB_UNIMPL_EMIT_ADDR(kind, id, sym) \\",
                '    PB_SHIM_SYMBOL(sym, PB_UNIMPL_MAKE_ADDR(kind, id, sym)),',
                "    PB_UNIMPL_LIST(PB_UNIMPL_EMIT_ADDR)",
                "#undef PB_UNIMPL_EMIT_ADDR",
                "};",
                "",
                "const size_t pb_shim_missing_symbol_count =",
                "    sizeof(pb_shim_missing_symbols) / sizeof(pb_shim_missing_symbols[0]);",
            ]
        )
    else:
        lines.extend(
            [
                "const PbShimSymbol pb_shim_missing_symbols[] = {",
                "    { NULL, NULL }",
                "};",
                "",
                "const size_t pb_shim_missing_symbol_count = 0;",
            ]
        )
    lines.extend(
        [
            "",
            "#define PB_UNIMPL_LOG_INT(id, sym)",
            "#define PB_UNIMPL_LOG_FLOAT(id, sym)",
            "#define PB_UNIMPL_LOG_DOUBLE(id, sym)",
            '#define PB_UNIMPL_LOG_OBJECT(id, sym) pb_log_write("UNIMPL", "[UNIMPL] %s", sym);',
            "#define PB_UNIMPL_MAKE_LOG(kind, id, sym) \\",
            "    PB_UNIMPL_CAT(PB_UNIMPL_LOG_, kind)(id, sym)",
            "",
            "/* Emit one [UNIMPL] line for data objects that cannot be called. */",
            "void pb_missing_log_data_symbols(void)",
            "{",
            "    PB_UNIMPL_LIST(PB_UNIMPL_MAKE_LOG)",
            "}",
            "",
        ]
    )
    return "\n".join(lines)


def write_json(path: Path, payload: Dict[str, object]) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    text = json.dumps(payload, indent=2, sort_keys=True) + "\n"
    path.write_text(text, encoding="utf-8", newline="\n")


def main(argv: Optional[Sequence[str]] = None) -> int:
    project_root = Path(__file__).resolve().parent.parent
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--project-root",
        type=Path,
        default=project_root,
        help="Project root (default: parent of tools/)",
    )
    parser.add_argument(
        "--deps",
        type=Path,
        default=None,
        help="Path to deps.txt (default: <root>/analysis/deps.txt)",
    )
    parser.add_argument(
        "--inventory",
        type=Path,
        default=None,
        help="Path to inventory.json (default: <root>/analysis/inventory.json)",
    )
    parser.add_argument(
        "--emit-trampolines",
        action="store_true",
        help="Generate loader/missing_syms.c for every unimplemented UND symbol",
    )
    parser.add_argument(
        "--missing-out",
        type=Path,
        default=None,
        help="Output path for missing_syms.c (default: <root>/loader/missing_syms.c)",
    )
    parser.add_argument(
        "--shims-dir",
        type=Path,
        default=None,
        help="Directory scanned for PB_SHIM_SYMBOL entries (default: <root>/shims)",
    )
    args = parser.parse_args(argv)

    root: Path = args.project_root.resolve()
    deps_path: Path = (args.deps if args.deps is not None else root / "analysis" / "deps.txt")
    inventory_path: Path = (
        args.inventory if args.inventory is not None else root / "analysis" / "inventory.json"
    )
    missing_out: Path = (
        args.missing_out if args.missing_out is not None else root / "loader" / "missing_syms.c"
    )
    shims_dir: Path = args.shims_dir if args.shims_dir is not None else root / "shims"

    try:
        deps_label = str(deps_path.resolve().relative_to(root)).replace("\\", "/")
    except ValueError:
        deps_label = str(deps_path)

    if deps_path.is_file():
        text = deps_path.read_text(encoding="utf-8-sig")
        parsed = parse_deps_text(text)
        inventory = build_inventory(parsed, deps_label)
        und_symbols = list(inventory["und_symbols"])  # type: ignore[arg-type]
        und_types = dict(inventory["und_symbol_types"])  # type: ignore[arg-type]
        deps_present = True
    else:
        inventory = empty_inventory(deps_label)
        und_symbols = []
        und_types = {}
        deps_present = False

    write_json(inventory_path, inventory)
    summary = inventory["summary"]  # type: ignore[assignment]
    print(
        f"Inventory: {inventory_path} (deps_present={str(deps_present).lower()}, "
        f"needed={summary['needed_count']}, und={summary['und_count']})"  # type: ignore[index]
    )
    for name in FAMILY_NAMES:
        count = summary["family_counts"][name]  # type: ignore[index]
        print(f"  {name}: {count} symbols")

    if args.emit_trampolines:
        try:
            implemented = find_implemented_symbols(shims_dir)
        except ValueError as exc:
            print(f"error: {exc}", file=sys.stderr)
            return 2
        if deps_present:
            missing_impl = sorted(set(implemented) - set(und_symbols))
            if missing_impl:
                print(
                    "error: shim symbols are not UND entries in analysis/deps.txt: "
                    + ", ".join(missing_impl),
                    file=sys.stderr,
                )
                return 2
        else:
            # With no deps file yet, no shim symbol has a deps-backed entry.
            if implemented:
                print(
                    "error: cannot emit trampolines before analysis/deps.txt exists; "
                    "shim modules declare: " + ", ".join(implemented),
                    file=sys.stderr,
                )
                return 2

        generated = generate_missing_syms(und_symbols, und_types, implemented)
        missing_out.parent.mkdir(parents=True, exist_ok=True)
        missing_out.write_text(generated, encoding="utf-8", newline="\n")
        missing_count = len(set(und_symbols) - set(implemented))
        print(
            f"Trampolines: {missing_out} (implemented={len(implemented)}, "
            f"unimplemented={missing_count})"
        )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

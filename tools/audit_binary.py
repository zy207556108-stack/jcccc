#!/usr/bin/env python3
"""Offline static audit gate for production binaries (jcc.exe / jcc_probe.exe).

Checks PE imports (normal + delay), forbidden raw strings (ASCII + UTF-16LE), URLs,
card-key leakage (in-memory compare only; never prints key material), and MSVC /MAP
link maps (forbidden objects, SDK static libs, expected project objects).

Pure Python + pefile. Never loads drivers or starts any target process.
Exit codes: 0 = all hard checks pass; 1 = audit ran, >=1 hard check failed;
2 = CLI usage error or target EXE missing / not parseable as PE.
"""

from __future__ import annotations

import argparse
import datetime as dt
import hashlib
import json
import re
import sys
from pathlib import Path
from typing import Any, Iterable

import pefile

REPO_ROOT = Path(__file__).resolve().parent.parent
DEFAULT_BUILD_DIR = REPO_ROOT / "build"

# Exact normalized (undecorated, lowercase) API names that must never be imported.
FORBIDDEN_IMPORT_CATEGORIES: dict[str, frozenset[str]] = {
    "process_memory_handle": frozenset({
        "readprocessmemory",
        "writeprocessmemory",
        "openprocess",
        "openthread",
        "ntreadvirtualmemory",
        "ntwritevirtualmemory",
        "ntopenprocess",
    }),
    "remote_memory_injection": frozenset({
        "virtualallocex",
        "virtualfreeex",
        "virtualprotectex",
        "virtualqueryex",
        "mapviewoffileex",
        "createremotethread",
        "createremotethreadex",
        "rtlcreateuserthread",
        "queueuserapc",
        "queueuserapc2",
        "ntqueueapcthread",
        "setthreadcontext",
        "debugactiveprocess",
        "debugactiveprocessstop",
    }),
    "device_driver_io": frozenset({
        "deviceiocontrol",
    }),
    "process_command_exec": frozenset({
        "createprocess",
        "createprocessa",
        "createprocessw",
        "createprocessasusera",
        "createprocessasuserw",
        "createprocesswithlogona",
        "createprocesswithlogonw",
        "shellexecutea",
        "shellexecutew",
        "shellexecuteexa",
        "shellexecuteexw",
        "winexec",
        "system",
        "wsystem",
        "popen",
        "wpopen",
        "_wsystem",
        "_popen",
        "_wpopen",
    }),
}

IMPORT_CATEGORY_LABELS_ZH: dict[str, str] = {
    "process_memory_handle": "进程句柄与直接读写内存",
    "remote_memory_injection": "远程内存/注入/远程线程/APC/调试附加",
    "device_driver_io": "设备/驱动 IOCTL 通信",
    "process_command_exec": "创建子进程或执行外部命令",
    "sdk_symbol_import": "SDK 符号导入（Cvm*）",
    "thread_suspend_resume_info": "线程挂起/恢复提示（CRT 线程池可能拉入 ResumeThread，仅提示）",
    "device_driver_io_exempted": "DeviceIoControl 已通过 --allow-deviceiocontrol 显式豁免（仅提示）",
}

# Report-only (never hard fail): CRT static runtime may reference these.
SUSPICIOUS_INFO_IMPORTS: dict[str, str] = {
    "suspendthread": "thread_suspend_resume_info",
    "resumethread": "thread_suspend_resume_info",
}

KNOWN_WINDOWS_SYSTEM_DLLS: frozenset[str] = frozenset({
    "kernel32.dll", "kernelbase.dll", "ntdll.dll", "user32.dll", "win32u.dll",
    "gdi32.dll", "gdi32full.dll", "advapi32.dll", "sechost.dll", "rpcrt4.dll",
    "combase.dll", "ole32.dll", "oleaut32.dll", "shell32.dll", "shlwapi.dll",
    "shcore.dll", "ws2_32.dll", "mswsock.dll", "winhttp.dll", "wininet.dll",
    "bcrypt.dll", "crypt32.dll", "cryptbase.dll", "bcryptprimitives.dll",
    "ncrypt.dll", "dpapi.dll", "secur32.dll", "sspicli.dll", "lsasrv.dll",
    "msvcp_win.dll", "msvcrt.dll", "ucrtbase.dll", "api-ms-win-crt-runtime-l1-1-0.dll",
    "imm32.dll", "version.dll", "dbghelp.dll", "psapi.dll", "iphlpapi.dll",
    "dnsapi.dll", "nsi.dll", "dhcpcsvc.dll", "wintrust.dll", "imagehlp.dll",
    "userenv.dll", "profapi.dll", "powrprof.dll", "setupapi.dll", "cfgmgr32.dll",
    "devobj.dll", "winmm.dll", "mmdevapi.dll", "avrt.dll", "ntmarta.dll",
    "wldap32.dll", "normaliz.dll", "iertutil.dll", "urlmon.dll", "winnsi.dll",
    "kernel.appcore.dll", "msvcp140.dll", "vcruntime140.dll", "vcruntime140_1.dll",
    "concrt140.dll", "mfc140u.dll", "comctl32.dll", "uxtheme.dll", "dwmapi.dll",
    "d3d11.dll", "dxgi.dll", "dcomp.dll", "windows.storage.dll", "twinapi.appcore.dll",
})

SDK_IMPORT_PREFIX = "cvm"

# Hard-fail raw byte markers (each scanned as ASCII and UTF-16LE).
FORBIDDEN_STRING_PATTERNS: list[str] = [
    "WriteProcessMemory",
    "ReadProcessMemory",
    "DeviceIoControl",
    "avgSP_Avar",
    "g_CiOptions",
    "ExecuteWithTemporaryCiOptionsZero",
    "DEV_TAO_CLIENT_LIB",
    "DEV_TAO_VM",
    "dev_tao_vm",
    "cvm_sdk.h",
    "cvm_obf_str.h",
    "sdk_key.h",
    "JCC_SAMPLE_DRIVER_KEY",
    "zqlpyxjggh",
    "errhbeqx.sys",
    "CvmMemWrite",
    "CvmMemAlloc",
    "CvmMemProtect",
    "CvmMemHidden",
    "CvmQueueUserApc",
    "CvmThreadHijack",
    "CvmHook",
    "CvmEpt",
    "CvmInput",
    "CvmDraw",
    "CvmSdkInitialize",
    "CvmSdkUnload",
    "CvmProcHide",
    "CvmProcProtect",
    "CvmFileForceDelete",
]

INFO_ONLY_STRING_PATTERNS: list[str] = [
    "CvmMemRead",
]

URL_REGEX = re.compile(rb"https?://[A-Za-z0-9._~:/?#@!$&'()*+,;=%-]{4,200}")

# Exact XML namespace identifiers required by Windows DPI manifest schema (not network endpoints).
BUILTIN_ALLOWED_XML_NAMESPACE_URLS: frozenset[str] = frozenset({
    "http://schemas.microsoft.com/SMI/2005/WindowsSettings",
    "http://schemas.microsoft.com/SMI/2016/WindowsSettings",
})

# Canonical source module stems (both foo.obj and Ninja foo.cpp.obj normalize to these).
PROJECT_CANONICAL_STEMS: frozenset[str] = frozenset({
    "host_client_read_backend",
    "process_identity_win",
    "mem",
    "il2cpp_runtime",
    "game_reader",
    "snapshot_json",
    "pool",
    "probability",
    "id_catalog",
    "picker",
    "counter_adapter",
    "runtime_controller",
    "cli_main",
    "probe",
})

FORBIDDEN_OBJ_STEMS_ALL: frozenset[str] = frozenset({"drv_sdk", "drv_mock"})

CHECK_DESCRIPTIONS_ZH: dict[str, str] = {
    "noForbiddenImports": "无禁用导入函数（进程读写/远程注入/IOCTL/子进程与命令执行/Cvm* SDK 导入）",
    "noSuspiciousDllPaths": "导入 DLL 名无路径分隔符，且不含 dev_tao / cvm 库名",
    "noForbiddenStrings": "二进制原始字节中无禁用 API/SDK/驱动/Cvm* 字符串（ASCII 与 UTF-16LE）",
    "noUrls": "二进制中无未豁免的 http(s):// URL 字符串",
    "noSecretInBinary": "二进制中不含卡密字节（ASCII 与 UTF-16LE；未找到密钥源时记为跳过通过）",
    "mapPresentAndValid": "/MAP 文件存在且格式有效（--map-optional 时仅在存在时校验格式）",
    "mapNoForbiddenObjects": "map 中未混入 drv_sdk / drv_mock（jcc.exe 另禁 probe）目标文件",
    "mapNoSdkLibs": "map 未链接 DEV_TAO_CLIENT_LIB 或 third_party/sdk 静态库",
    "mapHasProjectObjects": "map 中包含本项目源模块 .obj（--no-map-sanity 可关闭）",
    "mapCoreModulesLinked": "已知生产目标 map 必须链接其核心只读模块（防止空壳二进制误过，--no-map-sanity 可关闭）",
}

REQUIRED_CORE_STEMS_BY_EXE: dict[str, frozenset[str]] = {
    "jcc.exe": frozenset({"cli_main", "runtime_controller", "host_client_read_backend", "game_reader", "pool", "picker"}),
    "jcc_probe.exe": frozenset({"probe", "host_client_read_backend"}),
}


def normalize_import_name(name: str | bytes | None) -> str:
    """Strip leading underscores and cdecl/stdcall '@N' suffix; keep case."""
    if name is None:
        return ""
    if isinstance(name, bytes):
        s = name.decode("ascii", "replace")
    else:
        s = str(name)
    s = s.strip()
    if s.startswith("__imp_"):
        s = s[6:]
    s = s.lstrip("_")
    if "@" in s:
        s = s.split("@", 1)[0]
    return s


def _import_compare_keys(name: str | bytes | None) -> tuple[str, str]:
    if name is None:
        return "", ""
    raw = name.decode("ascii", "replace") if isinstance(name, bytes) else str(name)
    raw_l = raw.strip().lower()
    norm_l = normalize_import_name(raw).lower()
    return raw_l, norm_l


def classify_forbidden_import(name: str | bytes | None, allow_deviceiocontrol: bool = False) -> str | None:
    """Return hard-fail category name for a forbidden import, else None."""
    raw_l, norm_l = _import_compare_keys(name)
    for category, names in FORBIDDEN_IMPORT_CATEGORIES.items():
        if raw_l in names or norm_l in names:
            if category == "device_driver_io" and allow_deviceiocontrol:
                continue
            return category
    if raw_l.startswith(SDK_IMPORT_PREFIX) or norm_l.startswith(SDK_IMPORT_PREFIX):
        return "sdk_symbol_import"
    return None


def classify_suspicious_info_import(
    name: str | bytes | None, allow_deviceiocontrol: bool = False
) -> str | None:
    raw_l, norm_l = _import_compare_keys(name)
    for key in (norm_l, raw_l, raw_l.lstrip("_")):
        if key in SUSPICIOUS_INFO_IMPORTS:
            return SUSPICIOUS_INFO_IMPORTS[key]
    if allow_deviceiocontrol and (raw_l == "deviceiocontrol" or norm_l == "deviceiocontrol"):
        return "device_driver_io_exempted"
    return None


def is_forbidden_import(name: str | bytes | None, allow_deviceiocontrol: bool = False) -> bool:
    return classify_forbidden_import(name, allow_deviceiocontrol=allow_deviceiocontrol) is not None


def canonical_obj_stem(basename: str) -> str:
    s = basename.lower()
    if s.endswith(".obj"):
        s = s[:-4]
    for ext in (".cpp", ".cc", ".cxx", ".c"):
        if s.endswith(ext):
            s = s[: -len(ext)]
            break
    return s


def _basename_from_token(token: str) -> str:
    t = token.strip().strip("()")
    if " " in t or "\t" in t:
        t = re.split(r"\s+", t)[-1]
    t = t.replace("\\", "/").rsplit("/", 1)[-1]
    t = t.rsplit(":", 1)[-1]
    return t.strip()


def sha256_hex(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def _entry_import_items(entry: Any) -> list[Any]:
    items = getattr(entry, "imp_entries", None)
    if items is None:
        items = getattr(entry, "imports", None)
    return list(items) if items else []


def _symbol_name(imp: Any) -> str:
    name = getattr(imp, "name", None)
    if name is not None:
        if isinstance(name, bytes):
            return name.decode("ascii", "replace")
        return str(name)
    ordinal = getattr(imp, "ordinal", None)
    return f"ordinal:{ordinal}"


def _collect_import_table(entries: Iterable[Any]) -> dict[str, set[str]]:
    table: dict[str, set[str]] = {}
    for entry in entries or []:
        raw_dll = getattr(entry, "dll", None) or b""
        if isinstance(raw_dll, bytes):
            dll = raw_dll.decode("ascii", "replace").lower()
        else:
            dll = str(raw_dll).lower()
        bucket = table.setdefault(dll, set())
        for imp in _entry_import_items(entry):
            bucket.add(_symbol_name(imp))
    return table


def _is_known_system_dll(dll_lower: str) -> bool:
    return (
        dll_lower in KNOWN_WINDOWS_SYSTEM_DLLS
        or dll_lower.startswith("api-ms-win-")
        or dll_lower.startswith("ext-ms-win-")
    )


def _scan_patterns(data: bytes, patterns: Iterable[str]) -> list[dict[str, Any]]:
    hits: list[dict[str, Any]] = []
    for pat in patterns:
        for enc, needle in (
            ("ascii", pat.encode("ascii")),
            ("utf16le", pat.encode("utf-16le")),
        ):
            first = data.find(needle)
            if first >= 0:
                hits.append({
                    "pattern": pat,
                    "encoding": enc,
                    "count": data.count(needle),
                    "firstOffsetHex": hex(first),
                })
    return hits


def _first_token_line(text: str) -> str | None:
    for line in text.splitlines():
        s = line.strip()
        if s:
            return s.split()[0]
    return None


def resolve_secret_source(
    build_dir: Path, secret_file: str | None
) -> tuple[str | None, str | None, str | None]:
    """Return (key_string_or_None, source_path_or_None, fatal_error_or_None).

    Key material is kept strictly in memory by callers.
    """
    if secret_file:
        p = Path(secret_file)
        if not p.is_file():
            return None, str(p), f"--secret-file 指定的文件不存在: {p}"
        try:
            content = p.read_text(encoding="utf-8", errors="replace").strip()
        except OSError as exc:
            return None, str(p), f"无法读取 --secret-file: {type(exc).__name__}"
        token = _first_token_line(content)
        if not token:
            return None, str(p), "--secret-file 内容为空，未提取到密钥 token"
        return token, str(p), None

    key_file = build_dir / "drv_host" / "driver_key.txt"
    if key_file.is_file():
        try:
            token = _first_token_line(key_file.read_text(encoding="utf-8", errors="replace"))
            if token:
                return token, str(key_file), None
        except OSError:
            pass

    header_candidates = [
        REPO_ROOT / "src" / "drv" / "sdk_key.h",
        Path("D:/jcc/src/drv/sdk_key.h"),
    ]
    bak_candidates = [
        build_dir / "drv_host" / "sdk_key.h.untracked.bak",
        Path("D:/jcc/build/drv_host/sdk_key.h.untracked.bak"),
    ]
    define_re = re.compile(r'#\s*define\s+JCC_SAMPLE_DRIVER_KEY\s+"([^"]+)"')
    seen: set[str] = set()
    for cand in header_candidates + bak_candidates:
        key_s = str(cand)
        if key_s in seen:
            continue
        seen.add(key_s)
        if cand.is_file():
            try:
                m = define_re.search(cand.read_text(encoding="utf-8", errors="replace"))
                if m and m.group(1).strip():
                    return m.group(1).strip(), key_s, None
            except OSError:
                continue
    return None, None, None


def parse_map_text(text: str) -> dict[str, Any]:
    format_markers = [m for m in ("Address", "Publics by Value", "Start") if m in text]

    raw_basenames: set[str] = set()
    for m in re.finditer(r"\(([^()\r\n]*?\.obj)\)", text, flags=re.IGNORECASE):
        raw_basenames.add(_basename_from_token(m.group(1)))
    for m in re.finditer(r"(?<![\w$.])([A-Za-z0-9_.$-]+\.obj)(?![\w$])", text, flags=re.IGNORECASE):
        raw_basenames.add(_basename_from_token(m.group(1)))
    for m in re.finditer(r"[A-Za-z0-9_.$:/\\-]+\.obj\b", text, flags=re.IGNORECASE):
        raw_basenames.add(_basename_from_token(m.group(0)))

    obj_basenames = sorted(
        b for b in raw_basenames if re.fullmatch(r"[A-Za-z0-9_.$-]+\.obj", b, flags=re.IGNORECASE)
    )
    obj_lower_set = {b.lower() for b in obj_basenames}
    map_format_valid = bool(format_markers) and len(obj_basenames) >= 1

    lib_tokens = set(re.findall(r"[A-Za-z0-9_.$:/\\-]+\.lib\b", text, flags=re.IGNORECASE))
    lib_basenames = sorted({_basename_from_token(t).lower() for t in lib_tokens if t})

    lib_obj_pairs: set[tuple[str, str]] = set()
    for m in re.finditer(
        r"([A-Za-z0-9_.$:/\\-]+\.lib)\s*\(\s*([^()\r\n]+?\.obj)\s*\)", text, flags=re.IGNORECASE
    ):
        lib_obj_pairs.add((_basename_from_token(m.group(1)).lower(), _basename_from_token(m.group(2)).lower()))
    for m in re.finditer(
        r"([A-Za-z0-9_.$:/\\-]+\.lib|[A-Za-z0-9_.$-]+)\s*:\s*([A-Za-z0-9_.$-]+\.obj)\b",
        text,
        flags=re.IGNORECASE,
    ):
        lib_obj_pairs.add((_basename_from_token(m.group(1)).lower(), _basename_from_token(m.group(2)).lower()))

    sdk_hits: set[str] = set()
    for t in sorted(lib_tokens):
        tl = t.lower()
        base = _basename_from_token(tl)
        if "dev_tao_client_lib" in base or "dev_tao_client_lib" in tl:
            sdk_hits.add(base)
        if ("third_party" in tl and "sdk" in tl) or re.search(r"third_party[/\\]+sdk", tl):
            sdk_hits.add(tl[:200])
    text_l = text.lower()
    if "dev_tao_client_lib" in text_l:
        sdk_hits.add("dev_tao_client_lib (map 文本引用)")
    for m in re.finditer(r"[A-Za-z0-9_.$:/\\-]*third_party[/\\]+sdk[A-Za-z0-9_.$:/\\-]*", text, flags=re.IGNORECASE):
        sdk_hits.add(m.group(0)[:200])
    if "third_party/sdk" in text_l:
        sdk_hits.add("third_party/sdk (map 路径引用)")
    for pair_lib, pair_obj in lib_obj_pairs:
        if "dev_tao_client_lib" in pair_lib:
            sdk_hits.add(f"{pair_lib}({pair_obj})")

    return {
        "mapFormatValid": map_format_valid,
        "mapFormatMarkers": format_markers,
        "objBasenames": obj_basenames,
        "objLowerSet": obj_lower_set,
        "libBasenames": lib_basenames,
        "libObjPairs": sorted(lib_obj_pairs),
        "mapLibObjSdkHits": sorted(sdk_hits),
    }


def audit_map(
    map_path: Path,
    exe_name: str,
    map_optional: bool,
    no_map_sanity: bool,
) -> dict[str, Any]:
    map_present = map_path.is_file()
    map_sha256: str | None = None
    map_text = ""
    map_read_error: str | None = None

    if map_present:
        try:
            raw = map_path.read_bytes()
            map_sha256 = sha256_hex(raw)
            map_text = raw.decode("utf-8", errors="replace")
        except OSError as exc:
            map_read_error = f"读取 map 失败: {type(exc).__name__}"

    if map_present and map_read_error is None:
        parsed = parse_map_text(map_text)
    else:
        parsed = {
            "mapFormatValid": False,
            "mapFormatMarkers": [],
            "objBasenames": [],
            "objLowerSet": set(),
            "libBasenames": [],
            "libObjPairs": [],
            "mapLibObjSdkHits": [],
        }

    obj_basenames: list[str] = parsed["objBasenames"]
    project_objects = sorted(
        b for b in obj_basenames if canonical_obj_stem(b) in PROJECT_CANONICAL_STEMS
    )
    present_stems = {canonical_obj_stem(b) for b in project_objects}
    excluded_project_stems = sorted(PROJECT_CANONICAL_STEMS - present_stems)

    forbidden_stems = set(FORBIDDEN_OBJ_STEMS_ALL)
    if exe_name.lower() == "jcc.exe":
        forbidden_stems.add("probe")

    forbidden_objects = sorted(
        b for b in obj_basenames if canonical_obj_stem(b) in forbidden_stems
    )

    if map_optional:
        map_present_and_valid = (not map_present) or bool(parsed["mapFormatValid"])
    else:
        map_present_and_valid = map_present and bool(parsed["mapFormatValid"])

    required_core = REQUIRED_CORE_STEMS_BY_EXE.get(exe_name.lower(), frozenset())
    missing_core = sorted(s for s in required_core if s not in present_stems) if map_present else []
    core_ok = ((not map_present) and map_optional) or (map_present and len(missing_core) == 0)

    map_checks = {
        "mapPresentAndValid": map_present_and_valid,
        "mapCoreModulesLinked": (True if no_map_sanity else core_ok),
        "mapNoForbiddenObjects": len(forbidden_objects) == 0,
        "mapNoSdkLibs": len(parsed["mapLibObjSdkHits"]) == 0,
        "mapHasProjectObjects": (
            True
            if no_map_sanity
            else ((not map_present) if map_optional else len(project_objects) > 0)
        ),
    }

    return {
        "mapPath": str(map_path),
        "mapPresent": map_present,
        "mapSha256": map_sha256,
        "mapFormatValid": bool(parsed["mapFormatValid"]),
        "mapFormatMarkers": parsed["mapFormatMarkers"],
        "mapReadError": map_read_error,
        "mapObjectBasenames": obj_basenames,
        "mapLibBasenames": parsed["libBasenames"],
        "projectObjectsInMap": project_objects,
        "excludedProjectModuleStems": excluded_project_stems,
        "forbiddenObjectsInMap": forbidden_objects,
        "mapLibObjSdkHits": parsed["mapLibObjSdkHits"],
        "missingCoreModulesInMap": missing_core,
        "mapChecks": map_checks,
    }


def audit_single_exe(
    exe_path: Path,
    map_path: Path,
    args: argparse.Namespace,
    secret_key: str | None,
    secret_source: str | None,
) -> dict[str, Any]:
    report: dict[str, Any] = {
        "exePath": str(exe_path),
        "exeName": exe_path.name,
        "mapPath": str(map_path),
        "pass": False,
        "error": None,
    }

    data = exe_path.read_bytes()
    report["sha256"] = sha256_hex(data)
    report["sizeBytes"] = len(data)

    pe = pefile.PE(data=data, fast_load=False)
    try:
        delay_dir_idx = pefile.DIRECTORY_ENTRY.get("IMAGE_DIRECTORY_ENTRY_DELAY_IMPORT")
        if delay_dir_idx is not None and not hasattr(pe, "DIRECTORY_ENTRY_DELAY_IMPORT"):
            try:
                pe.parse_data_directories(directories=[delay_dir_idx])
            except Exception:
                pass

        normal_entries = getattr(pe, "DIRECTORY_ENTRY_IMPORT", []) or []
        delay_entries = getattr(pe, "DIRECTORY_ENTRY_DELAY_IMPORT", []) or []

        imports_raw = _collect_import_table(normal_entries)
        delay_imports_raw = _collect_import_table(delay_entries)

        imports = {dll: sorted(funcs) for dll, funcs in sorted(imports_raw.items())}
        delay_imports = {dll: sorted(funcs) for dll, funcs in sorted(delay_imports_raw.items())}
        import_dlls = sorted(imports.keys())
        delay_import_dlls = sorted(delay_imports.keys())

        raw_dll_names: list[str] = []
        for e in list(normal_entries) + list(delay_entries):
            d = getattr(e, "dll", b"")
            raw_dll_names.append(d.decode("ascii", "replace") if isinstance(d, bytes) else str(d))

        exports: list[str] = []
        exp_dir = getattr(pe, "DIRECTORY_ENTRY_EXPORT", None)
        if exp_dir is not None:
            for sym in getattr(exp_dir, "symbols", []) or []:
                exports.append(_symbol_name(sym))
        exports = sorted(set(exports))
        suspicious_exports_info = sorted({
            e for e in exports
            if e.lower().startswith("cvm")
            or normalize_import_name(e).lower() in {"writeprocessmemory", "readprocessmemory", "deviceiocontrol"}
        })

        forbidden_imports: list[dict[str, str]] = []
        suspicious_info: list[dict[str, str]] = []
        seen_forb: set[tuple[str, str, str]] = set()
        seen_info: set[tuple[str, str, str]] = set()

        for source_table in (imports, delay_imports):
            for dll, funcs in source_table.items():
                for fn in funcs:
                    if fn.startswith("ordinal:"):
                        continue
                    cat = classify_forbidden_import(
                        fn, allow_deviceiocontrol=args.allow_deviceiocontrol
                    )
                    if cat:
                        key = (dll, fn, cat)
                        if key not in seen_forb:
                            seen_forb.add(key)
                            forbidden_imports.append({"dll": dll, "name": fn, "category": cat})
                        continue
                    info_cat = classify_suspicious_info_import(
                        fn, allow_deviceiocontrol=args.allow_deviceiocontrol
                    )
                    if info_cat:
                        key = (dll, fn, info_cat)
                        if key not in seen_info:
                            seen_info.add(key)
                            suspicious_info.append({
                                "dll": dll,
                                "name": fn,
                                "category": info_cat,
                                "note": IMPORT_CATEGORY_LABELS_ZH.get(info_cat, info_cat),
                            })

        forbidden_imports.sort(key=lambda d: (d["dll"], d["name"], d["category"]))
        suspicious_info.sort(key=lambda d: (d["dll"], d["name"]))

        import_dll_path_violation = any(("\\" in d or "/" in d) for d in raw_dll_names)
        forbidden_dll_name_hits = sorted({
            d.lower() for d in raw_dll_names
            if ("dev_tao" in d.lower() or "cvm" in d.lower())
        })
        non_system_dlls_info = sorted({
            d for d in import_dlls if not _is_known_system_dll(d)
        })

        allow_dio = bool(args.allow_deviceiocontrol)
        hard_patterns = [
            p for p in FORBIDDEN_STRING_PATTERNS
            if not (allow_dio and p == "DeviceIoControl")
        ]
        forbidden_strings = _scan_patterns(data, hard_patterns)
        info_patterns = list(INFO_ONLY_STRING_PATTERNS) + (["DeviceIoControl"] if allow_dio else [])
        info_matches = _scan_patterns(data, info_patterns)

        urls_found = sorted({
            m.group(0).decode("ascii", "ignore") for m in URL_REGEX.finditer(data)
        })
        allowed_url_set = set(args.allow_url or [])
        disallowed_urls = [u for u in urls_found if u not in allowed_url_set and u not in BUILTIN_ALLOWED_XML_NAMESPACE_URLS]
        allowed_urls_found = [u for u in urls_found if (u in allowed_url_set or u in BUILTIN_ALLOWED_XML_NAMESPACE_URLS) and u not in disallowed_urls]

        if args.no_secret_scan or secret_key is None:
            secret_checked = False
            secret_ascii_found = False
            secret_utf16_found = False
            secret_ascii_count = None
            secret_utf16_count = None
            secret_length = None
        else:
            secret_checked = True
            key_ascii = secret_key.encode("ascii", errors="ignore")
            key_u16 = secret_key.encode("utf-16le")
            secret_ascii_count = data.count(key_ascii) if key_ascii else 0
            secret_utf16_count = data.count(key_u16) if key_u16 else 0
            secret_ascii_found = secret_ascii_count > 0
            secret_utf16_found = secret_utf16_count > 0
            secret_length = len(secret_key)

        subsystem = int(pe.OPTIONAL_HEADER.Subsystem)
        machine = int(pe.FILE_HEADER.Machine)
        subsystem_map = getattr(pefile, "SUBSYSTEM_TYPE", {}) or {}
        machine_map = getattr(pefile, "MACHINE_TYPE", {}) or {}

        report.update({
            "sha256": sha256_hex(data),
            "sizeBytes": len(data),
            "peTimeDateStamp": int(pe.FILE_HEADER.TimeDateStamp),
            "subsystem": subsystem,
            "subsystemName": str(subsystem_map.get(subsystem, f"UNKNOWN_{subsystem}")),
            "machine": machine,
            "machineName": str(machine_map.get(machine, f"UNKNOWN_{machine}")),
            "importDlls": import_dlls,
            "imports": imports,
            "delayImportDlls": delay_import_dlls,
            "delayImports": delay_imports,
            "exports": exports,
            "suspiciousExportsInfo": suspicious_exports_info,
            "importStats": {
                "dllCount": len(import_dlls),
                "delayDllCount": len(delay_import_dlls),
                "functionCount": sum(len(v) for v in imports.values()),
                "delayFunctionCount": sum(len(v) for v in delay_imports.values()),
            },
            "forbiddenImports": forbidden_imports,
            "suspiciousImportsInfo": suspicious_info,
            "importDllPathViolation": import_dll_path_violation,
            "forbiddenDllNameHits": forbidden_dll_name_hits,
            "nonSystemDllsInfo": non_system_dlls_info,
            "forbiddenStringsFound": forbidden_strings,
            "infoMatches": info_matches,
            "urlsFound": urls_found,
            "disallowedUrls": disallowed_urls,
            "allowedUrlsFound": allowed_urls_found,
            "secretChecked": secret_checked,
            "secretAsciiFound": secret_ascii_found,
            "secretUtf16Found": secret_utf16_found,
            "secretFoundInBinary": bool(secret_ascii_found or secret_utf16_found),
            "secretSource": secret_source if secret_checked else None,
            "secretLength": secret_length,
            "secretAsciiCount": secret_ascii_count,
            "secretUtf16Count": secret_utf16_count,
        })

        map_info = audit_map(
            map_path,
            exe_path.name,
            map_optional=bool(args.map_optional),
            no_map_sanity=bool(args.no_map_sanity),
        )
        report.update(map_info)

        checks = {
            "noForbiddenImports": len(forbidden_imports) == 0,
            "noSuspiciousDllPaths": (
                not import_dll_path_violation and not forbidden_dll_name_hits
            ),
            "noForbiddenStrings": len(forbidden_strings) == 0,
            "noUrls": len(disallowed_urls) == 0,
            "noSecretInBinary": (
                True
                if not secret_checked
                else (not secret_ascii_found and not secret_utf16_found)
            ),
        }
        checks.update(report["mapChecks"])
        report["checks"] = checks
        report["pass"] = all(checks.values())
    finally:
        pe.close()

    return report


def _bool_zh(b: bool) -> str:
    return "PASS" if b else "FAIL"


def _check_explanation(name: str, rep: dict[str, Any]) -> str:
    base = CHECK_DESCRIPTIONS_ZH.get(name, name)
    detail = ""
    if name == "noForbiddenImports":
        detail = f"禁用导入命中 {len(rep.get('forbiddenImports', []))} 项"
    elif name == "noSuspiciousDllPaths":
        detail = (
            f"路径分隔符违规={rep.get('importDllPathViolation', False)}，"
            f"dev_tao/cvm 库名命中={len(rep.get('forbiddenDllNameHits', []))} 项"
        )
    elif name == "noForbiddenStrings":
        detail = f"禁用字符串命中条目 {len(rep.get('forbiddenStringsFound', []))} 项"
    elif name == "noUrls":
        detail = (
            f"发现 URL {len(rep.get('urlsFound', []))} 个，"
            f"未豁免 URL {len(rep.get('disallowedUrls', []))} 个"
        )
    elif name == "noSecretInBinary":
        if not rep.get("secretChecked", False):
            detail = "未执行卡密字节比对（--no-secret-scan 或无可用密钥来源文件，跳过不算失败）"
        else:
            detail = (
                f"已比对（来源 {rep.get('secretSource')}），"
                f"ASCII 发现={rep.get('secretAsciiFound')}，UTF-16LE 发现={rep.get('secretUtf16Found')}"
            )
    elif name == "mapPresentAndValid":
        detail = (
            f"mapPresent={rep.get('mapPresent')}，mapFormatValid={rep.get('mapFormatValid')}"
            + (f"，读取错误：{rep.get('mapReadError')}" if rep.get("mapReadError") else "")
        )
    elif name == "mapNoForbiddenObjects":
        detail = f"禁入 .obj 命中 {len(rep.get('forbiddenObjectsInMap', []))} 个"
    elif name == "mapNoSdkLibs":
        detail = f"SDK 静态库/路径命中 {len(rep.get('mapLibObjSdkHits', []))} 项"
    elif name == "mapHasProjectObjects":
        detail = f"匹配到项目 .obj {len(rep.get('projectObjectsInMap', []))} 个"
    elif name == "mapCoreModulesLinked":
        detail = f"缺失必需核心模块: {rep.get('missingCoreModulesInMap', [])}"
    return f"{base}（{detail}）"


def render_markdown(rep: dict[str, Any], generated_at: str) -> str:
    ok = bool(rep.get("pass", False))
    conclusion = "PASS" if ok else "FAIL"
    lines: list[str] = []
    lines.append(f"# 生产二进制静态审计报告：{rep.get('exeName', '')}")
    lines.append("")
    lines.append(f"## 结论：{conclusion}")
    lines.append("")
    lines.append(f"- 审计生成时间：{generated_at}")
    lines.append(f"- EXE 路径：`{rep.get('exePath', '')}`")
    lines.append(f"- SHA-256：`{rep.get('sha256', 'N/A')}`")
    lines.append(f"- 文件大小（字节）：{rep.get('sizeBytes', 'N/A')}")

    if rep.get("error"):
        lines.append(f"- PE 解析/读取失败（退出码 2）：{rep['error']}")
        lines.append("")
        return "\n".join(lines) + "\n"

    lines.append(f"- Machine：{rep.get('machineName')}（0x{int(rep.get('machine', 0)):x}）")
    lines.append(f"- Subsystem：{rep.get('subsystemName')}（{rep.get('subsystem')}）")
    lines.append(f"- TimeDateStamp：{rep.get('peTimeDateStamp')}（0x{int(rep.get('peTimeDateStamp', 0)):x}）")
    lines.append(f"- 导入 DLL 数：{rep['importStats']['dllCount']}（延迟导入 {rep['importStats']['delayDllCount']}）")
    lines.append(f"- 导入函数条目数：{rep['importStats']['functionCount']}（延迟导入 {rep['importStats']['delayFunctionCount']}）")
    lines.append(f"- 导出符号数：{len(rep.get('exports', []))}")
    lines.append("")

    lines.append("## 1. 硬检查项汇总")
    lines.append("")
    lines.append("| 检查项 | 结果 | 说明 |")
    lines.append("| --- | --- | --- |")
    for name, val in rep["checks"].items():
        lines.append(f"| `{name}` | {_bool_zh(bool(val))} | {_check_explanation(name, rep)} |")
    lines.append("")

    lines.append("## 2. PE 导入表审计")
    lines.append("")
    lines.append("### 2.1 禁用导入命中（硬失败）")
    lines.append("")
    forb = rep.get("forbiddenImports", [])
    if forb:
        lines.append("| DLL | 函数名 | 类别 | 类别说明 |")
        lines.append("| --- | --- | --- | --- |")
        for item in forb:
            cat = item["category"]
            lines.append(
                f"| `{item['dll']}` | `{item['name']}` | `{cat}` | {IMPORT_CATEGORY_LABELS_ZH.get(cat, cat)} |"
            )
    else:
        lines.append("无禁用导入命中。")
    lines.append("")

    lines.append("### 2.2 提示类导入（不硬失败）")
    lines.append("")
    susp = rep.get("suspiciousImportsInfo", [])
    if susp:
        lines.append("| DLL | 函数名 | 说明 |")
        lines.append("| --- | --- | --- |")
        for item in susp:
            lines.append(f"| `{item['dll']}` | `{item['name']}` | {item.get('note', '')} |")
    else:
        lines.append("无提示类导入。")
    lines.append("")
    lines.append(f"- 导入 DLL 路径分隔符违规（`importDllPathViolation`）：{rep.get('importDllPathViolation')}")
    lines.append(f"- 含 `dev_tao`/`cvm` 的导入 DLL：{rep.get('forbiddenDllNameHits') or '无'}")
    lines.append(f"- 非预置 Windows 系统库名单的导入 DLL（仅报告参考，不硬失败）：{rep.get('nonSystemDllsInfo') or '无'}")
    lines.append(f"- 延迟导入 DLL：{rep.get('delayImportDlls') or '无'}")
    lines.append(f"- 导出符号：{rep.get('exports') or '[]（无导出）'}")
    if rep.get("suspiciousExportsInfo"):
        lines.append(f"- 可疑导出提示：{rep['suspiciousExportsInfo']}")
    lines.append("")

    lines.append("### 2.3 全部导入 DLL 与函数清单")
    lines.append("")
    lines.append("| DLL | 导入函数数量 |")
    lines.append("| --- | --- |")
    for dll, funcs in rep["imports"].items():
        lines.append(f"| `{dll}` | {len(funcs)} |")
    if not rep["imports"]:
        lines.append("| （无导入表） | 0 |")
    lines.append("")
    for dll, funcs in rep["imports"].items():
        lines.append(f"<details><summary><code>{dll}</code> — 全部 {len(funcs)} 个导入函数（点击展开）</summary>")
        lines.append("")
        lines.append("```text")
        lines.append(", ".join(funcs))
        lines.append("```")
        lines.append("")
        lines.append("</details>")
        lines.append("")
    for dll, funcs in rep.get("delayImports", {}).items():
        lines.append(f"<details><summary><code>{dll}</code>（延迟导入）— 全部 {len(funcs)} 个函数（点击展开）</summary>")
        lines.append("")
        lines.append("```text")
        lines.append(", ".join(funcs))
        lines.append("```")
        lines.append("")
        lines.append("</details>")
        lines.append("")

    lines.append("## 3. 原始字符串 / URL / 卡密泄漏检查")
    lines.append("")
    lines.append("### 3.1 禁用字节串命中（ASCII 与 UTF-16LE）")
    lines.append("")
    fstr = rep.get("forbiddenStringsFound", [])
    if fstr:
        lines.append("| 禁用模式 | 编码 | 出现次数 | 首个文件偏移 |")
        lines.append("| --- | --- | --- | --- |")
        for h in fstr:
            lines.append(f"| `{h['pattern']}` | {h['encoding']} | {h['count']} | `{h['firstOffsetHex']}` |")
    else:
        lines.append("禁用字节串 0 命中。")
    lines.append("")

    lines.append("### 3.2 字符串提示项（`infoMatches`，不硬失败）")
    lines.append("")
    im = rep.get("infoMatches", [])
    if im:
        lines.append("| 提示模式 | 编码 | 出现次数 | 首个文件偏移 |")
        lines.append("| --- | --- | --- | --- |")
        for h in im:
            lines.append(f"| `{h['pattern']}` | {h['encoding']} | {h['count']} | `{h['firstOffsetHex']}` |")
    else:
        lines.append("无提示项命中。")
    lines.append("")

    lines.append("### 3.3 URL 检查")
    lines.append("")
    lines.append(f"- 提取到的全部 URL（去重排序，共 {len(rep.get('urlsFound', []))} 个）：")
    if rep.get("urlsFound"):
        for u in rep["urlsFound"]:
            allowed_mark = "（--allow-url 已豁免）" if u in rep.get("allowedUrlsFound", []) else "（未豁免，硬失败）"
            lines.append(f"  - `{u}` {allowed_mark}")
    else:
        lines.append("  - 无（0 个 URL）")
    lines.append("")

    lines.append("### 3.4 卡密泄漏检查（绝不记录密钥明文或前后缀）")
    lines.append("")
    lines.append("| 项目 | 值 |")
    lines.append("| --- | --- |")
    lines.append(f"| `secretChecked`（是否执行比对） | `{rep.get('secretChecked')}` |")
    lines.append(f"| 密钥来源文件路径（仅路径，不含内容） | `{rep.get('secretSource') or '无'}` |")
    lines.append(f"| 密钥长度（字符数，仅数字） | `{rep.get('secretLength')}` |")
    lines.append(f"| `secretAsciiFound`（ASCII 是否发现） | `{rep.get('secretAsciiFound')}` |")
    lines.append(f"| `secretUtf16Found`（UTF-16LE 是否发现） | `{rep.get('secretUtf16Found')}` |")
    lines.append(f"| `secretFoundInBinary`（任一编码发现） | `{rep.get('secretFoundInBinary')}` |")
    lines.append(f"| ASCII 命中次数（仅数字） | `{rep.get('secretAsciiCount')}` |")
    lines.append(f"| UTF-16LE 命中次数（仅数字） | `{rep.get('secretUtf16Count')}` |")
    lines.append("")

    lines.append("## 4. `/MAP` 链接映射审计")
    lines.append("")
    lines.append("| 项目 | 值 |")
    lines.append("| --- | --- |")
    lines.append(f"| map 路径 | `{rep.get('mapPath')}` |")
    lines.append(f"| `mapPresent` | `{rep.get('mapPresent')}` |")
    lines.append(f"| `mapSha256` | `{rep.get('mapSha256')}` |")
    lines.append(f"| `mapFormatValid` | `{rep.get('mapFormatValid')}`（段标志：{rep.get('mapFormatMarkers')}） |")
    if rep.get("mapReadError"):
        lines.append(f"| map 读取错误 | {rep['mapReadError']} |")
    lines.append(f"| map 内 `.obj` basename 去重总数 | {len(rep.get('mapObjectBasenames', []))} |")
    lines.append(f"| 禁入 `.obj` 命中（`forbiddenObjectsInMap`） | `{rep.get('forbiddenObjectsInMap')}` |")
    lines.append(f"| SDK 静态库/路径命中（`mapLibObjSdkHits`） | `{rep.get('mapLibObjSdkHits')}` |")
    lines.append("")

    lines.append("### 4.1 拉入的项目模块 `.obj` 清单")
    lines.append("")
    if rep.get("projectObjectsInMap"):
        for b in rep["projectObjectsInMap"]:
            lines.append(f"- `{b}`")
    else:
        lines.append("- （未匹配到任何项目源模块 `.obj`）")
    lines.append("")
    lines.append(
        "本项目源模块清单中未链接进该二进制的模块 stem（物理排除情况一览，仅参考）："
        + "、".join(f"`{s}`" for s in rep.get("excludedProjectModuleStems", []))
    )
    lines.append("")

    lines.append("<details><summary>展开 map 中全部去重 .obj basename（按字典序）</summary>")
    lines.append("")
    lines.append("```text")
    lines.append("\n".join(rep.get("mapObjectBasenames", [])))
    lines.append("```")
    lines.append("")
    lines.append("</details>")
    lines.append("")
    return "\n".join(lines)


def _guard_secret_text(text: str, secrets: Iterable[str | None]) -> str:
    out = text
    for s in secrets:
        if s:
            out = out.replace(s, "<REDACTED_SECRET>")
    return out


def _write_outputs(
    out_dir: Path,
    targets: list[dict[str, Any]],
    generated_at: str,
    overall_ok: bool,
    exit_code: int,
    build_dir: Path,
    fatal_errors: list[str],
    secret_source: str | None,
    secret_key: str | None,
    secret_scan_enabled: bool,
) -> tuple[Path, list[Path]]:
    out_dir.mkdir(parents=True, exist_ok=True)
    failed_targets = [t["exePath"] for t in targets if not t.get("pass", False)]
    doc = {
        "schema": 1,
        "ok": overall_ok,
        "generatedAt": generated_at,
        "buildDir": str(build_dir),
        "targetCount": len(targets),
        "failedTargets": failed_targets,
        "exitCode": exit_code,
        "fatalErrors": fatal_errors,
        "secretScanEnabled": secret_scan_enabled,
        "secretSource": secret_source if secret_scan_enabled else None,
        "targets": targets,
    }
    json_text = _guard_secret_text(
        json.dumps(doc, ensure_ascii=False, indent=2), [secret_key]
    )
    json_path = out_dir / "binary_audit_report.json"
    json_path.write_text(json_text, encoding="utf-8")

    md_paths: list[Path] = []
    used_names: set[str] = set()
    for t in targets:
        stem = Path(t["exePath"]).stem or "target"
        md_name = f"{stem}_audit.md"
        idx = 2
        while md_name.lower() in used_names:
            md_name = f"{stem}_audit_{idx}.md"
            idx += 1
        used_names.add(md_name.lower())
        md_text = _guard_secret_text(render_markdown(t, generated_at), [secret_key])
        md_path = out_dir / md_name
        md_path.write_text(md_text, encoding="utf-8")
        md_paths.append(md_path)

    return json_path, md_paths


def build_arg_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description="离线静态审计生产二进制 jcc / jcc_probe（导入表、字符串、URL、卡密、/MAP）。"
    )
    parser.add_argument("--build-dir", default=str(DEFAULT_BUILD_DIR), help="CMake 构建目录（默认 %(default)s）")
    parser.add_argument("--out-dir", default=None, help="报告输出目录（默认 <build-dir>/audit）")
    parser.add_argument("--exe", action="append", default=None, help="待审计 PE 路径，可多次传入；默认审 <build-dir>/jcc.exe 与 jcc_probe.exe")
    parser.add_argument("--map", action="append", default=None, help="对应 EXE 的 .map 路径；多个 --exe 时须与 --exe 数量一致并一一对应")
    parser.add_argument("--secret-file", default=None, help="显式指定卡密来源文件（仅内存读取比对，绝不打印内容）")
    parser.add_argument("--no-secret-scan", action="store_true", help="跳过卡密泄漏字节比对")
    parser.add_argument("--map-optional", action="store_true", help="不要求 map 文件存在；存在时仍校验格式与禁入项")
    parser.add_argument("--no-map-sanity", action="store_true", help="关闭 map 中必须含项目 .obj 的 sanity 检查")
    parser.add_argument("--allow-deviceiocontrol", action="store_true", help="显式豁免 DeviceIoControl（供 CRT 拉入该 API 的研究/测试产物使用，生产勿用）")
    parser.add_argument("--allow-url", action="append", default=None, help="精确允许某个 URL 字符串出现（可多次传入，默认空即任何 URL 均失败）")
    return parser


def main(argv: list[str] | None = None) -> int:
    try:
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
        sys.stderr.reconfigure(encoding="utf-8", errors="replace")
    except Exception:
        pass

    parser = build_arg_parser()
    args = parser.parse_args(argv)

    build_dir = Path(args.build_dir)
    out_dir = Path(args.out_dir) if args.out_dir else (build_dir / "audit")

    if args.exe:
        exe_paths = [Path(p) for p in args.exe]
    else:
        exe_paths = [build_dir / "jcc.exe", build_dir / "jcc_probe.exe"]

    maps_arg = args.map or []
    if maps_arg:
        if len(maps_arg) == len(exe_paths):
            map_paths = [Path(m) for m in maps_arg]
        else:
            parser.error(
                f"--map 数量（{len(maps_arg)}）与 --exe 数量（{len(exe_paths)}）不匹配；"
                "多个 --exe 时 --map 数量必须等于 --exe 数量，或全部省略以自动查找同名 .map"
            )
    else:
        map_paths = []
        for ep in exe_paths:
            mp = ep.with_suffix(".map") if ep.suffix else Path(str(ep) + ".map")
            map_paths.append(mp)

    generated_at = dt.datetime.now().astimezone().isoformat(timespec="seconds")

    secret_key: str | None = None
    secret_source: str | None = None
    fatal_errors: list[str] = []
    precheck_exit2 = False

    if not args.no_secret_scan:
        secret_key, secret_source, secret_err = resolve_secret_source(build_dir, args.secret_file)
        if secret_err:
            fatal_errors.append(secret_err)
            precheck_exit2 = True

    targets: list[dict[str, Any]] = []
    for ep, mp in zip(exe_paths, map_paths):
        if not ep.is_file():
            msg = f"目标 EXE 不存在: {ep}"
            fatal_errors.append(msg)
            targets.append({
                "exePath": str(ep),
                "exeName": ep.name,
                "mapPath": str(mp),
                "pass": False,
                "error": msg,
            })
            continue
        try:
            rep = audit_single_exe(ep, mp, args, secret_key, secret_source)
            targets.append(rep)
        except pefile.PEFormatError as exc:
            msg = f"无法解析为有效 PE 文件: {ep} ({type(exc).__name__})"
            fatal_errors.append(msg)
            targets.append({
                "exePath": str(ep),
                "exeName": ep.name,
                "sha256": None,
                "sizeBytes": ep.stat().st_size if ep.exists() else None,
                "mapPath": str(mp),
                "pass": False,
                "error": msg,
            })
        except OSError as exc:
            msg = f"读取目标 EXE 失败: {ep} ({type(exc).__name__})"
            fatal_errors.append(msg)
            targets.append({
                "exePath": str(ep),
                "exeName": ep.name,
                "mapPath": str(mp),
                "pass": False,
                "error": msg,
            })
        except Exception as exc:
            msg = f"解析/审计 PE 时发生异常: {ep} ({type(exc).__name__}: {exc})"
            fatal_errors.append(_guard_secret_text(msg, [secret_key]))
            targets.append({
                "exePath": str(ep),
                "exeName": ep.name,
                "mapPath": str(mp),
                "pass": False,
                "error": _guard_secret_text(msg, [secret_key]),
            })

    if precheck_exit2 or any(t.get("error") for t in targets):
        exit_code = 2
        overall_ok = False
    elif all(t.get("pass", False) for t in targets):
        exit_code = 0
        overall_ok = True
    else:
        exit_code = 1
        overall_ok = False

    try:
        json_path, _ = _write_outputs(
            out_dir=out_dir,
            targets=targets,
            generated_at=generated_at,
            overall_ok=overall_ok,
            exit_code=exit_code,
            build_dir=build_dir,
            fatal_errors=fatal_errors,
            secret_source=secret_source,
            secret_key=secret_key,
            secret_scan_enabled=not args.no_secret_scan,
        )
    except OSError as exc:
        msg = _guard_secret_text(f"写入审计报告失败: {out_dir} ({type(exc).__name__}: {exc})", [secret_key])
        print(f"AUDIT FAILED (exitCode=2)\n错误: {msg}")
        return 2

    out_lines: list[str] = []
    for t in targets:
        if t.get("error"):
            out_lines.append(f"FAIL {t['exeName']} ERROR={t['error']}")
            continue
        sha16 = (t.get("sha256") or "")[:16]
        proj_objs = ",".join(t.get("projectObjectsInMap", []))
        secret_found_str = "true" if t.get("secretFoundInBinary") else "false"
        status = "PASS" if t.get("pass") else "FAIL"
        out_lines.append(
            f"{status} {t['exeName']} sha256={sha16} importsDlls={t['importStats']['dllCount']} "
            f"mapProjectObjs=[{proj_objs}] urls={len(t.get('urlsFound', []))} "
            f"secretFound={secret_found_str}"
        )
        failed_checks = [k for k, v in t.get("checks", {}).items() if not v]
        if failed_checks:
            detail_parts: list[str] = []
            for fc in failed_checks:
                if fc == "noForbiddenImports":
                    detail_parts.append(
                        f"noForbiddenImports({len(t['forbiddenImports'])}): "
                        + ", ".join(f"{x['dll']}!{x['name']}[{x['category']}]" for x in t["forbiddenImports"][:10])
                    )
                elif fc == "noSuspiciousDllPaths":
                    detail_parts.append(
                        f"noSuspiciousDllPaths(pathViolation={t['importDllPathViolation']}, dllNameHits={t['forbiddenDllNameHits']})"
                    )
                elif fc == "noForbiddenStrings":
                    detail_parts.append(
                        f"noForbiddenStrings({len(t['forbiddenStringsFound'])}): "
                        + ", ".join(f"{x['pattern']}({x['encoding']},n={x['count']})" for x in t["forbiddenStringsFound"][:10])
                    )
                elif fc == "noUrls":
                    detail_parts.append(f"noUrls({len(t['disallowedUrls'])}): {', '.join(t['disallowedUrls'][:10])}")
                elif fc == "noSecretInBinary":
                    detail_parts.append(
                        f"noSecretInBinary(secretAsciiFound={t['secretAsciiFound']}, secretUtf16Found={t['secretUtf16Found']}, secretFoundInBinary: {'true' if t['secretFoundInBinary'] else 'false'})"
                    )
                elif fc == "mapPresentAndValid":
                    detail_parts.append(f"mapPresentAndValid(present={t['mapPresent']}, formatValid={t['mapFormatValid']})")
                elif fc == "mapNoForbiddenObjects":
                    detail_parts.append(f"mapNoForbiddenObjects({len(t['forbiddenObjectsInMap'])}): {t['forbiddenObjectsInMap']}")
                elif fc == "mapNoSdkLibs":
                    detail_parts.append(f"mapNoSdkLibs({len(t['mapLibObjSdkHits'])}): {t['mapLibObjSdkHits'][:5]}")
                elif fc == "mapHasProjectObjects":
                    detail_parts.append("mapHasProjectObjects(0 个项目 .obj)")
                else:
                    detail_parts.append(fc)
            out_lines.append(f"  失败项: {'; '.join(detail_parts)}")

        if t.get("suspiciousImportsInfo"):
            tips = ", ".join(f"{x['name']}" for x in t["suspiciousImportsInfo"])
            out_lines.append(f"  提示（非硬失败）suspiciousImportsInfo: {tips}")
        if t.get("infoMatches"):
            tips = ", ".join(f"{x['pattern']}({x['encoding']},n={x['count']})" for x in t["infoMatches"])
            out_lines.append(f"  提示（非硬失败）infoMatches: {tips}")

    for fe in fatal_errors:
        out_lines.append(f"错误: {fe}")

    if exit_code == 0:
        out_lines.append("AUDIT OK")
    else:
        out_lines.append(f"AUDIT FAILED (exitCode={exit_code})")
    out_lines.append(f"报告路径: {json_path}")

    safe_out = _guard_secret_text("\n".join(out_lines), [secret_key])
    print(safe_out)
    return exit_code


if __name__ == "__main__":
    try:
        sys.exit(main())
    except SystemExit:
        raise
    except Exception as exc:
        print(f"AUDIT FAILED (exitCode=2)\n未预期内部错误类型: {type(exc).__name__}")
        sys.exit(2)

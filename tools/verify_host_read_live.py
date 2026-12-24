#!/usr/bin/env python3
"""Compile and run a read-only C++ HostClientReadBackend smoke check against a benign child process.

Does NOT touch the game process, does NOT write/inject into any process, and cleans up its child.
Writes a JSON report to build/audit/host_live_smoke.json.
"""
from __future__ import annotations

import json
import os
import subprocess
import sys
import time
from pathlib import Path

REPO = Path(r"D:\jcc")
WORK = REPO / "build" / "live_smoke"
OUT_JSON = REPO / "build" / "audit" / "host_live_smoke.json"

CHILD_CODE = r'''
import ctypes, json, sys
N = 200000
small = (ctypes.c_ubyte * 4096)(*[(i * 29 + 7) % 255 + 1 for i in range(4096)])
big = (ctypes.c_ubyte * N)()
for i in range(N):
    big[i] = (i * 131 + (i >> 7) * 17 + 13) % 255 + 1
va_small = ctypes.addressof(small)
va_big = ctypes.addressof(big)
print(json.dumps({"pid": os.getpid() if 'os' in globals() else __import__('os').getpid(),
                  "smallVa": va_small, "bigVa": va_big}), flush=True)
sys.stdin.readline()
'''


def build_smoke(vcvars: str, out_dir: Path) -> Path:
    exe = out_dir / "live_backend_smoke.exe"
    cpp = REPO / "tools" / "live_backend_smoke.cpp"
    lib = REPO / "build" / "jcc_core_read.lib"
    if not lib.exists():
        raise SystemExit(f"missing {lib} (build jcc_core_read first)")
    bat = out_dir / "build_smoke.bat"
    bat.write_text(
        "@echo off\r\n"
        f'call "{vcvars}" >nul\r\n'
        f'cl /nologo /std:c++20 /MT /utf-8 /EHsc /W4 /I"{REPO / "src"}" "{cpp}" "{lib}" '
        f'/Fo"{out_dir / "smoke.obj"}" /Fe"{exe}" /link /SUBSYSTEM:CONSOLE\r\n'
        "exit /b %errorlevel%\r\n",
        encoding="ascii",
    )
    r = subprocess.run(["cmd.exe", "/d", "/c", str(bat)], capture_output=True, text=True, timeout=120)
    if r.returncode != 0 or not exe.exists():
        print(r.stdout[-3000:])
        print(r.stderr[-2000:])
        raise SystemExit(f"cl compile failed rc={r.returncode}")
    return exe


def main() -> int:
    WORK.mkdir(parents=True, exist_ok=True)
    OUT_JSON.parent.mkdir(parents=True, exist_ok=True)
    vcvars = r"C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat"
    smoke_exe = build_smoke(vcvars, WORK)

    env = dict(os.environ, PYTHONIOENCODING="utf-8")
    child = subprocess.Popen(
        [sys.executable, "-c", "import os\n" + CHILD_CODE],
        stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
        text=True, env=env, cwd=str(REPO),
    )
    report = {"ok": False, "checks": []}
    try:
        line = child.stdout.readline()
        if not line:
            err = child.stderr.read()
            raise SystemExit(f"child failed to start: {err}")
        info = json.loads(line.strip())
        pid, va_small, va_big = int(info["pid"]), int(info["smallVa"]), int(info["bigVa"])
        N = 200000
        expected = bytes([(i * 131 + (i >> 7) * 17 + 13) % 255 + 1 for i in range(N)])
        exp_file = WORK / "expected_big.bin"
        exp_file.write_bytes(expected)

        t0 = time.time()
        r1 = subprocess.run(
            [str(smoke_exe), str(pid), hex(va_big), str(N), str(exp_file)],
            capture_output=True, text=True, timeout=60, cwd=str(REPO),
        )
        dt_ms = (time.time() - t0) * 1000.0
        report["checks"].append({
            "name": "cpp_full_read_200KB_and_scatter_isolation",
            "rc": r1.returncode, "ms": round(dt_ms, 1), "stdout": r1.stdout, "stderr": r1.stderr,
        })

        probe = REPO / "build" / "jcc_probe.exe"
        r2 = subprocess.run(
            [str(probe), "--pid", str(pid), "--read", hex(va_small), "256"],
            capture_output=True, text=True, timeout=30, cwd=str(REPO),
        )
        small_first = bytes([(i * 29 + 7) % 255 + 1 for i in range(64)])
        r2_ok = (r2.returncode == 0 and all(f"{b:02X}" in r2.stdout for b in small_first[:8]))
        report["checks"].append({
            "name": "jcc_probe_host_read_valid_va",
            "rc": r2.returncode, "ok": r2_ok, "stdout": r2.stdout[-800:], "stderr": r2.stderr,
        })

        r3 = subprocess.run(
            [str(probe), "--pid", str(pid), "--read", "0x1", "64"],
            capture_output=True, text=True, timeout=30, cwd=str(REPO),
        )
        r3_ok = (r3.returncode != 0)
        report["checks"].append({
            "name": "jcc_probe_host_read_unmapped_fails_closed",
            "rc": r3.returncode, "ok": r3_ok, "stdout": r3.stdout[-500:],
        })

        # Wrong expected StartTime via C++ attach covered in unit tests; check post-exit process gone behavior:
        # brief second small read
        r4 = subprocess.run(
            [str(smoke_exe), str(pid), hex(va_small), "4096",
             str(write_small_expected(WORK))],
            capture_output=True, text=True, timeout=30, cwd=str(REPO),
        )
        report["checks"].append({
            "name": "cpp_small_block_4KB_exact",
            "rc": r4.returncode, "ok": r4.returncode == 0, "stdout": r4.stdout[-600:],
        })

        report["ok"] = (r1.returncode == 0 and r2_ok and r3_ok and r4.returncode == 0)
    finally:
        try:
            if child.stdin:
                child.stdin.close()
        except Exception:
            pass
        try:
            child.wait(timeout=5)
        except Exception:
            child.kill()
            child.wait(timeout=5)

    OUT_JSON.write_text(json.dumps(report, ensure_ascii=False, indent=2), encoding="utf-8")
    print(f"report: {OUT_JSON}, ok={report['ok']}")
    for c in report["checks"]:
        print(f"  {c['name']}: rc={c['rc']}, ms={c.get('ms')}, ok={c.get('ok', c['rc'] == 0)}")
        if not c.get("ok", c["rc"] == 0):
            print(c.get("stdout", "")[-1200:])
            print(c.get("stderr", "")[-600:])
    return 0 if report["ok"] else 1


def write_small_expected(work: Path) -> Path:
    p = work / "expected_small.bin"
    p.write_bytes(bytes([(i * 29 + 7) % 255 + 1 for i in range(4096)]))
    return p


if __name__ == "__main__":
    raise SystemExit(main())

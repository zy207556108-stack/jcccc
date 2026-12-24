#!/usr/bin/env python3
"""Idempotently start the resident DEV_TAO_VM driver host (jcc_drv_host.exe).

Uses CREATE_NO_WINDOW | CREATE_NEW_PROCESS_GROUP and file-backed stdout/stderr so the
host does not share a console lifecycle with the calling shell. If a responsive host
already exists, prints its PID and exits without starting a duplicate.
"""

from __future__ import annotations

import csv
import io
import subprocess
import sys
import time
from pathlib import Path


def running_host_pids() -> list[int]:
    out = subprocess.run(
        ["tasklist", "/FI", "IMAGENAME eq jcc_drv_host.exe", "/FO", "CSV", "/NH"],
        capture_output=True, text=True, timeout=15,
    ).stdout
    pids: list[int] = []
    for row in csv.reader(io.StringIO(out)):
        if len(row) >= 2 and row[0].strip().lower() == "jcc_drv_host.exe":
            try:
                pids.append(int(row[1].strip()))
            except ValueError:
                pass
    return pids


def main() -> int:
    repo = Path(__file__).resolve().parent.parent
    base = repo / "build" / "drv_host"
    base.mkdir(parents=True, exist_ok=True)
    exe = repo / "build" / "jcc_drv_host.exe"
    if not exe.exists():
        print(f"missing executable: {exe}; build it with build.bat first", file=sys.stderr)
        return 2

    pids = running_host_pids()
    if pids:
        try:
            r = subprocess.run([str(exe), "send", "status", "8"], capture_output=True, text=True, timeout=15)
            if r.returncode == 0:
                print(f"driver host already running and responsive, PID(s)={pids}")
                print(r.stdout)
                return 0
        except Exception:
            pass
        print(f"unresponsive existing host process(es) found: {pids}; not starting a duplicate", file=sys.stderr)
        return 3

    stamp = time.strftime("%Y%m%d-%H%M%S")
    out_path = base / f"stdout-{stamp}.log"
    err_path = base / f"stderr-{stamp}.log"
    flags = 0x08000000 | 0x00000200  # CREATE_NO_WINDOW | CREATE_NEW_PROCESS_GROUP
    with open(out_path, "wb") as out_f, open(err_path, "wb") as err_f:
        proc = subprocess.Popen(
            [str(exe), "serve", str(base)],
            cwd=str(repo),
            stdin=subprocess.DEVNULL,
            stdout=out_f,
            stderr=err_f,
            creationflags=flags,
            close_fds=True,
        )

    deadline = time.time() + 90
    while time.time() < deadline:
        if proc.poll() is not None:
            print(f"host exited early with code {proc.returncode}; see {out_path}", file=sys.stderr)
            return 1
        status_file = base / "status.txt"
        text = status_file.read_text(encoding="utf-8", errors="replace").strip() if status_file.exists() else ""
        if text.startswith("READY"):
            print(f"driver host READY, PID={proc.pid}, logs={out_path}")
            return 0
        if text.startswith("FAILED"):
            init_res = (base / "init_result.txt").read_text(encoding="utf-8", errors="replace") if (base / "init_result.txt").exists() else text
            print(f"driver init FAILED (host process kept alive for commands), PID={proc.pid}:\n{init_res}", file=sys.stderr)
            return 1
        time.sleep(1)

    print(f"host did not reach READY within 90s, PID={proc.pid}; see {out_path}", file=sys.stderr)
    return 4


if __name__ == "__main__":
    raise SystemExit(main())

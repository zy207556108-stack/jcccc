#!/usr/bin/env python3
"""Fast read-only batch reader driving resident jcc_drv_host `scatter` and `read` commands."""

from __future__ import annotations

import csv
import subprocess
from pathlib import Path

MIN_USER_VA = 0x10000
MAX_USER_VA = 0x0000800000000000


def is_user_va(p: int) -> bool:
    return MIN_USER_VA <= p < MAX_USER_VA


def is_aligned_ptr(p: int) -> bool:
    return is_user_va(p) and (p & 7) == 0


class ScatterReader:
    def __init__(self, work_dir: Path, exe: str = r"D:\jcc\build\jcc_drv_host.exe"):
        self.exe = exe
        self.work_dir = Path(work_dir)
        self.work_dir.mkdir(parents=True, exist_ok=True)
        self.pairs_path = self.work_dir / "scatter_pairs.txt"
        self.bin_path = self.work_dir / "scatter_out.bin"
        self.ok_path = self.work_dir / "scatter_ok.bin"
        self.read_tmp = self.work_dir / "direct_read.bin"
        self.req_count = 0

    def send(self, cmd: str, timeout: int = 60) -> tuple[int, str]:
        r = subprocess.run(
            [self.exe, "send", cmd, str(timeout)],
            capture_output=True, text=True, timeout=timeout + 20,
        )
        return r.returncode, (r.stdout or "") + (r.stderr or "")

    def read_big(self, va: int, size: int, timeout: int = 60) -> bytes | None:
        out = self.read_tmp
        map_path = Path(str(out) + ".map.csv")
        for p in (out, map_path):
            try:
                p.unlink()
            except FileNotFoundError:
                pass
        rc, text = self.send(f"read {va:#x} {size} {out.as_posix()}", timeout)
        if rc != 0 or not out.exists():
            return None
        data = out.read_bytes()
        failed: set[int] = set()
        if map_path.exists():
            with open(map_path, encoding="utf-8", errors="replace") as f:
                for row in csv.DictReader(f):
                    try:
                        sp = int(row["startPage"])
                        cp = int(row["countPages"])
                        failed.update(range(sp, sp + cp))
                    except (KeyError, TypeError, ValueError):
                        continue
        if not failed:
            return data if len(data) == size else data[:size].ljust(size, b"\0")
        buf = bytearray(data[:size].ljust(size, b"\0"))
        return bytes(buf)

    def scatter(self, pairs: list[tuple[int, int]], batch_size: int = 20000, timeout: int = 120) -> list[bytes | None]:
        results: list[bytes | None] = [None] * len(pairs)
        for base in range(0, len(pairs), batch_size):
            sub = pairs[base : base + batch_size]
            with open(self.pairs_path, "w", encoding="ascii") as f:
                f.write("\n".join(f"{va} {sz}" for va, sz in sub))
            rc, text = self.send(f"scatter {self.pairs_path.as_posix()} {self.bin_path.as_posix()} {self.ok_path.as_posix()}", timeout)
            if rc != 0 or not self.bin_path.exists() or not self.ok_path.exists():
                raise RuntimeError(f"scatter command failed rc={rc}: {text[-300:]}")
            okb = self.ok_path.read_bytes()
            data = self.bin_path.read_bytes()
            if len(okb) != len(sub):
                raise RuntimeError(f"scatter ok length mismatch {len(okb)} != {len(sub)}")
            pos = 0
            for i, (_, sz) in enumerate(sub):
                if i < len(okb) and okb[i] == 1 and pos + sz <= len(data):
                    results[base + i] = data[pos : pos + sz]
                pos += sz
            self.req_count += 1
        return results

    def cstr(self, va: int, max_len: int = 96, pool_base: int = 0, pool: bytes | None = None) -> str:
        if not is_user_va(va):
            return ""
        if pool is not None and pool_base <= va < pool_base + len(pool):
            off = va - pool_base
            raw = pool[off : min(len(pool), off + max_len)]
            return raw.split(b"\0", 1)[0].decode("utf-8", errors="replace")
        n = min(max_len, 0x1000 - (va & 0xFFF))
        outs = self.scatter([(va, n)], timeout=30)
        if not outs or not outs[0]:
            return ""
        return outs[0].split(b"\0", 1)[0].decode("utf-8", errors="replace")

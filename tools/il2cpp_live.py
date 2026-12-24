#!/usr/bin/env python3
"""Read-only IL2CPP live context on resident host scatter, with per-round page cache."""

from __future__ import annotations

import re
import struct
from pathlib import Path

from scatter_io import ScatterReader, is_aligned_ptr, is_user_va

STR_OFF = 0x2CA040
STR_SIZE = 0x1150798
PAGE = 0x1000


def u64b(b: bytes, o: int = 0) -> int:
    return struct.unpack_from("<Q", b, o)[0]


def i32b(b: bytes, o: int = 0) -> int:
    return struct.unpack_from("<i", b, o)[0]


def u32b(b: bytes, o: int = 0) -> int:
    return struct.unpack_from("<I", b, o)[0]


def i16b(b: bytes, o: int = 0) -> int:
    return struct.unpack_from("<h", b, o)[0]


def f32b(b: bytes, o: int = 0) -> float:
    return struct.unpack_from("<f", b, o)[0]


class PageMem:
    """4KB page cache backed by batched scatter of arbitrary pages; flush() per poll round."""

    def __init__(self, sr: ScatterReader):
        self.sr = sr
        self.pages: dict[int, bytes | None] = {}

    def flush(self) -> None:
        self.pages.clear()

    def prefetch(self, ranges: list[tuple[int, int]]) -> None:
        want: set[int] = set()
        for va, size in ranges:
            if size <= 0 or va < 0x10000 or va >= MAX_USER_VA:
                continue
            p0 = va & ~(PAGE - 1)
            p1 = (va + size - 1) & ~(PAGE - 1)
            for p in range(p0, p1 + 1, PAGE):
                if p not in self.pages:
                    want.add(p)
        if not want:
            return
        sp = sorted(want)
        for base in range(0, len(sp), 4000):
            sub = sp[base : base + 4000]
            outs = self.sr.scatter([(p, PAGE) for p in sub], batch_size=2000, timeout=120)
            for p, b in zip(sub, outs):
                self.pages[p] = b if b and len(b) == PAGE else None

    def get(self, va: int, size: int) -> bytes | None:
        if size <= 0:
            return b""
        end = va + size
        p0 = va & ~(PAGE - 1)
        p1 = (end - 1) & ~(PAGE - 1)
        missing = [p for p in range(p0, p1 + 1, PAGE) if p not in self.pages]
        if missing:
            self.prefetch([(va, size)])
        out = bytearray()
        for p in range(p0, p1 + 1, PAGE):
            buf = self.pages.get(p)
            if buf is None:
                return None
            s = max(va - p, 0)
            e = min(end - p, PAGE)
            out.extend(buf[s:e])
        return bytes(out)

    def u64(self, va: int) -> int:
        b = self.get(va, 8)
        return u64b(b) if b and len(b) == 8 else 0

    def u32(self, va: int) -> int:
        b = self.get(va, 4)
        return u32b(b) if b and len(b) == 4 else 0

    def i32(self, va: int) -> int:
        b = self.get(va, 4)
        return i32b(b) if b and len(b) == 4 else 0


class LiveContext:
    def __init__(self, pid: int = 4348, work_dir: str | Path = r"D:\jcc\build\scatter_work"):
        self.sr = ScatterReader(work_dir)
        rc, att = self.sr.send(f"attach {pid}", 30)
        if rc != 0 or "OK attached" not in att:
            raise RuntimeError("attach failed: " + att)
        self.pid = pid
        self.ga_base = int(re.search(r"gaBase=(0x[0-9A-Fa-f]+)", att).group(1), 16)
        self.s_gm = int(re.search(r"s_GlobalMetadata=(0x[0-9A-Fa-f]+)", att).group(1), 16)
        self.cr3 = int(re.search(r"cr3=(0x[0-9A-Fa-f]+)", att).group(1), 16)
        self.mem = PageMem(self.sr)

        self.pool_va = self.s_gm + STR_OFF
        self.pool = self.sr.read_big(self.pool_va, STR_SIZE, timeout=60) or b""
        self.str_extra: dict[str, str] = {}

        asm_begin = self.mem.u64(self.ga_base + 0xB0C8A28)
        asm_end = self.mem.u64(self.ga_base + 0xB0C8A30)
        asm_cnt = (asm_end - asm_begin) // 8
        ab = self.sr.read_big(asm_begin, asm_cnt * 8) or b""
        asm_ptrs = [u64b(ab, i * 8) for i in range(len(ab) // 8) if is_user_va(u64b(ab, i * 8))]
        ah = self.sr.scatter([(a, 0x40) for a in asm_ptrs])
        im_ptrs = []
        for b in ah:
            if b and len(b) >= 0x40 and is_user_va(u64b(b, 0)):
                im_ptrs.append(u64b(b, 0))
        im_ptrs = list(dict.fromkeys(im_ptrs))
        ih = self.sr.scatter([(im, 0x40) for im in im_ptrs])
        im_rows = []
        tips = []
        for im, b in zip(im_ptrs, ih):
            if b and len(b) >= 0x40:
                im_rows.append((im, u64b(b, 0), u32b(b, 0x18), u64b(b, 0x28)))
                tips.append(u64b(b, 0x28))
        tip_vals = self.sr.scatter([(t, 8) for t in tips])
        tip_map = {t: (u32b(v) if v else 0) for t, v in zip(tips, tip_vals)}
        self.image_name: dict[int, str] = {}
        slot_hi = 0
        for im, iname_p, tc, tip in im_rows:
            ts = tip_map.get(tip, 0)
            self.image_name[im] = self.str_at(iname_p, 96)
            if 0 < tc < 1_000_000 and 0 <= ts < 2_000_000:
                slot_hi = max(slot_hi, ts + tc)

        self.cls_cache_ptr = self.mem.u64(self.ga_base + 0xB0C97E8)
        self.slot_count = min(max(slot_hi, 65536), 500000)
        cc = self.sr.read_big(self.cls_cache_ptr, self.slot_count * 8) or b""
        seen = set()
        self.klass_to_ti: dict[int, int] = {}
        for i in range(len(cc) // 8):
            kp = u64b(cc, i * 8)
            if is_user_va(kp):
                seen.add(kp)
                if kp not in self.klass_to_ti:
                    self.klass_to_ti[kp] = i
        uk = sorted(seen)
        kh_list = self.sr.scatter([(k, 0x140) for k in uk], batch_size=8000)
        self.kh = {k: b for k, b in zip(uk, kh_list) if b and len(b) == 0x140}

        extra_ptrs = set()
        for b in self.kh.values():
            for off in (0x10, 0x18):
                p = u64b(b, off)
                if is_user_va(p) and not (self.pool_va <= p < self.pool_va + len(self.pool)):
                    extra_ptrs.add(p)
        self._prefetch_strs(extra_ptrs)

        self.kinfo: dict[int, dict] = {}
        for k, b in self.kh.items():
            np, nsp = u64b(b, 0x10), u64b(b, 0x18)
            self.kinfo[k] = {
                "klass": k,
                "ti": self.klass_to_ti.get(k, -1),
                "image": u64b(b, 0),
                "imageName": self.image_name.get(u64b(b, 0), ""),
                "name": self.str_at(np, 96),
                "ns": self.str_at(nsp, 64),
                "parent": u64b(b, 0x58),
                "fields": u64b(b, 0x80),
                "sf": u64b(b, 0xB8),
                "instSz": i32b(b, 0xF8),
                "fc": struct.unpack_from("<H", b, 0x124)[0],
                "init": b[0x136],
            }
        self.klass_set = set(self.kinfo.keys())

        fc_classes = [c for c in self.kinfo.values() if c["fc"] > 0 and is_user_va(c["fields"]) and (c["init"] & 1)]
        fb_list = self.sr.scatter([(c["fields"], min(c["fc"], 1024) * 0x20) for c in fc_classes], batch_size=8000)
        raw_frefs = {}
        fnps = set()
        tps = set()
        for c, fb in zip(fc_classes, fb_list):
            n = min(c["fc"], 1024)
            if not fb or len(fb) < n * 0x20:
                continue
            arr = []
            for i in range(n):
                np, tp = u64b(fb, i * 0x20), u64b(fb, i * 0x20 + 8)
                off = i32b(fb, i * 0x20 + 0x18)
                arr.append((np, tp, off))
                if is_user_va(np) and not (self.pool_va <= np < self.pool_va + len(self.pool)):
                    fnps.add(np)
                if is_user_va(tp):
                    tps.add(tp)
            raw_frefs[c["klass"]] = arr
        self._prefetch_strs(fnps)

        tp_vals = {}
        tp_list = sorted(tps)
        for base in range(0, len(tp_list), 20000):
            sub = tp_list[base : base + 20000]
            outs = self.sr.scatter([(tp + 8, 4) for tp in sub], batch_size=10000)
            for tp, b in zip(sub, outs):
                tp_vals[tp] = u32b(b) if b and len(b) >= 4 else 0

        self.cls_fields: dict[int, list[dict]] = {}
        for k, arr in raw_frefs.items():
            out = []
            for np, tp, off in arr:
                t8 = tp_vals.get(tp, 0)
                attrs = t8 & 0xFFFF
                out.append({
                    "name": self.str_at(np, 64), "off": off, "static": bool(attrs & 0x50),
                    "attrs": attrs, "typeEnum": (t8 >> 16) & 0xFF, "typePtr": tp,
                })
            self.cls_fields[k] = out
        self._all_fields_cache: dict[int, list[dict]] = {}
        self._kname_cache: dict[int, str] = {}
        self._str_obj_cache: dict[int, str] = {}

    def _prefetch_strs(self, ptrs) -> None:
        todo = [p for p in set(ptrs) if p not in self.str_extra]
        for base in range(0, len(todo), 20000):
            sub = todo[base : base + 20000]
            outs = self.sr.scatter([(p, 64) for p in sub], batch_size=10000)
            for p, b in zip(sub, outs):
                self.str_extra[p] = b.split(b"\0", 1)[0].decode("utf-8", errors="replace") if b else ""

    def str_at(self, va: int, max_len: int = 96) -> str:
        if not va or not is_user_va(va):
            return ""
        if self.pool_va <= va < self.pool_va + len(self.pool):
            off = va - self.pool_va
            return self.pool[off : min(len(self.pool), off + max_len)].split(b"\0", 1)[0].decode("utf-8", errors="replace")
        if va not in self.str_extra:
            b = self.mem.get(va, min(max_len, PAGE - (va & (PAGE - 1))))
            self.str_extra[va] = b.split(b"\0", 1)[0].decode("utf-8", errors="replace") if b else ""
        return self.str_extra[va]

    def u64(self, va: int) -> int:
        return self.mem.u64(va)

    def u32(self, va: int) -> int:
        return self.mem.u32(va)

    def i32(self, va: int) -> int:
        return self.mem.i32(va)

    def ensure_klass_loaded(self, k: int) -> bool:
        if not is_aligned_ptr(k):
            return False
        if k not in self.kinfo:
            b = self.mem.get(k, 0x140)
            if not b or len(b) < 0x140:
                return False
            np, nsp = u64b(b, 0x10), u64b(b, 0x18)
            self.mem.prefetch([(np, 96), (nsp, 64)])
            self.kh[k] = b
            self.kinfo[k] = {
                "klass": k,
                "ti": -1,
                "image": u64b(b, 0),
                "imageName": "",
                "name": self.str_at(np, 96),
                "ns": self.str_at(nsp, 64),
                "parent": u64b(b, 0x58),
                "fields": u64b(b, 0x80),
                "sf": u64b(b, 0xB8),
                "instSz": i32b(b, 0xF8),
                "fc": struct.unpack_from("<H", b, 0x124)[0],
                "init": b[0x136],
            }
            self.klass_set.add(k)
        if k in self.cls_fields:
            return True
        c = self.kinfo[k]
        fc = min(c["fc"], 1024)
        if fc == 0 or not is_user_va(c["fields"]):
            self.cls_fields[k] = []
            return True
        fb = self.mem.get(c["fields"], fc * 0x20)
        if not fb or len(fb) < fc * 0x20:
            self.cls_fields[k] = []
            return True
        raw = []
        need_str = []
        need_tp = []
        for i in range(fc):
            np, tp = u64b(fb, i * 0x20), u64b(fb, i * 0x20 + 8)
            off = i32b(fb, i * 0x20 + 0x18)
            raw.append((np, tp, off))
            if is_user_va(np) and not (self.pool_va <= np < self.pool_va + len(self.pool)):
                need_str.append(np)
            if is_user_va(tp):
                need_tp.append(tp + 8)
        self.mem.prefetch([(p, 64) for p in need_str] + [(p, 4) for p in need_tp])
        out = []
        for np, tp, off in raw:
            t8 = self.mem.u32(tp + 8) if is_user_va(tp) else 0
            attrs = t8 & 0xFFFF
            out.append({
                "name": self.str_at(np, 64), "off": off, "static": bool(attrs & 0x50),
                "attrs": attrs, "typeEnum": (t8 >> 16) & 0xFF, "typePtr": tp,
            })
        self.cls_fields[k] = out
        return True

    def all_fields(self, k: int, _d: int = 0) -> list[dict]:
        if _d > 32 or not self.ensure_klass_loaded(k):
            return []
        if _d == 0 and k in self._all_fields_cache:
            return self._all_fields_cache[k]
        res = []
        p = self.kinfo[k]["parent"]
        if p and p != k:
            res.extend(self.all_fields(p, _d + 1))
        res.extend(self.cls_fields.get(k, []))
        if _d == 0:
            self._all_fields_cache[k] = res
        return res

    def fmap(self, k: int, include_static: bool = False) -> dict[str, dict]:
        out = {}
        for f in self.all_fields(k):
            if include_static or not f["static"]:
                if f["name"] and f["name"] not in out:
                    out[f["name"]] = f
        return out

    def find_classes(self, name: str, ns: str | None = None) -> list[int]:
        return [k for k, c in self.kinfo.items() if c["name"] == name and (ns is None or c["ns"] == ns) and c["init"]]

    def obj_klass(self, va: int) -> int:
        if not is_aligned_ptr(va):
            return 0
        return self.mem.u64(va)

    def obj_klass_many(self, vas: list[int]) -> dict[int, int]:
        vas = [v for v in vas if is_aligned_ptr(v)]
        self.mem.prefetch([(v, 8) for v in vas])
        return {v: self.mem.u64(v) for v in vas}

    def klass_name_of_obj(self, obj_va: int) -> str:
        k = self.obj_klass(obj_va)
        if k not in self._kname_cache:
            self._kname_cache[k] = self.kinfo.get(k, {}).get("name", "") or f"?{k:#x}"
        return self._kname_cache[k]

    def read_csharp_string(self, str_va: int, max_chars: int = 256) -> str:
        if not is_aligned_ptr(str_va):
            return ""
        if str_va not in self._str_obj_cache:
            hdr = self.mem.get(str_va, 0x14)
            if not hdr or len(hdr) < 0x14:
                return ""
            n = i32b(hdr, 0x10)
            if n < 0 or n > max_chars:
                return ""
            if n == 0:
                return ""
            b = self.mem.get(str_va + 0x14, n * 2)
            self._str_obj_cache[str_va] = b.decode("utf-16-le", errors="replace") if b else ""
        return self._str_obj_cache[str_va]

    def flush(self) -> None:
        self.mem.flush()
        self._str_obj_cache.clear()

    def list_info(self, list_va: int, max_elems: int = 4096) -> tuple[int, int, int, list[int]]:
        lk = self.obj_klass(list_va)
        fm = self.fmap(lk) if lk else {}
        items_off = fm.get("items", fm.get("_items", {"off": 0x10}))["off"]
        size_off = fm.get("size", fm.get("_size", {"off": 0x18}))["off"]
        if items_off < 0 or size_off < 0 or max(items_off, size_off) > 0x100:
            items_off, size_off = 0x10, 0x18
        raw = self.mem.get(list_va, max(items_off, size_off) + 8)
        if not raw:
            return 0, -1, -1, []
        items_p = u64b(raw, items_off)
        size = i32b(raw, size_off)
        if not is_user_va(items_p) or size < 0 or size > 1_000_000:
            return items_p, size, -1, []
        max_len = self.mem.u64(items_p + 0x18) if is_user_va(items_p + 0x18) else 0
        n = min(size, max_len, max_elems)
        elems = []
        if n > 0:
            eb = self.mem.get(items_p + 0x20, n * 8)
            if eb:
                elems = [u64b(eb, i * 8) for i in range(min(n, len(eb) // 8))]
        return items_p, size, max_len, elems

    def scan_objects_in_window(self, target_klass: int, center_va: int, radius: int = 0x800000) -> list[int]:
        p0 = max(0x10000, (center_va - radius) & ~0xFFF)
        p1 = min(MAX_USER_VA, (center_va + radius + 0xFFF) & ~0xFFF)
        # Fetch pages in page-sized scatter pairs directly (no run merging needed for scatter)
        page_list = list(range(p0, p1, 0x1000))
        hits = []
        for base in range(0, len(page_list), 4000):
            sub = page_list[base : base + 4000]
            outs = self.sr.scatter([(p, PAGE) for p in sub], batch_size=2000, timeout=120)
            for p, b in zip(sub, outs):
                if not b or len(b) != PAGE:
                    self.mem.pages[p] = None
                    continue
                self.mem.pages[p] = b
                for off in range(0, PAGE - 7, 8):
                    if u64b(b, off) == target_klass:
                        hits.append(p + off)
        if not hits:
            return []
        kmap = self.obj_klass_many(hits)
        return [h for h in hits if kmap.get(h) == target_klass]


MAX_USER_VA = 0x0000800000000000

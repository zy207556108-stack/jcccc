#!/usr/bin/env python3
"""Read-only live IL2CPP snapshot via the resident jcc_drv_host `read`/`attach` commands.

Works around drv_host.cpp inline walker limits without reinitializing the driver:
- no 4-byte alignment filter on `char*` strings (FieldInfo.name / klass->name are unaligned)
- string reads use full-page host `read` (not tiny 2-byte scatter entries)
- classCache slot count comes from image typeStart+typeCount, not custom header offsets
- static flag uses FieldAttributes Static(0x10)/Literal(0x40) in Il2CppType attrs at type+8
- BFS object children are validated by [child] being a known Il2CppClass pointer
"""

from __future__ import annotations

import argparse
import csv
import datetime as dt
import hashlib
import json
import re
import shutil
import struct
import subprocess
import time
from collections import deque
from pathlib import Path

PAGE = 0x1000
MIN_USER_VA = 0x10000
MAX_USER_VA = 0x0000800000000000


def is_user_va(p: int) -> bool:
    return MIN_USER_VA <= p < MAX_USER_VA


def is_aligned_obj_ptr(p: int) -> bool:
    return is_user_va(p) and (p & 7) == 0


class HostClient:
    def __init__(self, exe: Path):
        self.exe = exe
        self.req_count = 0

    def send(self, cmd: str, timeout: int = 60) -> tuple[int, str]:
        r = subprocess.run(
            [str(self.exe), "send", cmd, str(timeout)],
            capture_output=True, text=True, timeout=timeout + 30,
        )
        return r.returncode, r.stdout + r.stderr

    def read_chunk(self, va: int, size: int, out_path: Path, timeout: int = 120, attempts: int = 6):
        map_path = Path(str(out_path) + ".map.csv")
        last_err = ""
        for attempt in range(attempts):
            for p in (out_path, map_path):
                try:
                    p.unlink()
                except FileNotFoundError:
                    pass
            out_path.parent.mkdir(parents=True, exist_ok=True)
            self.req_count += 1
            rc, text = self.send(f"read {va:#x} {size} {out_path.as_posix()}", timeout)
            if rc != 0 or not out_path.exists():
                last_err = f"rc={rc} out={text[-200:]!r}"
                time.sleep(0.25)
                continue
            data = out_path.read_bytes()
            if len(data) != size:
                last_err = f"short file len={len(data)} expected={size}"
                time.sleep(0.25)
                continue
            failed: set[int] = set()
            if map_path.exists():
                with open(map_path, encoding="utf-8", errors="replace") as f:
                    for row in csv.DictReader(f):
                        try:
                            sp = int(row["startPage"])
                            cp = int(row["countPages"])
                        except (KeyError, TypeError, ValueError):
                            continue
                        failed.update(range(sp, sp + cp))
            return data, failed
        raise RuntimeError(f"host read transport failed after {attempts} attempts va={va:#x} size={size}: {last_err}")


class PageReader:
    def __init__(self, host: HostClient, cache_dir: Path, max_chunk_bytes: int = 8 * 1024 * 1024, merge_gap_bytes: int = 256 * 1024):
        self.host = host
        self.cache_dir = cache_dir
        self.max_chunk_bytes = (max_chunk_bytes // PAGE) * PAGE
        self.merge_gap_bytes = merge_gap_bytes
        self.pages: dict[int, bytes | None] = {}
        self.bytes_fetched = 0
        self.n_chunks = 0
        self.tmp_bin = cache_dir / "_chunk.bin"

    def _fetch_range(self, va: int, size: int) -> None:
        data, failed = self.host.read_chunk(va, size, self.tmp_bin)
        total_pages = (size + PAGE - 1) // PAGE
        for i in range(total_pages):
            pva = va + i * PAGE
            if pva in self.pages:
                continue
            if i in failed:
                self.pages[pva] = None
            else:
                seg = data[i * PAGE : (i + 1) * PAGE]
                self.pages[pva] = seg if len(seg) == PAGE else None
        self.bytes_fetched += size
        self.n_chunks += 1
        if self.n_chunks % 20 == 0:
            print(f"[reader] chunks={self.n_chunks} fetchedMB={self.bytes_fetched / 1048576:.1f} cachedPages={len(self.pages)}", flush=True)

    def prefetch(self, ranges: list[tuple[int, int]]) -> None:
        want: set[int] = set()
        for va, size in ranges:
            if size <= 0 or va < MIN_USER_VA or va >= MAX_USER_VA:
                continue
            p0 = va & ~(PAGE - 1)
            p1 = (va + size - 1) & ~(PAGE - 1)
            for p in range(p0, p1 + 1, PAGE):
                if p not in self.pages:
                    want.add(p)
        if not want:
            return
        sp = sorted(want)
        spans: list[tuple[int, int]] = []
        start = prev = sp[0]
        max_step = self.merge_gap_bytes + PAGE
        for p in sp[1:]:
            if (p - prev) <= max_step:
                prev = p
            else:
                spans.append((start, prev + PAGE))
                start = prev = p
        spans.append((start, prev + PAGE))

        for rva, rend in spans:
            cur = rva
            while cur < rend:
                chunk_len = min(self.max_chunk_bytes, rend - cur)
                chunk_len = (chunk_len // PAGE) * PAGE
                if chunk_len == 0:
                    break
                self._fetch_range(cur, chunk_len)
                cur += chunk_len

    def get(self, va: int, size: int) -> bytes | None:
        if size <= 0:
            return b""
        end = va + size
        p0 = va & ~(PAGE - 1)
        p1 = (end - 1) & ~(PAGE - 1)
        if any(p not in self.pages for p in range(p0, p1 + 1, PAGE)):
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

    def u64(self, va: int) -> int | None:
        b = self.get(va, 8)
        return struct.unpack("<Q", b)[0] if b and len(b) == 8 else None

    def u32(self, va: int) -> int | None:
        b = self.get(va, 4)
        return struct.unpack("<I", b)[0] if b and len(b) == 4 else None

    def get_str(self, va: int, max_len: int = 96) -> str:
        if not is_user_va(va):
            return ""
        avail_in_page = PAGE - (va & (PAGE - 1))
        n = min(max_len, avail_in_page)
        b = self.get(va, n)
        if b is None and n < max_len:
            b = self.get(va, max_len)
        if not b:
            return ""
        s = b.split(b"\0", 1)[0]
        return s.decode("utf-8", errors="replace")


def sha256_file(p: Path) -> str:
    h = hashlib.sha256()
    with open(p, "rb") as f:
        for blk in iter(lambda: f.read(1 << 20), b""):
            h.update(blk)
    return h.hexdigest()


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--pid", type=int, default=0)
    ap.add_argument("--out", type=Path, default=None)
    ap.add_argument("--max-objects", type=int, default=20000)
    ap.add_argument("--max-depth", type=int, default=6)
    ap.add_argument("--max-obj-bytes", type=lambda s: int(s, 0), default=0x800)
    ap.add_argument("--max-probes", type=int, default=3_000_000)
    ap.add_argument("--seed-run1", type=Path, default=Path(r"D:\jcc\data\dumps\live\run1-20261224-015959"))
    args = ap.parse_args()

    t_start = time.time()
    ts = dt.datetime.now().strftime("%Y%m%d-%H%M%S")
    out_dir = args.out or Path(rf"D:\jcc\data\dumps\live\full-{ts}")
    out_dir.mkdir(parents=True, exist_ok=True)
    cache_dir = out_dir / "_page_cache_tmp"
    cache_dir.mkdir(parents=True, exist_ok=True)

    host = HostClient(Path(r"D:\jcc\build\jcc_drv_host.exe"))
    rc, status = host.send("status", 20)
    print(status.strip(), flush=True)
    if rc != 0 or "MemReady=1" not in status:
        raise SystemExit("host status not ready")

    rc, att = host.send(f"attach {args.pid}" if args.pid else "attach", 60)
    print(att.strip(), flush=True)
    if rc != 0 or "OK attached" not in att:
        raise SystemExit("attach failed")
    m_ga = re.search(r"gaBase=(0x[0-9A-Fa-f]+)", att)
    m_sz = re.search(r"gaSize=(0x[0-9A-Fa-f]+)", att)
    m_cr3 = re.search(r"cr3=(0x[0-9A-Fa-f]+)", att)
    m_pid = re.search(r"pid=(\d+)", att)
    m_meta = re.search(r"s_GlobalMetadata=(0x[0-9A-Fa-f]+)", att)
    magic = re.search(r"magic=(0x[0-9A-Fa-f]+)", att)
    ver = re.search(r"ver=(\d+)", att)
    ga_base = int(m_ga.group(1), 16) if m_ga else 0
    ga_size = int(m_sz.group(1), 16) if m_sz else 0
    cr3 = m_cr3.group(1) if m_cr3 else ""
    pid = int(m_pid.group(1)) if m_pid else 0
    s_gm = int(m_meta.group(1), 16) if m_meta else 0
    magic_s = magic.group(1) if magic else "0x0"
    ver_n = int(ver.group(1)) if ver else 0
    if magic_s.lower() != "0xfab11baf" or ver_n != 31 or not ga_base:
        raise SystemExit(f"anchor mismatch: gaBase={ga_base:#x} magic={magic_s} ver={ver_n}")

    reader = PageReader(host, cache_dir)

    for name in ["modules.csv", "runtime_metadata.bin", "runtime_metadata.bin.map.csv", "runtime_meta_header.bin"]:
        src = args.seed_run1 / name
        if src.exists():
            shutil.copyfile(src, out_dir / name)

    h0 = reader.get(ga_base, 0x1000)
    if not h0:
        raise SystemExit("cannot read GA PE header")
    pe_off = struct.unpack_from("<I", h0, 0x3C)[0]
    if pe_off < 0x40 or pe_off > 0x100000:
        raise SystemExit(f"unexpected e_lfanew={pe_off:#x}")
    sec_count0, opt_size0 = struct.unpack_from("<HH", h0, pe_off + 6) if pe_off + 0x18 <= len(h0) else (0, 0)
    sec_tab0 = pe_off + 24 + opt_size0
    need_hdr = max(0x1000, min(sec_tab0 + max(sec_count0, 1) * 40 + 0x40, 0x100000))
    hdr = reader.get(ga_base, need_hdr)
    if not hdr or len(hdr) < need_hdr:
        raise SystemExit("cannot read full GA section headers")
    (out_dir / "ga_pe_headers.bin").write_bytes(hdr)
    sec_count, opt_size = struct.unpack_from("<HH", hdr, pe_off + 6)
    if sec_count == 0 or sec_count > 8192:
        raise SystemExit(f"unexpected sec_count={sec_count}")
    sec_tab = pe_off + 24 + opt_size
    print(f"PE peOff={pe_off:#x} secCount={sec_count} secTableEnd={sec_tab + sec_count * 40:#x}", flush=True)
    sec_ranges = {}
    for i in range(sec_count):
        so = sec_tab + i * 40
        sname = hdr[so : so + 8].split(b"\0", 1)[0].decode("ascii", errors="replace")
        vsize, vaddr = struct.unpack_from("<II", hdr, so + 8)
        if sname in (".data", ".rdata"):
            dsize = min(vsize, 64 * 1024 * 1024)
            sec_ranges[sname] = (ga_base + vaddr, dsize)
    for sname, fname in [(".data", "ga_data.bin"), (".rdata", "ga_rdata.bin")]:
        if sname not in sec_ranges:
            continue
        sva, dsize = sec_ranges[sname]
        reader.prefetch([(sva, dsize)])
        blob = bytearray()
        failed_pages = []
        p0 = sva & ~(PAGE - 1)
        for off in range(0, dsize, PAGE):
            pg = reader.pages.get(p0 + off)
            if pg is None:
                failed_pages.append(off // PAGE)
                blob.extend(b"\0" * min(PAGE, dsize - off))
            else:
                blob.extend(pg[: min(PAGE, dsize - off)])
        (out_dir / fname).write_bytes(bytes(blob[:dsize]))
        map_lines = ["startPage,countPages\n"] + [f"{p},1\n" for p in failed_pages]
        (out_dir / (fname + ".map.csv")).write_text("".join(map_lines), encoding="utf-8")
        print(f"dumped {fname} size={dsize} failedPages={len(failed_pages)} t={time.time()-t_start:.1f}s", flush=True)

    asm_vec_begin = reader.u64(ga_base + 0xB0C8A28) or 0
    asm_vec_end = reader.u64(ga_base + 0xB0C8A30) or 0
    asm_count = (asm_vec_end - asm_vec_begin) // 8 if asm_vec_end >= asm_vec_begin else 0
    asm_ptrs_raw = reader.get(asm_vec_begin, asm_count * 8) or b""
    asm_ptrs = [struct.unpack_from("<Q", asm_ptrs_raw, i * 8)[0] for i in range(asm_count)]
    asm_ptrs = [p for p in asm_ptrs if is_user_va(p)]
    reader.prefetch([(a, 0x40) for a in asm_ptrs])
    img_addrs = []
    asm_name_ptrs = []
    for a in asm_ptrs:
        ab = reader.get(a, 0x40)
        if not ab:
            continue
        img = struct.unpack_from("<Q", ab, 0)[0]
        anp = struct.unpack_from("<Q", ab, 0x18)[0]
        if is_user_va(img):
            img_addrs.append(img)
            asm_name_ptrs.append(anp)
    reader.prefetch([(im, 0x40) for im in img_addrs])

    im_rows = []
    tip_ptrs = []
    im_name_ptrs = []
    for im in img_addrs:
        ib = reader.get(im, 0x40)
        if not ib:
            continue
        iname_p = struct.unpack_from("<Q", ib, 0)[0]
        tcount = struct.unpack_from("<I", ib, 0x18)[0]
        tip = struct.unpack_from("<Q", ib, 0x28)[0]
        im_rows.append((im, iname_p, tcount, tip))
        im_name_ptrs.append(iname_p)
        tip_ptrs.append(tip)
    reader.prefetch([(t, 8) for t in tip_ptrs if is_user_va(t)])
    reader.prefetch([(p, 96) for p in im_name_ptrs] + [(p, 64) for p in asm_name_ptrs])

    image_name_by_addr: dict[int, str] = {}
    slot_hi = 0
    with open(out_dir / "assemblies.csv", "w", newline="", encoding="utf-8") as f:
        w = csv.writer(f)
        w.writerow(["imageAddr", "name", "typeCount", "typeStart"])
        for im, iname_p, tcount, tip in im_rows:
            ts_u32 = reader.u32(tip) if is_user_va(tip) else None
            type_start = ts_u32 if ts_u32 is not None else 0
            iname = reader.get_str(iname_p, 96)
            image_name_by_addr[im] = iname
            w.writerow([f"{im:#x}", iname, tcount, type_start])
            if 0 < tcount < 1_000_000 and 0 <= type_start < 2_000_000:
                slot_hi = max(slot_hi, type_start + tcount)
    print(f"assemblies={len(im_rows)} asmCountVec={asm_count} maxTypeSlot={slot_hi} sampleNames={list(image_name_by_addr.values())[:8]} t={time.time()-t_start:.1f}s", flush=True)

    cls_cache_ptr = reader.u64(ga_base + 0xB0C97E8) or 0
    slot_count = min(max(slot_hi, 65536), 500000)
    reader.prefetch([(cls_cache_ptr, slot_count * 8)])
    cc_bytes = reader.get(cls_cache_ptr, slot_count * 8) or b""
    slots: list[tuple[int, int]] = []
    seen_klass: set[int] = set()
    klass_to_typeindex: dict[int, int] = {}
    for i in range(min(slot_count, len(cc_bytes) // 8)):
        kp = struct.unpack_from("<Q", cc_bytes, i * 8)[0]
        if is_user_va(kp):
            slots.append((i, kp))
            if kp not in klass_to_typeindex:
                klass_to_typeindex[kp] = i
                seen_klass.add(kp)
    uniq_klasses = sorted(seen_klass)
    print(f"nonNullSlots={len(slots)} uniqueKlasses={len(uniq_klasses)} clsCache={cls_cache_ptr:#x} t={time.time()-t_start:.1f}s", flush=True)

    klass_hdrs: dict[int, bytes] = {}
    for base in range(0, len(uniq_klasses), 20000):
        sub = uniq_klasses[base : base + 20000]
        reader.prefetch([(k, 0x140) for k in sub])
        for k in sub:
            b = reader.get(k, 0x140)
            if b and len(b) == 0x140:
                klass_hdrs[k] = b

    name_ptrs = []
    ns_ptrs = []
    for b in klass_hdrs.values():
        name_ptrs.append(struct.unpack_from("<Q", b, 0x10)[0])
        ns_ptrs.append(struct.unpack_from("<Q", b, 0x18)[0])
    reader.prefetch([(p, 96) for p in name_ptrs if is_user_va(p)] + [(p, 64) for p in ns_ptrs if is_user_va(p)])

    kinfo: dict[int, dict] = {}
    with open(out_dir / "all_classes.csv", "w", newline="", encoding="utf-8") as f:
        w = csv.writer(f)
        w.writerow(["typeIndex", "klass", "image", "imageName", "namespace", "name", "fieldCount", "instanceSize", "dataSize", "staticFields", "parent", "initByte"])
        for k, b in klass_hdrs.items():
            image_p = struct.unpack_from("<Q", b, 0x00)[0]
            name_p = struct.unpack_from("<Q", b, 0x10)[0]
            ns_p = struct.unpack_from("<Q", b, 0x18)[0]
            parent = struct.unpack_from("<Q", b, 0x58)[0]
            fields_p = struct.unpack_from("<Q", b, 0x80)[0]
            sf = struct.unpack_from("<Q", b, 0xB8)[0]
            inst_sz = struct.unpack_from("<i", b, 0xF8)[0]
            data_sz = struct.unpack_from("<i", b, 0x10C)[0]
            fc = struct.unpack_from("<H", b, 0x124)[0]
            init_b = b[0x136]
            nm = reader.get_str(name_p, 96)
            ns = reader.get_str(ns_p, 64)
            im_name = image_name_by_addr.get(image_p, "")
            kinfo[k] = dict(
                klass=k, typeIndex=klass_to_typeindex.get(k, -1), image=image_p, imageName=im_name,
                namespace=ns, name=nm, parent=parent, fields=fields_p, staticFields=sf,
                instanceSize=inst_sz, dataSize=data_sz, fieldCount=fc, initByte=init_b,
            )
            w.writerow([kinfo[k]["typeIndex"], f"{k:#x}", f"{image_p:#x}", im_name, ns, nm, fc, inst_sz, data_sz, f"{sf:#x}", f"{parent:#x}", f"{init_b:#x}"])
    print(f"classes with header={len(kinfo)} t={time.time()-t_start:.1f}s", flush=True)

    sel_classes = [
        c for c in kinfo.values()
        if c["fieldCount"] > 0 and is_user_va(c["fields"]) and (c["initByte"] & 1)
    ]
    reader.prefetch([(c["fields"], min(c["fieldCount"], 2048) * 0x20) for c in sel_classes])

    frefs = []
    for c in sel_classes:
        fc = min(c["fieldCount"], 2048)
        fb = reader.get(c["fields"], fc * 0x20)
        if not fb or len(fb) < fc * 0x20:
            continue
        for fi in range(fc):
            np, tp, pp, off, tok = struct.unpack_from("<QQQiI", fb, fi * 0x20)
            frefs.append((c, fi, np, tp, off, tok))

    reader.prefetch([(r[2], 64) for r in frefs if is_user_va(r[2])])
    reader.prefetch([(r[3], 16) for r in frefs if is_user_va(r[3])])

    fields_by_klass: dict[int, list[tuple[str, int, bool]]] = {}
    frows_all = []
    static_refs = []
    for c, fi, np, tp, off, tok in frefs:
        fn = reader.get_str(np, 64) if is_user_va(np) else ""
        t_raw = reader.get(tp + 8, 4) if is_user_va(tp) else None
        t8 = struct.unpack("<I", t_raw)[0] if t_raw and len(t_raw) == 4 else 0
        attrs16 = t8 & 0xFFFF
        type_enum = (t8 >> 16) & 0xFF
        type_hi = (t8 >> 24) & 0xFF
        is_static = bool(attrs16 & 0x50)
        fields_by_klass.setdefault(c["klass"], []).append((fn, off, is_static))
        frows_all.append([f"{c['klass']:#x}", c["imageName"], c["name"], c["namespace"], fi, fn, off, 1 if is_static else 0, attrs16, type_enum, type_hi, f"{c['staticFields']:#x}", f"{tok:#x}"])
        if is_static and is_user_va(c["staticFields"]) and 0 <= off < 0x100000:
            static_refs.append((c, fn, off, c["staticFields"] + off))

    fheader = ["klass", "imageName", "className", "namespace", "fieldIndex", "fieldName", "offset", "isStatic", "attrs16", "typeEnum", "typeHi", "staticFields", "token"]
    with open(out_dir / "fields_all.csv", "w", newline="", encoding="utf-8") as f:
        w = csv.writer(f)
        w.writerow(fheader)
        w.writerows(frows_all)

    kw_re = re.compile(
        r"Shop|Store|BuyHero|CSoGame|CPlayer|PlayerModel|CTAC_|TAC_|Chess|HeroPool|Draft|Augment|PlayerMgr|WaitHero|Fetter|Equip|Gold|Money",
        re.IGNORECASE,
    )
    tcls_rows = []
    tfields_set = set()
    for c in kinfo.values():
        if kw_re.search(c["name"]) or kw_re.search(c["namespace"]) or ("Chess" in c["imageName"]):
            tcls_rows.append([f"{c['klass']:#x}", c["name"], c["namespace"], c["imageName"], c["instanceSize"], c["dataSize"], c["fieldCount"], f"{c['staticFields']:#x}", f"{c['initByte']:#x}"])
            tfields_set.add(c["klass"])
    with open(out_dir / "target_classes.csv", "w", newline="", encoding="utf-8") as f:
        w = csv.writer(f)
        w.writerow(["klass", "className", "namespace", "imageName", "instanceSize", "dataSize", "fieldCount", "staticFields", "initByte"])
        w.writerows(tcls_rows)
    with open(out_dir / "target_fields.csv", "w", newline="", encoding="utf-8") as f:
        w = csv.writer(f)
        w.writerow(fheader)
        for row in frows_all:
            if int(row[0], 16) in tfields_set:
                w.writerow(row)
    print(f"fields={len(frows_all)} staticRefs={len(static_refs)} targetClasses={len(tfields_set)} t={time.time()-t_start:.1f}s", flush=True)

    reader.prefetch([(s[3], 8) for s in static_refs])
    raw_vals = []
    obj_probe_addrs = []
    for c, fn, off, vaddr in static_refs:
        vb = reader.get(vaddr, 8)
        raw = struct.unpack("<Q", vb)[0] if vb and len(vb) == 8 else 0
        raw_vals.append((c, fn, off, vaddr, raw))
        if is_aligned_obj_ptr(raw):
            obj_probe_addrs.append(raw)
    for base in range(0, len(obj_probe_addrs), 50000):
        reader.prefetch([(a, 8) for a in obj_probe_addrs[base : base + 50000]])

    static_roots: list[tuple[int, int, str]] = []
    with open(out_dir / "static_values.csv", "w", newline="", encoding="utf-8") as f:
        w = csv.writer(f)
        w.writerow(["className", "namespace", "fieldName", "offset", "valueAddr", "rawHex", "isObjPtr", "objClassName"])
        for c, fn, off, vaddr, raw in raw_vals:
            is_obj = False
            obj_cn = ""
            if is_aligned_obj_ptr(raw):
                obj_k = reader.u64(raw)
                if obj_k in kinfo:
                    is_obj = True
                    obj_cn = kinfo[obj_k]["name"]
            w.writerow([c["name"], c["namespace"], fn, off, f"{vaddr:#x}", f"{raw:#x}", 1 if is_obj else 0, obj_cn])
            if is_obj:
                static_roots.append((raw, obj_k, f"static:{c['name']}.{fn}"))
    print(f"staticValues={len(raw_vals)} staticObjRoots={len(static_roots)} t={time.time()-t_start:.1f}s", flush=True)

    visited: set[int] = set()
    queue: deque[tuple[int, int, int, int, str]] = deque()
    for obj_va, ok_k, via in static_roots:
        if obj_va not in visited and len(queue) < args.max_objects:
            visited.add(obj_va)
            queue.append((obj_va, ok_k, 0, 0, via))

    objects_dumped = 0
    probes_used = 0
    inst_counts: dict[str, int] = {}
    objects_bin_path = out_dir / "objects.bin"
    focus_names = {"TAC_BuyHero", "HeroShopSlotItemProxy", "CSoGame", "CPlayer", "CTAC_HeroPool", "TAC_HeroEntity", "CPlayerMgr", "BuyHeroCtrl"}
    with open(out_dir / "objects_index.csv", "w", newline="", encoding="utf-8") as fi, open(objects_bin_path, "wb") as fb:
        wi = csv.writer(fi)
        wi.writerow(["objAddr", "klassAddr", "className", "offsetInBin", "byteCount", "depth", "parentAddr", "via"])
        while queue and objects_dumped < args.max_objects:
            frontier: list[tuple[int, int, int, int, str, int]] = []
            while queue and len(frontier) < 4000:
                obj_va, ok_k, depth, par, via = queue.popleft()
                ci = kinfo.get(ok_k)
                inst_sz = ci["instanceSize"] if ci else 0x40
                n = inst_sz if 0x10 <= inst_sz <= 0x100000 else 0x40
                n = max(0x10, min(n, args.max_obj_bytes))
                frontier.append((obj_va, ok_k, depth, par, via, n))
            if not frontier:
                break
            reader.prefetch([(it[0], it[5]) for it in frontier])
            next_cands: list[tuple[int, int, str, int]] = []
            for obj_va, ok_k, depth, par, via, n in frontier:
                body = reader.get(obj_va, n)
                if not body or len(body) < n:
                    continue
                off_in_bin = fb.tell()
                fb.write(body)
                cname = kinfo.get(ok_k, {}).get("name", "")
                wi.writerow([f"{obj_va:#x}", f"{ok_k:#x}", cname, off_in_bin, n, depth, f"{par:#x}", via])
                objects_dumped += 1
                if cname in focus_names:
                    inst_counts[cname] = inst_counts.get(cname, 0) + 1
                if depth >= args.max_depth:
                    continue
                fmap = {}
                for fn, fo, is_st in fields_by_klass.get(ok_k, []):
                    if not is_st and fo >= 0x10:
                        fmap.setdefault(fo, fn)
                for o in range(0x10, n - 7, 8):
                    cand = struct.unpack_from("<Q", body, o)[0]
                    if is_aligned_obj_ptr(cand) and cand not in visited:
                        next_cands.append((cand, obj_va, f"{cname}.{fmap.get(o, hex(o))}", depth + 1))
            if next_cands:
                probe_list = next_cands[: max(0, args.max_probes - probes_used)]
                probes_used += len(probe_list)
                for b0 in range(0, len(probe_list), 50000):
                    chunk = probe_list[b0 : b0 + 50000]
                    reader.prefetch([(x[0], 8) for x in chunk])
                for cand, par_va, label, ndep in probe_list:
                    if len(queue) >= args.max_objects * 2:
                        break
                    if cand in visited:
                        continue
                    ck = reader.u64(cand)
                    if ck in kinfo:
                        visited.add(cand)
                        queue.append((cand, ck, ndep, par_va, label))
            print(f"BFS batch done: dumped={objects_dumped} pending={len(queue)} probesUsed={probes_used} t={time.time()-t_start:.1f}s", flush=True)
            if probes_used >= args.max_probes:
                break

    focus_report = {}
    for nm in sorted(focus_names):
        matches = [c for c in kinfo.values() if c["name"] == nm]
        items = []
        for c in matches:
            fl = fields_by_klass.get(c["klass"], [])
            items.append(dict(
                klass=f"{c['klass']:#x}", typeIndex=c["typeIndex"], namespace=c["namespace"], imageName=c["imageName"],
                fieldCount=c["fieldCount"], instanceSize=c["instanceSize"], staticFields=f"{c['staticFields']:#x}",
                initByte=f"{c['initByte']:#x}",
                fields=[dict(name=fn, offset=f"{off:#x}" if off >= 0 else str(off), isStatic=st) for fn, off, st in fl],
                instancesInObjectsBin=inst_counts.get(nm, 0),
            ))
        focus_report[nm] = items
    (out_dir / "target_focus_report.json").write_text(json.dumps(focus_report, indent=2, ensure_ascii=False), encoding="utf-8")

    manifest = {
        "timestamp": ts,
        "method": "read-only via resident jcc_drv_host (attach + paged/merged read), no writes/injection",
        "processPid": pid,
        "cr3": cr3,
        "gaBase": f"{ga_base:#x}",
        "gaSize": f"{ga_size:#x}",
        "s_GlobalMetadata": f"{s_gm:#x}",
        "metadataMagic": magic_s,
        "metadataVersion": ver_n,
        "toolBinarySha256": sha256_file(Path(r"D:\jcc\build\jcc_drv_host.exe")),
        "counts": {
            "assemblies": len(im_rows),
            "nonNullClassCacheSlots": len(slots),
            "uniqueKlasses": len(kinfo),
            "fields": len(frows_all),
            "staticSlots": len(static_refs),
            "staticObjRoots": len(static_roots),
            "objectsDumped": objects_dumped,
            "bytesInObjectsBin": objects_bin_path.stat().st_size,
            "probesUsed": probes_used,
        },
        "hostReadCalls": host.req_count,
        "bytesFetchedByPageReader": reader.bytes_fetched,
        "elapsedSeconds": round(time.time() - t_start, 2),
    }
    (out_dir / "manifest.json").write_text(json.dumps(manifest, indent=2, ensure_ascii=False), encoding="utf-8")
    summary = (
        f"OK live snapshot saved to {out_dir} images={len(im_rows)} klasses={len(kinfo)} "
        f"fields={len(frows_all)} staticSlots={len(static_refs)} staticObjRoots={len(static_roots)} "
        f"objectsDumped={objects_dumped} probesUsed={probes_used} elapsedSec={manifest['elapsedSeconds']}\n"
    )
    (out_dir / "summary.txt").write_text(summary, encoding="utf-8")

    for leftover in cache_dir.glob("_chunk.bin*"):
        try:
            leftover.unlink()
        except OSError:
            pass
    try:
        cache_dir.rmdir()
    except OSError:
        pass

    print(summary.strip(), flush=True)
    print("focus instances in objects.bin:", inst_counts, flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

#!/usr/bin/env python3
"""Low-frequency, read-only prep-window verifier for shop, gold, and shared pool.

Only reads target process memory via resident jcc_drv_host (read / scatter), never
writes or injects. Encrypted int fields (money/level/exp/life) are decrypted locally
by replaying the game's formula on ciphertext and key params read from memory.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import re
import struct
import subprocess
import sys
import time
from collections import deque
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from scatter_io import ScatterReader, is_aligned_ptr, is_user_va

REF_TENUS = {0x12, 0x13, 0x14, 0x15, 0x1C, 0x1D, 0x1E, 0x20, 0x21}
DECRYPT_SLOT_RVA = 0x2425CB4 + 0x88F48F4


def u64b(b: bytes, o: int = 0) -> int:
    return struct.unpack_from("<Q", b, o)[0] if b and o + 8 <= len(b) else 0


def i32b(b: bytes, o: int = 0) -> int:
    return struct.unpack_from("<i", b, o)[0] if b and o + 4 <= len(b) else 0


def u32b(b: bytes, o: int = 0) -> int:
    return struct.unpack_from("<I", b, o)[0] if b and o + 4 <= len(b) else 0


def i16b(b: bytes, o: int = 0) -> int:
    return struct.unpack_from("<h", b, o)[0] if b and o + 2 <= len(b) else 0


def load_chess() -> dict:
    cache = Path(r"D:\WeGameApps\rail_apps\金铲铲之战 PC版（BETA测试）(2002867)\jkchess_hd_Data\Cache")
    for p in cache.glob("*.json"):
        try:
            outer = json.loads(p.read_text(encoding="utf-8-sig"))
        except Exception:
            continue
        if str(outer.get("k", "")).endswith("/chess.js"):
            try:
                d = outer["d"] if isinstance(outer.get("d"), dict) else json.loads(outer["d"])
            except Exception:
                continue
            if isinstance(d, dict) and isinstance(d.get("data"), dict) and d["data"]:
                return d["data"]
    return {}


class GameReader:
    def __init__(self, sr: ScatterReader, pid: int):
        self.sr = sr
        self.pid = pid
        rc, st = self.sr.send("status", 15)
        if rc != 0 or "MemReady=1" not in st:
            raise RuntimeError("host not ready: " + st[-200:])
        rc, att = self.sr.send(f"attach {pid}", 30)
        if rc != 0 or "OK attached" not in att:
            raise RuntimeError("attach failed: " + att[-300:])
        self.ga_base = int(re.search(r"gaBase=(0x[0-9A-Fa-f]+)", att).group(1), 16)
        self.cr3 = int(re.search(r"cr3=(0x[0-9A-Fa-f]+)", att).group(1), 16)
        self.kmeta: dict[int, tuple] = {}
        self.fields_cache: dict[int, list] = {}
        self._all_fields_cache: dict[int, list] = {}
        self.key_obj_va = 0
        self.chess = load_chess()
        self._load_class_cache_headers()

    def verify_cr3(self) -> bool:
        st = self.sr.send("status", 15)[1]
        m = re.search(r"cr3=(0x[0-9A-Fa-f]+)", st)
        cur = int(m.group(1), 16) if m else 0
        return cur == self.cr3 and cur != 0

    def _load_class_cache_headers(self) -> None:
        cls_cache_ptr = u64b(self.sr.scatter([(self.ga_base + 0xB0C97E8, 8)])[0])
        cc = self.sr.read_big(cls_cache_ptr, 65536 * 8, timeout=60) or b""
        uk = sorted({u64b(cc, i * 8) for i in range(len(cc) // 8) if is_user_va(u64b(cc, i * 8))})
        self.ensure_klasses(uk)

    def ensure_klasses(self, klasses: list[int]) -> None:
        todo = sorted({k for k in klasses if is_aligned_ptr(k) and k not in self.kmeta})
        for base in range(0, len(todo), 12000):
            sub = todo[base : base + 12000]
            hdrs = self.sr.scatter([(k, 0x140) for k in sub], batch_size=12000, timeout=120)
            nps = [u64b(b, 0x10) if b and len(b) == 0x140 else 0 for b in hdrs]
            nbs = self.sr.scatter([(p if is_user_va(p) else 0x10000, 64) for p in nps], batch_size=12000, timeout=120)
            for k, b, nb in zip(sub, hdrs, nbs):
                nm = ""
                ok = False
                if nb:
                    raw = nb.split(b"\0", 1)[0]
                    if 1 <= len(raw) <= 64 and all(32 <= c < 127 for c in raw):
                        nm = raw.decode("ascii")
                        ok = True
                inst_sz, fc, fp, par, init_b = 0x40, 0, 0, 0, 0
                if ok and b and len(b) == 0x140:
                    inst_sz = struct.unpack_from("<i", b, 0xF8)[0]
                    fc = struct.unpack_from("<H", b, 0x124)[0]
                    fp = u64b(b, 0x80)
                    par = u64b(b, 0x58)
                    init_b = b[0x136]
                    if inst_sz < 0x10 or inst_sz > 0x100000:
                        inst_sz = 0x40
                self.kmeta[k] = (nm, inst_sz, fp, fc, par, ok, init_b)

        need_fields = [
            k for k in klasses
            if k in self.kmeta and self.kmeta[k][5] and 0 < self.kmeta[k][3] <= 1024
            and is_user_va(self.kmeta[k][2]) and (self.kmeta[k][6] & 1) and k not in self.fields_cache
        ]
        for base in range(0, len(need_fields), 6000):
            sub = need_fields[base : base + 6000]
            fbs = self.sr.scatter([(self.kmeta[k][2], self.kmeta[k][3] * 0x20) for k in sub], batch_size=6000, timeout=120)
            raw_rows = {}
            fnps, tps = set(), set()
            for k, fb in zip(sub, fbs):
                fc = self.kmeta[k][3]
                if not fb or len(fb) < fc * 0x20:
                    self.fields_cache[k] = []
                    continue
                arr = []
                for i in range(fc):
                    np, tp = u64b(fb, i * 0x20), u64b(fb, i * 0x20 + 8)
                    off = i32b(fb, i * 0x20 + 0x18)
                    arr.append((np, tp, off))
                    if is_user_va(np):
                        fnps.add(np)
                    if is_user_va(tp):
                        tps.add(tp)
                raw_rows[k] = arr
            fnp_list = sorted(fnps)
            fnp_names = {}
            for b0 in range(0, len(fnp_list), 12000):
                fsub = fnp_list[b0 : b0 + 12000]
                nb = self.sr.scatter([(p, 64) for p in fsub], batch_size=12000, timeout=120)
                for p, r in zip(fsub, nb):
                    fnp_names[p] = r.split(b"\0", 1)[0].decode("utf-8", errors="replace") if r else ""
            tp_list = sorted(tps)
            tp_t8 = {}
            for b0 in range(0, len(tp_list), 12000):
                tsub = tp_list[b0 : b0 + 12000]
                tb = self.sr.scatter([(tp + 8, 4) for tp in tsub], batch_size=12000, timeout=120)
                for tp, r in zip(tsub, tb):
                    tp_t8[tp] = u32b(r) if r and len(r) == 4 else 0
            for k, arr in raw_rows.items():
                out = []
                for np, tp, off in arr:
                    t8 = tp_t8.get(tp, 0)
                    attrs = t8 & 0xFFFF
                    out.append((fnp_names.get(np, ""), off, (t8 >> 16) & 0xFF, bool(attrs & 0x50)))
                self.fields_cache[k] = out

    def all_fields(self, k: int) -> list:
        if k in self._all_fields_cache:
            return self._all_fields_cache[k]
        chain = []
        seen = set()
        cur = k
        while cur and cur not in seen and len(chain) < 32:
            if cur not in self.kmeta:
                self.ensure_klasses([cur])
            if cur not in self.kmeta or not self.kmeta[cur][5]:
                break
            seen.add(cur)
            chain.append(cur)
            cur = self.kmeta[cur][4]
        need_f = [c for c in chain if self.kmeta[c][3] > 0 and c not in self.fields_cache]
        if need_f:
            self.ensure_klasses(need_f)
        out = []
        for c in reversed(chain):
            out.extend(self.fields_cache.get(c, []))
        self._all_fields_cache[k] = out
        return out

    def fmap(self, k: int) -> dict:
        out = {}
        for name, off, tenum, is_st in self.all_fields(k):
            if not is_st and name and name not in out:
                out[name] = (off, tenum)
        return out

    def is_subclass_of(self, k: int, base_k: int) -> bool:
        seen = set()
        cur = k
        while cur and cur not in seen and len(seen) < 32:
            if cur == base_k:
                return True
            seen.add(cur)
            if cur not in self.kmeta:
                self.ensure_klasses([cur])
            if cur not in self.kmeta:
                break
            cur = self.kmeta[cur][4]
        return False

    def read_u64_batch(self, addrs: list[int]) -> list[int]:
        vals = []
        for b0 in range(0, len(addrs), 20000):
            sub = addrs[b0 : b0 + 20000]
            vals.extend(u64b(r) if r else 0 for r in self.sr.scatter([(a, 8) for a in sub], batch_size=20000))
        return vals

    def walk_ptr_map(self, map_va: int) -> list[tuple[int, int]]:
        if not is_user_va(map_va):
            return []
        hdr = self.sr.scatter([(map_va, 0x60)])[0]
        if not hdr or len(hdr) < 0x60:
            return []
        arr = u64b(hdr, 0x10)
        cnt = i32b(hdr, 0x40)
        head = i32b(hdr, 0x50)
        if not is_aligned_ptr(arr) or cnt <= 0 or cnt > 200000 or head < 0:
            return []
        ml = u64b(self.sr.scatter([(arr + 0x18, 8)])[0])
        if ml <= 0 or ml > 500000:
            return []
        raw = self.sr.scatter([(arr + 0x20, ml * 0x20)], batch_size=1, timeout=90)[0]
        if not raw or len(raw) < ml * 0x20:
            return []
        out = []
        idx = head
        seen = set()
        while 0 <= idx < ml and len(out) < cnt and idx not in seen:
            seen.add(idx)
            off = idx * 0x20
            out.append((i32b(raw, off), u64b(raw, off + 0x10)))
            nxt = i32b(raw, off + 0x0C)
            if nxt == -1:
                break
            idx = nxt
        return out

    def decrypt_params(self, force_resolve: bool = False) -> tuple[int, int]:
        if force_resolve or not self.key_obj_va:
            slot_va = self.ga_base + DECRYPT_SLOT_RVA
            klass_dec = u64b(self.sr.scatter([(slot_va, 8)])[0])
            sf = u64b(self.sr.scatter([(klass_dec + 0xB8, 8)])[0])
            self.key_obj_va = u64b(self.sr.scatter([(sf, 8)])[0])
        b = self.sr.scatter([(self.key_obj_va + 0x18, 8)])[0]
        return u32b(b, 0), u32b(b, 4)

    @staticmethod
    def dec_u32(v: int, M: int, X: int) -> tuple[int, int]:
        e = (v & 0xFFFFFFFF) ^ X
        vs = e - (1 << 32) if e >= 0x80000000 else e
        ms = M - (1 << 32) if M >= 0x80000000 else M
        if ms == 0:
            return 0, -1
        q = (abs(vs) // abs(ms)) * (1 if (vs >= 0) == (ms >= 0) else -1)
        return q - 1, vs - q * ms

    def _preload_for_bfs(self, ks: list[int]) -> None:
        # Load full ancestor chains in bulk with at most 3 batched passes (no single-class loads)
        want = set(ks)
        for _ in range(3):
            known_parents = set()
            for k in want:
                if k in self.kmeta:
                    p = self.kmeta[k][4]
                    if p:
                        known_parents.add(p)
            missing = [k for k in (want | known_parents) if k not in self.kmeta]
            missing_fields = [
                k for k in (want | known_parents)
                if k in self.kmeta and self.kmeta[k][3] > 0 and k not in self.fields_cache
            ]
            if not missing and not missing_fields:
                break
            self.ensure_klasses(sorted(set(missing) | set(missing_fields)))
            # Also load fields for newly discovered chain nodes
            new_fields = [k for k in want | known_parents if k in self.kmeta and self.kmeta[k][3] > 0 and k not in self.fields_cache]
            if new_fields:
                self.ensure_klasses(sorted(set(new_fields)))

    def _cached_all_fields(self, k: int) -> list:
        out = []
        seen = set()
        chain = []
        cur = k
        while cur and cur not in seen and cur in self.kmeta and len(chain) < 32:
            seen.add(cur)
            chain.append(cur)
            cur = self.kmeta[cur][4]
        for c in reversed(chain):
            fl = self.fields_cache.get(c)
            if fl:
                out.extend(fl)
        return out

    def _cached_fmap(self, k: int) -> dict:
        out = {}
        for name, off, tenum, is_st in self._cached_all_fields(k):
            if not is_st and name and name not in out:
                out[name] = (off, tenum)
        return out

    def _cached_is_subclass_of(self, k: int, base_k: int) -> bool:
        seen = set()
        cur = k
        while cur and cur not in seen and cur in self.kmeta and len(seen) < 32:
            if cur == base_k:
                return True
            seen.add(cur)
            cur = self.kmeta[cur][4]
        return False

    def find_match_roots(self, k_sogame: int, k_cplayer: int, max_wait: int = 60):
        t0 = time.time()
        static_classes = [k for k, c in self.kmeta.items() if c[5] and (c[6] & 1)]
        self._preload_for_bfs(static_classes[:20000])
        sf_ptrs = []
        for b0 in range(0, len(static_classes), 15000):
            sub = static_classes[b0 : b0 + 15000]
            res = self.sr.scatter([(k + 0xB8, 8) for k in sub], batch_size=15000, timeout=120)
            for k, r in zip(sub, res):
                sfv = u64b(r)
                if is_user_va(sfv):
                    sf_ptrs.append((sfv, k))
        slot_addrs = []
        for sfv, k in sf_ptrs:
            for name, off, tenum, is_st in self._cached_all_fields(k):
                if is_st and 0 <= off < 0x100000:
                    slot_addrs.append(sfv + off)
        slot_vals = self.read_u64_batch(slot_addrs)
        ptr_cands = [v for v in slot_vals if is_aligned_ptr(v) and is_user_va(v)]
        pks = self.read_u64_batch(ptr_cands)
        self._preload_for_bfs([k for k in pks if k])

        queue = deque()
        visited = set()
        visited_list = []
        init_items = []
        for p, pk in zip(ptr_cands, pks):
            if pk in self.kmeta and self.kmeta[pk][5] and p not in visited:
                visited.add(p)
                lbl = self.kmeta[pk][0]
                prio = 0 if lbl in ("ChessModelManager", "ModelManager") else (1 if "Instance" in lbl or "instance" in lbl else 2)
                init_items.append((prio, p, pk, lbl))
        init_items.sort(key=lambda x: x[0])
        for _, p, pk, lbl in init_items:
            visited_list.append((p, pk))
            queue.append((p, pk, 0))

        batch_no = 0
        max_objects = 300000
        while queue and len(visited) < max_objects and time.time() - t0 < max_wait:
            frontier = []
            while queue and len(frontier) < 6000:
                frontier.append(queue.popleft())
            batch_no += 1
            self._preload_for_bfs([k for _, k, _ in frontier])
            specs = [(va, max(0x20, min(self.kmeta[k][1], 0x600))) for va, k, _ in frontier]
            bodies = []
            for b0 in range(0, len(specs), 6000):
                bodies.extend(self.sr.scatter(specs[b0 : b0 + 6000], batch_size=6000, timeout=120))

            next_ptrs = []
            next_deps = []
            list_specs = []
            arr_specs = []
            for (va, k, depth), b in zip(frontier, bodies):
                if not b or len(b) < 0x20:
                    continue
                nm = self.kmeta[k][0]
                if depth < 22:
                    for o in range(0x10, len(b) - 7, 8):
                        p = u64b(b, o)
                        if is_aligned_ptr(p) and is_user_va(p) and p not in visited:
                            next_ptrs.append(p)
                            next_deps.append(depth + 1)
                fm = self._cached_fmap(k)
                if "_items" in fm and "_size" in fm and depth < 20:
                    itp = u64b(b, fm["_items"][0]) if fm["_items"][0] + 8 <= len(b) else 0
                    sz = i32b(b, fm["_size"][0]) if fm["_size"][0] + 4 <= len(b) else -1
                    if is_aligned_ptr(itp) and 0 < sz <= 2000:
                        list_specs.append((itp, min(sz, 1000), depth + 1))
                if nm.endswith("[]") and len(b) >= 0x20 and depth < 20:
                    ml = u64b(b, 0x18)
                    if 0 < ml <= 10000:
                        arr_specs.append((va + 0x20, min(int(ml) * 16, 65536), depth + 1))

            if list_specs or arr_specs:
                a_ranges = [(itp + 0x20, n * 8, nd) for itp, n, nd in list_specs] + arr_specs
                # Split >64KB items (already capped <=65536)
                ab_outs = []
                for b0 in range(0, len(a_ranges), 5000):
                    specs_a = [(a, n) for a, n, _ in a_ranges[b0 : b0 + 5000] if 0 < n <= 65536]
                    ab_outs.extend(self.sr.scatter(specs_a, batch_size=5000, timeout=120))
                oi = 0
                for a, n, nd in a_ranges:
                    if 0 < n <= 65536:
                        ab = ab_outs[oi]
                        oi += 1
                        if not ab:
                            continue
                        for o in range(0, len(ab) - 7, 8):
                            ep = u64b(ab, o)
                            if is_aligned_ptr(ep) and is_user_va(ep) and ep not in visited:
                                next_ptrs.append(ep)
                                next_deps.append(nd)

            uniq = sorted({p for p in next_ptrs if p not in visited})
            pk_map = {}
            for b0 in range(0, len(uniq), 20000):
                sub = uniq[b0 : b0 + 20000]
                res = self.sr.scatter([(p, 8) for p in sub], batch_size=20000, timeout=120)
                for p, r in zip(sub, res):
                    pk_map[p] = u64b(r)
            self._preload_for_bfs([k for k in pk_map.values() if k])
            depth_of_ptr = {}
            for p, d in zip(next_ptrs, next_deps):
                if p not in depth_of_ptr:
                    depth_of_ptr[p] = d
            for p, pk in pk_map.items():
                if p in visited or not self.kmeta.get(pk, ("", 0, 0, 0, 0, False, 0))[5]:
                    continue
                visited.add(p)
                visited_list.append((p, pk))
                queue.append((p, pk, depth_of_ptr.get(p, 2)))

            if batch_no % 3 == 0:
                print(f"root-search batch={batch_no} visited={len(visited)} queue={len(queue)} t={time.time()-t0:.1f}s", flush=True)

            if batch_no >= 2:
                # Candidate CSoGame addresses from discovered CSoGame subclasses, CPlayer back-ptr, CPlayerMgr CSoGame field
                cso_cands = []
                cso_cset = set()
                k_pm_known = [k for k in self.kmeta if self.kmeta[k][0] == "CPlayerMgr"]
                k_pm_set = set(k_pm_known)
                cpl_fms = {k: self._cached_fmap(k) for k in {pk for _, pk in visited_list if self._cached_is_subclass_of(pk, k_cplayer)}}
                pm_fms = {k: self._cached_fmap(k) for k in k_pm_set if k in {pk for _, pk in visited_list}}
                csos_from_cpl = []
                csos_from_pm = []
                for va, pk in visited_list:
                    if self._cached_is_subclass_of(pk, k_sogame) and va not in cso_cset:
                        cso_cset.add(va)
                        cso_cands.append(va)
                # Extract back-pointers in bulk from visited CPlayer / CPlayerMgr objects via cached body slices (read directly in batch)
                if cpl_fms or pm_fms:
                    src_vas = [va for va, pk in visited_list if pk in cpl_fms or pk in pm_fms][:30000]
                    bodies_src = []
                    for b0 in range(0, len(src_vas), 10000):
                        bodies_src.extend(self.sr.scatter([(va, 0x200) for va in src_vas[b0 : b0 + 10000]], batch_size=10000, timeout=120))
                    va_to_pk = {va: pk for va, pk in visited_list}
                    for va, b in zip(src_vas, bodies_src):
                        if not b:
                            continue
                        pk = va_to_pk[va]
                        if pk in cpl_fms and "CSoGame" in cpl_fms[pk]:
                            off = cpl_fms[pk]["CSoGame"][0]
                            if off + 8 <= len(b):
                                p = u64b(b, off)
                                if is_aligned_ptr(p) and p not in cso_cset:
                                    cso_cset.add(p)
                                    csos_from_cpl.append(p)
                        if pk in pm_fms and "CSoGame" in pm_fms[pk]:
                            off = pm_fms[pk]["CSoGame"][0]
                            if off + 8 <= len(b):
                                p = u64b(b, off)
                                if is_aligned_ptr(p) and p not in cso_cset:
                                    cso_cset.add(p)
                                    csos_from_pm.append(p)
                # Prioritize back-pointer derived CSoGame candidates, then subclass instances
                ordered_cands = csos_from_cpl + csos_from_pm + cso_cands
                if ordered_cands:
                    ok_roots = self.try_verify_cso_candidates(ordered_cands, k_cplayer)
                    if ok_roots:
                        print(f"Verified match roots found at batch={batch_no} t={time.time()-t0:.1f}s", flush=True)
                        return ok_roots

        ok_roots = self.try_verify_cso_candidates(cso_cands if 'cso_cands' in locals() else [], k_cplayer)
        if ok_roots:
            return ok_roots
        raise RuntimeError(f"could not locate verified current CSoGame within {time.time()-t0:.1f}s (visited={len(visited)})")

    def try_verify_cso_candidates(self, cso_cands: list[int], k_cplayer: int):
        if not cso_cands:
            return None
        cands = list(dict.fromkeys(c for c in cso_cands if is_aligned_ptr(c)))[:4000]
        kcs = self.read_u64_batch(cands)
        self._preload_for_bfs([k for k in kcs if k])
        pre = []
        for c, kc in zip(cands, kcs):
            fm_sg = self._cached_fmap(kc)
            if "PlayerMgr" not in fm_sg or "_vecBuyHero" not in fm_sg or "_mySeatId" not in fm_sg:
                continue
            pre.append((c, kc, fm_sg))
        if not pre:
            return None
        bodies = []
        for b0 in range(0, len(pre), 2000):
            bodies.extend(self.sr.scatter([(c, 0x340) for c, _, _ in pre[b0 : b0 + 2000]], batch_size=2000, timeout=120))
        plausible = []
        for (c, kc, fm_sg), b in zip(pre, bodies):
            if not b or len(b) < 0x170:
                continue
            pm = u64b(b, fm_sg["PlayerMgr"][0])
            my_seat = i32b(b, fm_sg["_mySeatId"][0])
            if 0 <= my_seat <= 7 and is_aligned_ptr(pm):
                plausible.append((c, pm, my_seat, fm_sg))
        if not plausible:
            return None
        pks_pm = self.read_u64_batch([pm for _, pm, _, _ in plausible])
        self._preload_for_bfs([k for k in pks_pm if k])
        for (c, pm, my_seat, fm_sg), pkm in zip(plausible, pks_pm):
            if self.kmeta.get(pkm, ("",))[0] != "CPlayerMgr":
                continue
            fm_pm = self._cached_fmap(pkm)
            mvp_off = fm_pm.get("m_vecPlayer", (0x20, 0))[0]
            mvp = u64b(self.sr.scatter([(pm + mvp_off, 8)])[0])
            entries = self.walk_ptr_map(mvp)
            player_entries = [(key, vp) for key, vp in entries if is_aligned_ptr(vp)]
            if len(player_entries) >= 1:
                return (c, pm, my_seat, player_entries)
        return None


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--pid", type=int, default=0)
    ap.add_argument("--max-wait", type=int, default=160, help="max seconds to wait for TURN_START(3) shop window")
    ap.add_argument("--interval", type=float, default=2.0, help="seconds between lightweight turnState polls")
    args = ap.parse_args()

    sr = ScatterReader(Path(r"D:\jcc\build\scatter_work"))
    pid = args.pid
    if not pid:
        _, procs = sr.send("procs jkchess", 20)
        m = re.search(r"(\d+)\s+jkchess_hd\.exe", procs)
        if not m:
            raise SystemExit("jkchess_hd.exe not found via driver procs")
        pid = int(m.group(1))
    print(f"Using game PID={pid}", flush=True)

    g = GameReader(sr, pid)
    k_sogame = sorted([k for k, c in g.kmeta.items() if c[0] == "CSoGame" and c[3] >= 50], key=lambda k: -g.kmeta[k][3])[0]
    k_cplayer = sorted([k for k, c in g.kmeta.items() if c[0] == "CPlayer" and c[3] >= 100], key=lambda k: -g.kmeta[k][3])[0]
    print(f"Loaded class meta: {len(g.kmeta)} classes, k_sogame={k_sogame:#x}, k_cplayer={k_cplayer:#x}, chess={len(g.chess)}", flush=True)

    cso_va, pm_va, my_seat, player_entries = g.find_match_roots(k_sogame, k_cplayer)
    print(f"Found current match roots: CSoGame={cso_va:#x} PlayerMgr={pm_va:#x} mySeat={my_seat} m_vecPlayer entries={len(player_entries)}", flush=True)
    k_cso_inst = u64b(sr.scatter([(cso_va, 8)])[0])
    print("  CSoGame instance class name:", g.kmeta[k_cso_inst][0], "namespace/fields ok")

    fm_sg = g.fmap(k_cso_inst)
    fm_cpl = g.fmap(k_cplayer)
    k_bh_list = [k for k, c in g.kmeta.items() if c[0] == "TAC_BuyHero" and c[3] >= 5]
    k_bh = sorted(k_bh_list, key=lambda k: -g.kmeta[k][3])[0]
    fm_bh = g.fmap(k_bh)
    k_ent_list = [k for k, c in g.kmeta.items() if c[0] == "TAC_HeroEntity" and c[3] >= 2]
    k_ent = sorted(k_ent_list, key=lambda k: -g.kmeta[k][3])[0]
    fm_ent = g.fmap(k_ent)
    k_node_list = [k for k, c in g.kmeta.items() if c[0] == "CTAC_HeroKuNode" and c[3] == 5]
    k_node = k_node_list[0]
    fm_node = g.fmap(k_node)
    k_proxy_list = [k for k, c in g.kmeta.items() if c[0] == "HeroShopSlotItemProxy" and c[3] == 5]
    k_proxy = k_proxy_list[0] if k_proxy_list else 0
    fm_proxy = g.fmap(k_proxy) if k_proxy else {}

    # Verify player_entries map to CPlayer klass and extract local player
    player_ptrs = [vp for _, vp in player_entries]
    p_ks = g.read_u64_batch(player_ptrs)
    valid_pe = [(kv, vp) for (kv, vp), pk in zip(player_entries, p_ks) if pk == k_cplayer]
    print(f"  m_vecPlayer CPlayer-validated count={len(valid_pe)} (expect {len(player_entries)})")
    local_candidates = [(kv, vp) for kv, vp in valid_pe if kv == my_seat]
    if not local_candidates:
        # fallback by chair field
        cbs = sr.scatter([(vp, 0x250) for _, vp in valid_pe], batch_size=100)
        local_candidates = [(kv, vp) for (kv, vp), cb in zip(valid_pe, cbs) if cb and i16b(cb, fm_cpl["i8ChairId"][0]) == my_seat]
    if not local_candidates:
        raise SystemExit("local player CPlayer not found for mySeat")
    cpl_local = local_candidates[0][1]
    print(f"  Local CPlayer={cpl_local:#x} (chair/key={local_candidates[0][0]})")

    M, X = g.decrypt_params(force_resolve=True)
    print(f"  Decrypt params M={M:#x} ({M}) X={X:#x} ({X})", flush=True)

    def read_mvp_count(map_va):
        if not is_user_va(map_va):
            return -1
        h = sr.scatter([(map_va, 0x60)])[0]
        return i32b(h, 0x40) if h else -1

    def read_snapshot(tag: str):
        M_c, X_c = g.decrypt_params(force_resolve=False)
        b_sg, b_lp = sr.scatter([(cso_va, 0x340), (cpl_local, 0x500)], batch_size=10)
        ts = i32b(b_sg, fm_sg["m_CurrTurnState"][0]) if b_sg else -999
        vb = u64b(b_sg, fm_sg["_vecBuyHero"][0]) if b_sg else 0
        items_p, size = 0, -1
        elems = []
        if is_user_va(vb):
            lb = sr.scatter([(vb, 0x20)])[0]
            if lb:
                it_off = 0x10
                sz_off = 0x18
                # List fields from live FieldInfo of vb klass
                lk = u64b(sr.scatter([(vb, 8)])[0])
                lfm = g.fmap(lk) if lk else {}
                it_off = lfm.get("_items", lfm.get("items", (0x10, 0)))[0]
                sz_off = lfm.get("_size", lfm.get("size", (0x18, 0)))[0]
                lb2 = sr.scatter([(vb, max(it_off, sz_off) + 8)])[0] or lb
                items_p = u64b(lb2, it_off)
                size = i32b(lb2, sz_off)
                if is_aligned_ptr(items_p) and 0 <= size <= 32 and size > 0:
                    eb = sr.scatter([(items_p + 0x20, size * 8)])[0]
                    elems = [u64b(eb, j * 8) for j in range(size)] if eb else []
        out = {"tag": tag, "turnState": ts, "shopListSize": size}

        shop = []
        if elems:
            bh_vas = [e for e in elems if is_aligned_ptr(e)]
            bhs = sr.scatter([(e, 0x28) for e in bh_vas], batch_size=100) if bh_vas else []
            valid_bh_rows = []
            st_ptrs = []
            for e, b in zip(bh_vas, bhs):
                if not b or len(b) < 0x28 or u64b(b, 0) != k_bh:
                    continue
                st = u64b(b, fm_bh["<stHeroEntity>k__BackingField"][0])
                valid_bh_rows.append((e, b, st))
                if is_user_va(st):
                    st_ptrs.append(st)
            stbs = sr.scatter([(s, 0x18) for s in st_ptrs], batch_size=100) if st_ptrs else []
            st_map = {}
            for s, eb in zip(st_ptrs, stbs):
                if eb and len(eb) >= 0x18 and u64b(eb, 0) == k_ent:
                    st_map[s] = eb
            for e, b, st in valid_bh_rows:
                eb = st_map.get(st)
                if not eb:
                    continue
                conf = i32b(eb, fm_ent["_iHeroConfID"][0])
                eid = i32b(eb, fm_ent["_iEntityID"][0])
                ce = g.chess.get(str(conf), {}) if conf is not None else {}
                shop.append({
                    "bhAddr": f"{e:#x}", "iPos": i32b(b, fm_bh["_iPos"][0]), "confID": conf,
                    "name": ce.get("name"), "chessPrice": ce.get("price"),
                    "iCostMoney": i32b(b, fm_bh["_iCostMoney"][0]), "iLeftCount": i32b(b, fm_bh["_iLeftCount"][0]),
                    "iSrcPos": i32b(b, fm_bh["_iSrcPos"][0]), "entityID": eid,
                })
        out["shop"] = shop

        lv, rlv = g.dec_u32(u32b(b_lp, fm_cpl["iTAC_Level"][0]), M_c, X_c) if b_lp else (0, -1)
        exp, rexp = g.dec_u32(u32b(b_lp, fm_cpl["iTAC_Exp"][0]), M_c, X_c) if b_lp else (0, -1)
        life, rlife = g.dec_u32(u32b(b_lp, fm_cpl["m_iPlayerLife"][0]), M_c, X_c) if b_lp else (0, -1)
        money, rmoney = g.dec_u32(u32b(b_lp, fm_cpl["m_iTAC_Money"][0]), M_c, X_c) if b_lp else (0, -1)
        pool_va = u64b(b_lp, fm_cpl["_heroPool"][0]) if b_lp else 0
        out["localPlayer"] = {
            "level": lv, "exp": exp, "life": life, "gold": money,
            "allRemZero": (rlv == 0 and rexp == 0 and rlife == 0 and rmoney == 0),
            "mirrorPlain": {
                "life": i32b(b_lp, fm_cpl["m_iFakeLife"][0]) if b_lp and "m_iFakeLife" in fm_cpl else None,
                "exp": i32b(b_lp, fm_cpl["m_iFakeExp"][0]) if b_lp and "m_iFakeExp" in fm_cpl else None,
                "money": i32b(b_lp, fm_cpl["m_iFakeMoney"][0]) if b_lp and "m_iFakeMoney" in fm_cpl else None,
            },
            "heroPool": f"{pool_va:#x}",
        }

        # Pool nodes & level weights in batched fashion
        nodes_by_conf = {}
        pool_summary = {}
        level_weights = {}
        local_w = []
        if is_user_va(pool_va):
            pb = sr.scatter([(pool_va, 0x60)])[0]
            fm_pool = g.fmap(u64b(sr.scatter([(pool_va, 8)])[0]))
            hg = u64b(pb, fm_pool.get("m_stHeroKuGroup", (0x18, 0))[0]) if pb else 0
            mlw = u64b(pb, fm_pool.get("m_mapLevelWeigth", (0x20, 0))[0]) if pb else 0
            # Level weights inner maps batched
            if is_user_va(mlw):
                mw_h = sr.scatter([(mlw, 0x60)])[0]
                mw_arr = u64b(mw_h, 0x10)
                mw_ml = u64b(sr.scatter([(mw_arr + 0x18, 8)])[0]) if is_aligned_ptr(mw_arr) else 0
                mw_raw = sr.scatter([(mw_arr + 0x20, min(mw_ml, 64) * 0x20)])[0] if mw_ml else b""
                lv_inners = []
                for idx in range(min(mw_ml, 30)):
                    off = idx * 0x20
                    if off + 0x20 > len(mw_raw):
                        break
                    lv = i32b(mw_raw, off)
                    imp = u64b(mw_raw, off + 0x10)
                    if 0 < lv <= 20 and is_user_va(imp):
                        lv_inners.append((lv, imp))
                if lv_inners:
                    ih = sr.scatter([(imp, 0x60) for _, imp in lv_inners], batch_size=100)
                    arr_specs, arr_lvs = [], []
                    for (lv, imp), h in zip(lv_inners, ih):
                        ia = u64b(h, 0x10) if h else 0
                        ic = i32b(h, 0x40) if h else 0
                        if is_aligned_ptr(ia):
                            arr_specs.append((ia + 0x20, 0x20 * 0x18))
                            arr_lvs.append((lv, ic))
                    ibs = sr.scatter(arr_specs, batch_size=100) if arr_specs else []
                    for (lv, ic), ib in zip(arr_lvs, ibs):
                        pairs = []
                        for j in range(min(len(ib) // 0x18 if ib else 0, max(0, ic))):
                            k = i32b(ib, j * 0x18 + 0x10)
                            v = i32b(ib, j * 0x18 + 0x14)
                            if 1 <= k <= 5:
                                pairs.append((k, v))
                        level_weights[lv] = pairs
                    local_w = level_weights.get(out["localPlayer"]["level"], [])
            out["levelWeights"] = level_weights
            out["localLevelWeights"] = local_w

            # Pool nodes via exact LinkedHashMap walk in batches
            if is_user_va(hg):
                hgb = sr.scatter([(hg, 0x40)])[0]
                mqhk = u64b(hgb, 0x18) if hgb else 0
                outer_q = g.walk_ptr_map(mqhk)
                inner_mps = [imp for _, imp in outer_q if is_user_va(imp)]
                inner_map_nodes = []
                for b0 in range(0, len(inner_mps), 100):
                    sub = inner_mps[b0 : b0 + 100]
                    # gather via linked map per map (few outer maps ~5)
                    for mp in sub:
                        for ik, vp in g.walk_ptr_map(mp):
                            if is_user_va(vp):
                                inner_map_nodes.append((mp, ik, vp))
                vp_list = [vp for _, _, vp in inner_map_nodes]
                ck_list = g.read_u64_batch(vp_list)
                good = [(ik, vp) for (_, ik, vp), ck in zip(inner_map_nodes, ck_list) if ck == k_node]
                node_bodies = sr.scatter([(vp, 0x24) for _, vp in good], batch_size=5000) if good else []
                for (ik, vp), nb in zip(good, node_bodies):
                    if not nb or len(nb) < 0x24:
                        continue
                    conf = i32b(nb, fm_node["m_iHeroConfID"][0])
                    q = i32b(nb, fm_node["m_iHeroQuality"][0])
                    w = i32b(nb, fm_node["m_iWeight"][0])
                    cnt = i32b(nb, fm_node["m_iCount"][0])
                    initc = i32b(nb, fm_node["m_iInitCount"][0])
                    row = {"confID": conf, "mapKey": ik, "quality": q, "weight": w, "count": cnt, "initCount": initc, "name": g.chess.get(str(conf), {}).get("name")}
                    nodes_by_conf.setdefault(conf, []).append(row)
                    pool_summary.setdefault(q, [0, 0, 0])
                    pool_summary[q][0] += 1
                    pool_summary[q][1] += max(0, cnt)
                    pool_summary[q][2] += max(0, initc)
        out["shopPoolNodes"] = {str(s["confID"]): nodes_by_conf.get(s["confID"], []) for s in shop}
        out["poolSummaryByQuality"] = pool_summary
        out["allFieldRemValid"] = out["localPlayer"]["allRemZero"] and out["localPlayer"]["mirrorPlain"]["money"] == out["localPlayer"]["gold"]
        return out

    def cap_pair(name_a: str, name_b: str, ev_dir: Path):
        subprocess.run(["powershell.exe", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", r"D:\jcc\tools\capture_game_screen.ps1",
                        "-PrintWindowOut", str(ev_dir / name_a), "-ScreenOut", str(ev_dir / name_b)],
                       capture_output=True, timeout=30)

    ts_str = time.strftime("%Y%m%d-%H%M%S")
    ev_dir = Path(rf"D:\jcc\data\dumps\live\prep-verified-{ts_str}")
    ev_dir.mkdir(parents=True, exist_ok=True)

    t_poll = time.time()
    poll_i = 0
    found_window = False
    snap_a = snap_b = None

    while time.time() - t_poll < args.max_wait:
        poll_i += 1
        outs = sr.scatter([(cso_va, 0x170), (cpl_local, 0x490)], batch_size=10)
        b_sg, b_lp = outs[0], outs[1]
        ts = i32b(b_sg, fm_sg["m_CurrTurnState"][0]) if b_sg else -999
        vb = u64b(b_sg, fm_sg["_vecBuyHero"][0]) if b_sg else 0
        sz = -1
        if is_user_va(vb):
            lb = sr.scatter([(vb, 0x20)])[0]
            sz = i32b(lb, 0x18) if lb else -1
        if poll_i == 1 or poll_i % 8 == 0 or ts == 3:
            M_p, X_p = g.decrypt_params(False)
            lv_p = g.dec_u32(u32b(b_lp, fm_cpl["iTAC_Level"][0]), M_p, X_p)[0] if b_lp else -1
            gd_p = g.dec_u32(u32b(b_lp, fm_cpl["m_iTAC_Money"][0]), M_p, X_p)[0] if b_lp else -1
            print(f"poll #{poll_i} t={time.time()-t_poll:.1f}s turnState={ts} shopSize={sz} lv={lv_p} gold={gd_p}", flush=True)
        if ts == 3 and 1 <= sz <= 10:
            print(f"PREP WINDOW reached (turnState=3, shopSize={sz}); taking snapshots...", flush=True)
            found_window = True
            break
        time.sleep(max(0.2, args.interval))

    if found_window:
        for attempt in range(3):
            if not g.verify_cr3():
                raise SystemExit("CR3 changed during match verification; aborting (scene/process changed)")
            cap_pair("prep_before_pw.png", "prep_before_desk.png", ev_dir)
            snap_a = read_snapshot(f"A{attempt}")
            time.sleep(0.3)
            snap_b = read_snapshot(f"B{attempt}")
            cap_pair("prep_after_pw.png", "prep_after_desk.png", ev_dir)
            sig_a = ([(s["iPos"], s["confID"], s["iCostMoney"], s["iLeftCount"]) for s in snap_a["shop"]], snap_a["localPlayer"]["gold"], snap_a["localPlayer"]["level"])
            sig_b = ([(s["iPos"], s["confID"], s["iCostMoney"], s["iLeftCount"]) for s in snap_b["shop"]], snap_b["localPlayer"]["gold"], snap_b["localPlayer"]["level"])
            if sig_a == sig_b and snap_a["shop"] and snap_a["allFieldRemValid"] and snap_b["allFieldRemValid"]:
                print(f"Stable shop+gold snapshot pair obtained on attempt {attempt+1}")
                break
            print(f"Attempt {attempt+1} unstable (sigA!=sigB or invalid decrypt), retrying...")
            time.sleep(1.5)

    chosen = snap_a if (snap_a and snap_a.get("shop")) else snap_b
    if chosen:
        print("\n=== 核对结果 ===")
        lp = chosen["localPlayer"]
        print(f"turnState={chosen['turnState']} local gold={lp['gold']} level={lp['level']} exp={lp['exp']} life={lp['life']} allRemZero={lp['allRemZero']} mirror={lp['mirrorPlain']} localLevelWeights={chosen.get('localLevelWeights')}")
        for s in sorted(chosen["shop"], key=lambda x: x["iPos"]):
            pn = chosen.get("shopPoolNodes", {}).get(str(s["confID"]), [])
            print(f"  槽 {s['iPos']}: {s['name']} conf={s['confID']} cost={s['iCostMoney']}(price={s['chessPrice']}) iLeftCount={s['iLeftCount']} | poolNodes count/weight/init={[(n['count'], n['weight'], n['initCount']) for n in pn]}")
        print("poolSummaryByQuality [kinds,sumCount,sumInit]:", chosen.get("poolSummaryByQuality"))

        # Reverse UI proxy lookup if shop non-empty (bounded windows around shop bh VAs and CSoGame)
        if chosen["shop"] and k_proxy:
            bh_vas = [int(s["bhAddr"], 16) for s in chosen["shop"]]
            bh_set = set(bh_vas)
            centers = bh_vas + [cso_va]
            pset = set()
            for c in centers:
                for pp in range((c - 0xC00000) & ~0xFFF, (c + 0xC00000) & ~0xFFF, 0x1000):
                    pset.add(pp)
            plist = sorted(pset)
            ref_hits = set()
            for b0 in range(0, len(plist), 4000):
                sub = plist[b0 : b0 + 4000]
                outs = sr.scatter([(p, 0x1000) for p in sub], batch_size=1000, timeout=120)
                for p, data in zip(sub, outs):
                    if not data:
                        continue
                    for off in range(0, 0xFF8, 8):
                        if u64b(data, off) in bh_set:
                            ref_hits.add(p + off - fm_proxy["_buyHeroData"][0])
            if ref_hits:
                hlist = sorted(h for h in ref_hits if is_aligned_ptr(h))
                ks = g.read_u64_batch(hlist)
                proxies = [h for h, k in zip(hlist, ks) if k == k_proxy]
                print(f"\nUI HeroShopSlotItemProxy reverse-matched count={len(proxies)} (scanned {len(plist)} pages)")
                if proxies:
                    pb = sr.scatter([(p, 0x98) for p in proxies], batch_size=1000)
                    bh_by_addr = {int(s["bhAddr"], 16): s for s in chosen["shop"]}
                    proxy_rows = []
                    for p, b in zip(proxies, pb):
                        if not b or len(b) < 0x90:
                            continue
                        bhp = u64b(b, fm_proxy["_buyHeroData"][0])
                        ms = bh_by_addr.get(bhp)
                        prow = {
                            "addr": f"{p:#x}", "slotIndex": i32b(b, fm_proxy["_slotIndex"][0]),
                            "lock": b[fm_proxy["_lock"][0]], "isReady": b[fm_proxy["_isReady"][0]],
                            "buyHeroData": f"{bhp:#x}", "matchedShop": ms,
                        }
                        proxy_rows.append(prow)
                        print(f"  Proxy slotIndex={prow['slotIndex']} lock={prow['lock']} buyData={prow['buyHeroData']} -> matchedShop slot {ms['iPos'] if ms else None} {ms['name'] if ms else None}")
                    chosen["uiProxies"] = proxy_rows
            else:
                print("\nUI proxy reverse search found no pointers to current shop items in bounded windows")
        result = {
            "verifiedAt": time.strftime("%Y-%m-%d %H:%M:%S"),
            "pid": pid, "cr3": f"{g.cr3:#x}", "gaBase": f"{g.ga_base:#x}",
            "csoAddr": f"{cso_va:#x}", "csoClass": g.kmeta[u64b(sr.scatter([(cso_va, 8)])[0])][0],
            "playerMgrAddr": f"{pm_va:#x}", "mySeatId": my_seat,
            "decrypt": {"M": M, "X": X, "formula": "plain = ((enc ^ X) / M) - 1"},
            "snapshotA": snap_a, "snapshotB": snap_b,
        }
        (ev_dir / "verified_state.json").write_text(json.dumps(result, ensure_ascii=False, indent=2), encoding="utf-8")
    else:
        print("No prep window captured within max-wait")

    manifest = {}
    for f in sorted(ev_dir.iterdir()):
        if f.is_file() and f.name != "sha256_manifest.json":
            manifest[f.name] = hashlib.sha256(f.read_bytes()).hexdigest()
    (ev_dir / "sha256_manifest.json").write_text(json.dumps(manifest, indent=2), encoding="utf-8")
    print(f"Evidence directory: {ev_dir} (files={len(manifest)})")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

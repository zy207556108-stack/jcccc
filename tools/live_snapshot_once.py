#!/usr/bin/env python3
"""Fast single-shot read-only snapshot of current match shop / gold / level.

Reads verified offsets baseline (data/dumps/baseline/.../live_offsets_verified.json),
reads crypto params M/X dynamically, decrypts locally in Python, and validates both
modular remainders and the plaintext mirror before publishing (fail-closed).
Reuses cached match roots for this PID/GA when still valid; otherwise discovers roots
via tools/probe_prep_verify.py. Never writes to or injects into the game process.
"""

from __future__ import annotations

import json
import re
import struct
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
from scatter_io import ScatterReader

BASELINE = json.loads(
    Path(r"D:\jcc\data\dumps\baseline\jkchess_hd-2022.3.54f1\live_offsets_verified.json").read_text(encoding="utf-8")
)


def _intify(o):
    if isinstance(o, dict):
        return {k: _intify(v) for k, v in o.items()}
    if isinstance(o, list):
        return [_intify(x) for x in o]
    if isinstance(o, str) and o.startswith("0x"):
        return int(o, 16)
    return o


OFF = _intify(BASELINE["fieldOffsetsLive"])
SLOT_RVA = 0x2425CB4 + 0x88F48F4
ROOT_CACHE = Path(r"D:\jcc\build\match_roots_cache.json")
LATEST_OUT = Path(r"D:\jcc\data\dumps\live\latest_snapshot.json")


def u64(b, o=0):
    return struct.unpack_from("<Q", b, o)[0] if b and o + 8 <= len(b) else 0


def i32(b, o=0):
    return struct.unpack_from("<i", b, o)[0] if b and o + 4 <= len(b) else 0


def u32(b, o=0):
    return struct.unpack_from("<I", b, o)[0] if b and o + 4 <= len(b) else 0


def i16(b, o=0):
    return struct.unpack_from("<h", b, o)[0] if b and o + 2 <= len(b) else 0


def dec(v, M, X):
    e = (v & 0xFFFFFFFF) ^ X
    vs = e - (1 << 32) if e >= 0x80000000 else e
    ms = M if M < 0x80000000 else M - (1 << 32)
    if ms == 0:
        return 0, -1
    q = (abs(vs) // abs(ms)) * (1 if (vs >= 0) == (ms >= 0) else -1)
    return q - 1, vs - q * ms


def load_chess():
    cache = Path(r"D:\WeGameApps\rail_apps\金铲铲之战 PC版（BETA测试）(2002867)\jkchess_hd_Data\Cache")
    for p in cache.glob("*.json"):
        try:
            outer = json.loads(p.read_text(encoding="utf-8-sig"))
        except Exception:
            continue
        if str(outer.get("k", "")).endswith("/chess.js"):
            d = outer["d"] if isinstance(outer.get("d"), dict) else json.loads(outer["d"])
            if isinstance(d, dict) and d.get("data"):
                return d["data"]
    return {}


def find_roots_via_bfs(sr, pid):
    from probe_prep_verify import GameReader
    g = GameReader(sr, pid)
    k_sogame = sorted([k for k, c in g.kmeta.items() if c[0] == "CSoGame" and c[3] >= 50], key=lambda k: -g.kmeta[k][3])[0]
    k_cplayer = sorted([k for k, c in g.kmeta.items() if c[0] == "CPlayer" and c[3] >= 100], key=lambda k: -g.kmeta[k][3])[0]
    cso_va, pm_va, my_seat, _ = g.find_match_roots(k_sogame, k_cplayer)
    ROOT_CACHE.write_text(json.dumps({"pid": pid, "gaBase": g.ga_base, "cr3": f"{g.cr3:#x}", "csoVa": cso_va, "pmVa": pm_va, "savedAt": time.time()}), encoding="utf-8")
    return cso_va, pm_va


def main():
    sr = ScatterReader(Path(r"D:\jcc\build\scatter_work"))
    pid = int(sys.argv[1]) if len(sys.argv) > 1 and sys.argv[1].isdigit() else 0
    if not pid:
        _, procs = sr.send("procs jkchess", 20)
        m = re.search(r"(\d+)\s+jkchess_hd\.exe", procs)
        if not m:
            raise SystemExit("jkchess_hd.exe not running")
        pid = int(m.group(1))

    t0 = time.time()
    rc, att = sr.send(f"attach {pid}", 30)
    if rc != 0 or "OK attached" not in att:
        raise SystemExit("attach failed: " + att[-200:])
    cr3 = re.search(r"cr3=(0x[0-9A-Fa-f]+)", att).group(1)
    ga_base = int(re.search(r"gaBase=(0x[0-9A-Fa-f]+)", att).group(1), 16)
    sg_off = OFF["CSoGame"]
    cpl_off = OFF["CPlayer"]
    pm_off = OFF["CPlayerMgr"]

    cso_va = pm_va = 0
    if ROOT_CACHE.exists():
        try:
            info = json.loads(ROOT_CACHE.read_text(encoding="utf-8"))
            if info.get("pid") == pid and int(info.get("gaBase", 0)) == ga_base and info.get("cr3", cr3) == cr3:
                cso_va, pm_va = int(info["csoVa"]), int(info["pmVa"])
        except Exception:
            cso_va = 0

    def try_read(roots):
        cva = roots[0]
        # Hop 1: CSoGame body
        b_sg = sr.scatter([(cva, 0x340)], batch_size=1)[0]
        if not b_sg or len(b_sg) < 0x170:
            return None
        kc = u64(b_sg, 0)
        vb = u64(b_sg, sg_off["_vecBuyHero"])
        pm = u64(b_sg, sg_off["PlayerMgr"])
        my_seat = i32(b_sg, sg_off["_mySeatId"])
        ts = i32(b_sg, sg_off["m_CurrTurnState"])
        if not (0 <= my_seat <= 7) or not (pm and vb):
            return None

        # Hop 2: klass->name ptr, m_vecPlayer map ptr, List header, key slot
        h2 = sr.scatter([(kc + 0x10, 8), (pm + pm_off["m_vecPlayer"], 8), (vb, 0x20), (ga_base + SLOT_RVA, 8)], batch_size=4)
        if not all(h2[:4]) or not h2[1]:
            return None
        np = u64(h2[0])
        mvp = u64(h2[1])
        itp = u64(h2[2], 0x10)
        sz = i32(h2[2], 0x18)
        kd = u64(h2[3])

        # Hop 3: name string, m_vecPlayer header, shop elements, static_fields ptr
        elem_spec = (itp + 0x20, min(max(sz, 1), 32) * 8) if itp and 0 <= sz <= 32 else (0x10000, 8)
        h3 = sr.scatter([(np, 32) if np else (0x10000, 8), (mvp, 0x60) if mvp else (0x10000, 8), elem_spec, (kd + 0xB8, 8) if kd else (0x10000, 8)], batch_size=4)
        nb, hm, eb, b_sf = h3
        nm = nb.split(b"\0", 1)[0].decode("utf-8", errors="replace") if nb else ""
        if "sogame" not in nm.lower() or not hm or len(hm) < 0x60:
            return None
        arr = u64(hm, 0x10)
        cnt = i32(hm, 0x40)
        head = i32(hm, 0x50)
        sf = u64(b_sf)

        # Hop 4: entries array header+data, keyObj ptr
        arr_max_spec = (arr + 0x18, 8) if arr else (0x10000, 8)
        h4 = sr.scatter([arr_max_spec, (arr + 0x20, min(max(ml_guess := 32, 1), 64) * 0x20) if arr else (0x10000, 8), (sf, 8) if sf else (0x10000, 8)], batch_size=3)
        # Read exact maxLength from h4[0], entries raw read above may cover more than needed (sized 32*32=1024B; ml<=32 typical)
        ml = u64(h4[0]) if h4[0] else 0
        eraw = h4[1] or b""
        key_obj = u64(h4[2])
        if ml <= 0 or ml > 64 or not key_obj:
            return None

        # Hop 5: m_vecPlayer entries exact, M/X pair, shop bh bodies
        ex_raw = eraw
        bh_vas = [u64(eb, j * 8) for j in range(min(max(sz, 0), 16))] if eb and 0 < sz <= 16 else []
        bh_vas = [v for v in bh_vas if v and (v & 7) == 0 and v >= 0x10000]
        hop5_specs = [(key_obj + 0x18, 8)] + [(v, 0x28) for v in bh_vas]
        h5 = sr.scatter(hop5_specs, batch_size=20)
        mx = h5[0]
        bhs = h5[1:]
        M, X = u32(mx, 0), u32(mx, 4)

        p_entries = []
        idx, seen = head, set()
        while 0 <= idx < ml and len(p_entries) < cnt and idx not in seen and idx * 0x20 + 0x18 <= len(ex_raw):
            seen.add(idx)
            off = idx * 0x20
            p_entries.append((i32(ex_raw, off), u64(ex_raw, off + 0x10)))
            nxt = i32(ex_raw, off + 0x0C)
            if nxt == -1:
                break
            idx = nxt
        local_cpl = next((vp for k, vp in p_entries if k == my_seat), 0)
        if not local_cpl:
            return None

        # Hop 6: local CPlayer body, entity bodies for shop items, m_mirroPlayer ptr
        st_ptrs = []
        bh_rows = []
        for v, b in zip(bh_vas, bhs):
            if b and len(b) >= 0x28:
                st = u64(b, int(OFF["TAC_BuyHero"]["stHeroEntity"], 16) if isinstance(OFF["TAC_BuyHero"]["stHeroEntity"], str) else OFF["TAC_BuyHero"]["stHeroEntity"])
                st_ptrs.append(st)
                bh_rows.append((v, b, st))
        mmp_ptr_va = pm + pm_off["m_mirroPlayer"]
        h6 = sr.scatter([(local_cpl, 0x500), (mmp_ptr_va, 8)] + [(s, 0x18) for s in st_ptrs], batch_size=50)
        b_lp, b_mmp_ptr = h6[0], h6[1]
        ent_bodies = h6[2:]
        mmp = u64(b_mmp_ptr)
        if not b_lp or len(b_lp) < 0x490:
            return None
        chair = i16(b_lp, cpl_off["i8ChairId_i16"])
        if chair != my_seat:
            return None

        lv, rlv = dec(u32(b_lp, cpl_off["iTAC_Level_enc"]), M, X)
        exp, rexp = dec(u32(b_lp, cpl_off["iTAC_Exp_enc"]), M, X)
        life, rlife = dec(u32(b_lp, cpl_off["m_iPlayerLife_enc"]), M, X)
        money, rmoney = dec(u32(b_lp, cpl_off["m_iTAC_Money_enc"]), M, X)
        gold_mirror = i32(b_lp, cpl_off["m_iFakeMoney_plain_mirror"])
        if any(r != 0 for r in (rlv, rexp, rlife, rmoney)) or money != gold_mirror:
            return None

        mirror_cnt = -1
        if mmp:
            mb = sr.scatter([(mmp + 0x40, 4)], batch_size=1)[0]
            mirror_cnt = i32(mb) if mb else -1

        smap = {s: sb for s, sb in zip(st_ptrs, ent_bodies) if sb and len(sb) >= 0x18}
        e_off = OFF["TAC_HeroEntity"]
        b_off = OFF["TAC_BuyHero"]
        shop = []
        for e, b, st in bh_rows:
            sb = smap.get(st)
            if not sb:
                continue
            conf = i32(sb, e_off["_iHeroConfID"])
            shop.append({
                "slot": i32(b, b_off["_iPos"]), "confID": conf,
                "cost": i32(b, b_off["_iCostMoney"]), "left": i32(b, b_off["_iLeftCount"]),
                "entityID": i32(sb, e_off["_iEntityID"]), "bhAddr": f"{e:#x}",
            })

        return {
            "timestamp": time.strftime("%Y-%m-%d %H:%M:%S"), "pid": pid, "cr3": cr3,
            "cso": f"{cva:#x}", "csoClass": nm, "mySeat": my_seat, "chair": chair,
            "turnState": ts, "gold": money, "level": lv, "exp": exp, "life": life,
            "goldMirror": gold_mirror, "validated": True,
            "shopListSize": sz, "shop": sorted(shop, key=lambda r: r["slot"]),
            "M": M, "X": X, "m_vecPlayerCount": cnt, "mirrorPlayerCount": mirror_cnt,
        }

    roots = (cso_va, pm_va) if cso_va and pm_va else None
    snap = try_read(roots) if roots else None
    if snap is None:
        new_roots = find_roots_via_bfs(sr, pid)
        snap = try_read(new_roots)
    if snap is None:
        raise SystemExit("snapshot validation failed (remainders/mirror/root invalid); fail-closed, nothing published")

    chess = load_chess()
    for s in snap["shop"]:
        ce = chess.get(str(s["confID"]), {})
        s["name"] = ce.get("name")
        s["chessPrice"] = ce.get("price")
        s["priceMatch"] = (str(ce.get("price")) == str(s["cost"])) if ce else None

    LATEST_OUT.parent.mkdir(parents=True, exist_ok=True)
    LATEST_OUT.write_text(json.dumps(snap, ensure_ascii=False, indent=2), encoding="utf-8")
    Path(r"D:\jcc\build\latest_live_snapshot.json").write_text(json.dumps(snap, ensure_ascii=False, indent=2), encoding="utf-8")
    print(f"耗时 {time.time()-t0:.1f}s | 对局根 {snap['cso']} ({snap['csoClass']}) | seat={snap['mySeat']} turnState={snap['turnState']}")
    print(f"金币(解密)={snap['gold']} (镜像={snap['goldMirror']}, validated={snap['validated']}) | 等级={snap['level']} 经验={snap['exp']} 血量={snap['life']} | m_vecPlayer={snap['m_vecPlayerCount']} mirror={snap['mirrorPlayerCount']}")
    print(f"商店列表 size={snap['shopListSize']}:")
    for s in snap["shop"]:
        print(f"  {s['slot']+1}号槽(iPos={s['slot']}): {s.get('name')} conf={s['confID']} 费用={s['cost']}(表价格={s.get('chessPrice')},一致={s['priceMatch']}) iLeftCount={s['left']}")
    print(f"Saved: {LATEST_OUT}")


if __name__ == "__main__":
    main()

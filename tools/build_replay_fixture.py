#!/usr/bin/env python3
"""Convert verified real-captured match snapshots into C++ GameSnapshot replay JSON fixtures.

Sources (read-only):
  - data/dumps/live/prep-verified-20261224-032342/verified_state.json (snapshotA turnState=3, snapshotB turnState=5)
  - data/sets/S20/19.19.3/units.json (explicit definitionId -> poolKey/star/costTier/name mapping from IdCatalog bundle)

Output:
  - data/replays/S20-19.19.3/prep_window_a_b.json  (JSON array of 2 GameSnapshot objects)
  - data/replays/S20-19.19.3/manifest.json          (provenance, SHA-256 of source & fixture files)
"""
from __future__ import annotations

import datetime
import hashlib
import json
import sys
from pathlib import Path

REPO = Path(r"D:\jcc")
SRC_VERIFIED = REPO / "data" / "dumps" / "live" / "prep-verified-20261224-032342" / "verified_state.json"
UNITS_JSON = REPO / "data" / "sets" / "S20" / "19.19.3" / "units.json"
OUT_DIR = REPO / "data" / "replays" / "S20-19.19.3"
OUT_JSON = OUT_DIR / "prep_window_a_b.json"
OUT_MANIFEST = OUT_DIR / "manifest.json"


def sha256_file(p: Path) -> str:
    return hashlib.sha256(p.read_bytes()).hexdigest()


def fnv1a64_mix(h: int, v: int) -> int:
    mask = (1 << 64) - 1
    h ^= (v & mask)
    h = (h * 1099511628211) & mask
    return h


def offer_token(scene_epoch: int, shop_rev: int, slot: dict) -> int:
    h = 14695981039346656037
    for v in (scene_epoch, shop_rev, int(slot["iPos"]), int(slot["definitionId"]), int(slot["entityId"]), int(slot["bhAddr"])):
        h = fnv1a64_mix(h, int(v))
    return h or 1


def phase_for_turn(turn_state: int) -> tuple[str, int]:
    if turn_state == 3:
        return "Planning", 3
    if turn_state in (6, 7, 8, 1012):
        return "Combat", 6
    if turn_state == 2:
        return "Carousel", 2
    if turn_state == 12:
        return "Settlement", 12
    if turn_state == 13:
        return "PostGame", 13
    if turn_state == 0:
        return "Loading", 0
    if turn_state in (1, 4, 5, 9, 10, 11, 14, 15, 16, 1000, 1010, 1011, 1013, 1014, 1015):
        return "Transition", 5
    return "Unknown", turn_state


def lw_to_arr(pairs) -> list[int]:
    arr = [0] * 5
    for k, v in pairs:
        if 1 <= int(k) <= 5:
            arr[int(k) - 1] = int(v)
    return arr


def convert_snap(raw: dict, top: dict, idx: int, units_by_id: dict, shop_rev: int, scene_epoch: int) -> dict:
    lp = raw["localPlayer"]
    mirror = lp.get("mirrorPlain", {})
    turn_state = int(raw["turnState"])
    phase_name, _ = phase_for_turn(turn_state)

    pool_map = {}
    for conf_key, rows in raw.get("shopPoolNodes", {}).items():
        if not rows:
            continue
        r0 = rows[0]
        cid = int(r0["confID"])
        if cid not in pool_map:
            pool_map[cid] = r0
    pool_nodes = []
    pool_nodes_sorted = sorted(pool_map.values(), key=lambda r: (int(r["quality"]), int(r["confID"])))
    for n in pool_nodes_sorted:
        cid = int(n["confID"])
        pool_nodes.append({
            "mapKey": int(n.get("mapKey", cid)),
            "confID": cid,
            "quality": int(n["quality"]),
            "weight": int(n["weight"]),
            "count": int(n["count"]),
            "initCount": int(n["initCount"]),
            "poolKey": cid,
        })

    pool_summary = {}
    for q, vals in raw.get("poolSummaryByQuality", {}).items():
        if isinstance(vals, dict):
            pool_summary[str(q)] = {"kinds": int(vals["kinds"]), "sumCount": int(vals["sumCount"]), "sumInit": int(vals["sumInit"])}
        else:
            pool_summary[str(q)] = {"kinds": int(vals[0]), "sumCount": int(vals[1]), "sumInit": int(vals[2])}

    shop_slots = []
    sorted_shop = sorted(raw["shop"], key=lambda s: int(s["iPos"]))
    for i, s in enumerate(sorted_shop):
        cid = int(s["confID"])
        ud = units_by_id.get(cid, {})
        pool_key = int(ud.get("poolKey", 0)) if ud.get("poolEligible", False) else 0
        pn = pool_map.get(cid)
        slot = {
            "index": i,
            "iPos": int(s["iPos"]),
            "occupied": True,
            "sold": False,
            "lockFlag": False,
            "lockKnown": False,
            "shopLocked": False,
            "shopLockedKnown": False,
            "definitionId": cid,
            "poolKey": pool_key,
            "name": ud.get("name", s.get("name", "")),
            "star": int(ud.get("star", 1)),
            "costTier": int(ud.get("costTier", 0)),
            "cost": int(s["iCostMoney"]),
            "leftCount": int(s["iLeftCount"]),
            "entityId": int(s["entityID"]),
            "bhAddr": int(s["bhAddr"], 16),
            "poolPriceMatch": bool(s.get("priceMatch")) if s.get("priceMatch") is not None else False,
            "poolPriceMatchKnown": s.get("priceMatch") is not None,
            "poolNodeCount": int(pn["count"]) if pn else -1,
            "poolNodeCountKnown": pn is not None,
        }
        slot["offerToken"] = offer_token(scene_epoch, shop_rev, slot)
        shop_slots.append(slot)

    level_weights = {}
    for lv, pairs in raw.get("levelWeights", {}).items():
        level_weights[str(int(lv))] = lw_to_arr(pairs)

    exp_m = mirror.get("exp")
    life_m = mirror.get("life")
    money_m = mirror.get("money")
    m_val = int(top["decrypt"]["M"])
    x_val = int(top["decrypt"]["X"])

    return {
        "schema": 1,
        "localSeq": idx + 1,
        "processEpoch": 1,
        "sceneEpoch": scene_epoch,
        "shopRevision": shop_rev,
        "semanticHash": 0,
        "capturedAtMs": 100000 + idx * 200,  # monotonic replay clock; original wall clock in manifest.json
        "captureDurationMs": 0,
        "ttlMs": 500,
        "stale": False,
        "staleReason": "",
        "inMatch": True,
        "validForRead": True,
        "validForAuto": False,
        "layoutVerified": True,
        "conflicts": [],
        "warnings": ["offline replay fixture converted from verified_state.json; capturedAtMs is replay clock, see manifest.json"],
        "pid": int(top["pid"]),
        "cr3": int(str(top["cr3"]), 16),
        "gaBase": int(str(top["gaBase"]), 16),
        "processStartTime": 0,
        "csoAddr": int(top["csoAddr"], 16),
        "playerMgrAddr": int(top["playerMgrAddr"], 16),
        "localPlayerAddr": 0,
        "heroPoolAddr": int(str(lp.get("heroPool", "0")), 16) if lp.get("heroPool") else 0,
        "csoClassName": top["csoClass"],
        "mySeatId": int(top["mySeatId"]),
        "turnState": turn_state,
        "phase": phase_name,
        "phaseCode": turn_state,
        "roomId": "",
        "battleId": "match2-prep-verified-20261224",
        "sceneId": 0,
        "gameStartTime": 0,
        "matchKey": "offline-replay-match2",
        "gold": int(lp["gold"]),
        "level": int(lp["level"]),
        "exp": int(lp["exp"]),
        "hp": int(lp["life"]),
        "goldMirror": int(money_m) if money_m is not None else 0,
        "expMirror": int(exp_m) if exp_m is not None else 0,
        "lifeMirror": int(life_m) if life_m is not None else 0,
        "cryptoRemaindersOk": bool(lp.get("allRemZero")),
        "goldMirrorMatch": money_m is not None and int(money_m) == int(lp["gold"]),
        "expMirrorMatch": exp_m is not None and int(exp_m) == int(lp["exp"]),
        "lifeMirrorMatch": life_m is not None and int(life_m) == int(lp["life"]),
        "cryptoM": m_val,
        "cryptoX": x_val,
        "shopLocked": False,
        "shopLockKnown": False,
        "unitCap": -1,
        "benchCapacity": 0,
        "uiGoldAvailable": False,
        "uiGoldText": "",
        "uiGoldValue": -1,
        "uiGoldMatches": False,
        "coinViewAddr": 0,
        "goldTextAddr": 0,
        "shop": shop_slots,
        "shopListSize": int(raw["shopListSize"]),
        "uiProxyAddrs": [],
        "uiProxiesMatched": 0,
        "poolNodes": pool_nodes,
        "levelWeightsPercent": level_weights,
        "localLevelWeightsPercent": lw_to_arr(raw.get("localLevelWeights", [])),
        "poolSummaryByQuality": pool_summary,
        "lastPoolReadAtMs": 100000 + idx * 200,
        "players": [],
        "units": [],
        "mVecPlayerCount": 0,
        "mirrorPlayerCount": -1,
    }


def main() -> int:
    top = json.loads(SRC_VERIFIED.read_text(encoding="utf-8"))
    units_doc = json.loads(UNITS_JSON.read_text(encoding="utf-8"))
    units_by_id = {int(u["definitionId"]): u for u in units_doc["units"]}

    raw_a = top["snapshotA"]
    raw_b = top["snapshotB"]

    def fp(shop):
        return [(int(s["iPos"]), int(s["confID"]), int(s["iCostMoney"]), int(s["entityID"]), int(s["bhAddr"], 16)) for s in sorted(shop, key=lambda x: int(x["iPos"]))]

    shop_rev_a = 1
    shop_rev_b = 1 if fp(raw_a["shop"]) == fp(raw_b["shop"]) else 2
    snap_a = convert_snap(raw_a, top, 0, units_by_id, shop_rev_a, 1)
    snap_b = convert_snap(raw_b, top, 1, units_by_id, shop_rev_b, 1)

    OUT_DIR.mkdir(parents=True, exist_ok=True)
    text = json.dumps([snap_a, snap_b], ensure_ascii=False, indent=2)
    OUT_JSON.write_text(text, encoding="utf-8")

    manifest = {
        "schema": 1,
        "generatedAt": datetime.datetime.now().isoformat(timespec="seconds"),
        "purpose": "Real-captured match 2 prep-window replay fixture for offline C++ counter/advise replay (jcc --replay).",
        "season": "S20",
        "setId": "19",
        "clientDataVersion": "19.19.3",
        "sourceFile": str(SRC_VERIFIED.relative_to(REPO)).replace("\\", "/"),
        "sourceSha256": sha256_file(SRC_VERIFIED),
        "sourceVerifiedAt": top.get("verifiedAt"),
        "notes": [
            "snapshotA and snapshotB are the verified double-read A/B captures of match 2; shop semantic content and gold are identical while turnState differs (3 -> 5), matching the known double-read semantics.",
            "poolNodes contains pool nodes for shop-offered poolKeys (captured in shopPoolNodes); full-pool kind sums are preserved in poolSummaryByQuality.",
            "capturedAtMs uses a synthetic monotonic replay clock (original wall time is sourceVerifiedAt).",
            "All names/poolKey/star/costTier come from verified units.json IdCatalog bundle.",
        ],
        "fixtureFile": str(OUT_JSON.relative_to(REPO)).replace("\\", "/"),
        "fixtureSha256": sha256_file(OUT_JSON),
        "snapshotCount": 2,
        "shopPoolNodesCountPerSnapshot": [len(snap_a["poolNodes"]), len(snap_b["poolNodes"])],
    }
    OUT_MANIFEST.write_text(json.dumps(manifest, ensure_ascii=False, indent=2), encoding="utf-8")
    print(f"wrote {OUT_JSON} ({OUT_JSON.stat().st_size} bytes) and manifest.json")
    print("shop snapshot A:", [(s["iPos"], s["name"], s["cost"], s["poolKey"], s["leftCount"], s["poolNodeCount"]) for s in snap_a["shop"]])
    print("gold/level/exp/hp:", snap_a["gold"], snap_a["level"], snap_a["exp"], snap_a["hp"])
    return 0


if __name__ == "__main__":
    sys.exit(main())

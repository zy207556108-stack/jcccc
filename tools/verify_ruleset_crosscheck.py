#!/usr/bin/env python3
"""Independent cross-check of data/sets/S20/19.19.3 bundle against all source ground truths.

Verifies (without trusting the generator's logic):
  - manifest file SHA-256 and canonical bundleFingerprint
  - units.json row-by-row definitionId/name/costTier/heroType against local chess.js cache
  - poolKey mapping consistency (group 1-star root; distinct suffix groups never share poolKey)
  - pool init copies 30/25/18/10/9 against baseline JSON, pool_nodes_live.json and full-walk sums
  - L1-L10 odds rows against both live_offsets_verified.json and verified_state.json
  - layout_baseline.json offsets & decrypt slot RVA against live_offsets_verified.json
Writes build/audit/ruleset_crosscheck.json and exits nonzero on any mismatch.
"""
from __future__ import annotations

import hashlib
import json
import sys
from pathlib import Path

REPO = Path(r"D:\jcc")
BUNDLE = REPO / "data" / "sets" / "S20" / "19.19.3"
BASELINE_JSON = REPO / "data" / "dumps" / "baseline" / "jkchess_hd-2022.3.54f1" / "live_offsets_verified.json"
VERIFIED_STATE = REPO / "data" / "dumps" / "live" / "prep-verified-20261224-032342" / "verified_state.json"
POOL_NODES = REPO / "build" / "pool_nodes_live.json"
OUT_REPORT = REPO / "build" / "audit" / "ruleset_crosscheck.json"


def load_chess_source():
    cache = Path(r"D:\WeGameApps\rail_apps\金铲铲之战 PC版（BETA测试）(2002867)\jkchess_hd_Data\Cache")
    for p in sorted(cache.glob("*.json")):
        try:
            outer = json.loads(p.read_text(encoding="utf-8-sig"))
        except Exception:
            continue
        if str(outer.get("k", "")).endswith("/chess.js"):
            d = outer["d"] if isinstance(outer.get("d"), dict) else json.loads(outer["d"])
            if isinstance(d, dict) and isinstance(d.get("data"), dict) and d["data"]:
                return d["data"], p, outer
    raise RuntimeError("chess.js cache not found")


def main() -> int:
    checks = []
    errors = []

    def check(name: str, cond: bool, detail: str = ""):
        checks.append({"name": name, "ok": bool(cond), "detail": detail})
        if not cond:
            errors.append(f"{name}: {detail}")

    for name in ("manifest.json", "units.json", "pool.json", "odds.json", "ruleset.json", "layout_baseline.json"):
        check(f"exists:{name}", (BUNDLE / name).exists())
    if errors:
        OUT_REPORT.parent.mkdir(parents=True, exist_ok=True)
        OUT_REPORT.write_text(json.dumps({"ok": False, "checks": checks, "errors": errors}, ensure_ascii=False, indent=2), encoding="utf-8")
        print("\n".join(errors))
        return 1

    manifest = json.loads((BUNDLE / "manifest.json").read_text(encoding="utf-8"))
    units_doc = json.loads((BUNDLE / "units.json").read_text(encoding="utf-8"))
    pool_doc = json.loads((BUNDLE / "pool.json").read_text(encoding="utf-8"))
    odds_doc = json.loads((BUNDLE / "odds.json").read_text(encoding="utf-8"))
    rules_doc = json.loads((BUNDLE / "ruleset.json").read_text(encoding="utf-8"))
    layout_doc = json.loads((BUNDLE / "layout_baseline.json").read_text(encoding="utf-8"))
    baseline = json.loads(BASELINE_JSON.read_text(encoding="utf-8"))
    vstate = json.loads(VERIFIED_STATE.read_text(encoding="utf-8"))["snapshotA"]
    chess, chess_path, chess_outer = load_chess_source()

    # 1. Manifest hashes & fingerprint
    files = manifest["files"]
    for fname, sha in files.items():
        actual = hashlib.sha256((BUNDLE / fname).read_bytes()).hexdigest()
        check(f"fileSha:{fname}", actual.lower() == str(sha).lower(), f"expected {sha}, got {actual}")
    canonical = (
        f"season={manifest['season']}\n"
        f"mode={manifest['mode']}\n"
        f"clientDataVersion={manifest['clientDataVersion']}\n"
        f"rulesVersion={manifest['rulesVersion']}\n"
    )
    for name in sorted(files.keys()):
        canonical += f"{name}={str(files[name]).lower()}\n"
    fp = hashlib.sha256(canonical.encode("utf-8")).hexdigest()
    check("bundleFingerprint", fp == manifest["bundleFingerprint"], f"computed {fp}")

    # 2. Units vs chess.js row-by-row
    urows = {int(u["definitionId"]): u for u in units_doc["units"]}
    check("units count unique", len(urows) == len(units_doc["units"]) and len(urows) == len(chess) == 487,
          f"urows={len(urows)} units={len(units_doc['units'])} chess={len(chess)}")

    groups = {}
    for k in chess:
        groups.setdefault(int(k) % 10000, []).append(int(k))
    group_root = {}
    for g, ids in groups.items():
        ones = [i for i in ids if str(i).startswith("1")]
        if len(ones) != 1:
            check("group one-star root", False, f"group {g} ones={ones}")
        group_root[g] = ones[0] if ones else 0

    bad_rows = 0
    bad_poolkeys = 0
    for k, c in chess.items():
        cid = int(k)
        u = urows.get(cid)
        if u is None:
            bad_rows += 1
            continue
        price = int(str(c.get("price", "0")))
        ht = int(str(c.get("heroType", "0")))
        if u["name"] != c.get("name") or u["costTier"] != price or u["heroType"] != ht:
            bad_rows += 1
        expected_elig = (ht == 0 and price in (1, 2, 3, 4, 5))
        expected_pk = group_root[cid % 10000] if expected_elig else 0
        if u["poolEligible"] != expected_elig or u["poolKey"] != expected_pk:
            bad_poolkeys += 1
        if 0 in u["traits"] or -1 in u["traits"]:
            bad_rows += 1
    check("all 487 rows name/costTier/heroType match chess.js", bad_rows == 0, f"bad_rows={bad_rows}")
    check("all poolKey/poolEligible mappings match form-group root rule", bad_poolkeys == 0, f"bad_poolkeys={bad_poolkeys}")
    check("13567 cost is 4 not ID digit guess", urows[13567]["costTier"] == 4 and urows[13567]["name"] == "悠米")
    check("distinct form suffix groups never share poolKey", urows[11550]["poolKey"] != urows[11565]["poolKey"] and urows[21550]["poolKey"] == urows[11550]["poolKey"])

    # 3. Pool init counts triple-checked
    expected_init = {1: 30, 2: 25, 3: 18, 4: 10, 5: 9}
    check("pool.json poolInitCountByCost", {int(k): v for k, v in pool_doc["poolInitCountByCost"].items()} == expected_init)
    check("baseline poolInitCountByCost", {int(k): v for k, v in baseline["rulesetAndPoolVerified"]["poolInitCountByCost"].items()} == expected_init)
    psq = vstate["poolSummaryByQuality"]
    sums_ok = all(psq[str(q)][2] == psq[str(q)][0] * expected_init[q] for q in range(1, 6))
    check("live full-walk sumInit == kinds*initPerCost for all 5 qualities", sums_ok,
          json.dumps(psq, ensure_ascii=False))
    pn = json.loads(POOL_NODES.read_text(encoding="utf-8"))
    pn_init_sets = {}
    for n in pn:
        pn_init_sets.setdefault(int(n["quality"]), set()).add(int(n["initCount"]))
        check("pool node mapKey==confID", n["mapKey"] == n["confID"], str(n))
    check("pool_nodes_live initCount sets are exact singletons", pn_init_sets == {1: {30}, 2: {25}, 3: {18}, 4: {10}, 5: {9}},
          str({k: sorted(v) for k, v in pn_init_sets.items()}))

    # 4. Level weights double-checked
    lw = {int(k): v for k, v in odds_doc["levelWeightsPercent"].items()}
    base_lw = {int(k): v for k, v in baseline["rulesetAndPoolVerified"]["levelWeightsPercent"].items()}
    vs_lw = {}
    for lv, pairs in vstate["levelWeights"].items():
        arr = [0] * 5
        for k, v in pairs:
            if 1 <= int(k) <= 5:
                arr[int(k) - 1] = int(v)
        vs_lw[int(lv)] = arr
    check("odds L1-L10 == baseline JSON", lw == base_lw and set(lw.keys()) == set(range(1, 11)))
    check("odds L1-L10 == live verified_state m_mapLevelWeigth", lw == vs_lw and set(vs_lw.keys()) == set(range(1, 11)))
    check("every odds row sums to 100", all(sum(v) == 100 for v in lw.values()))
    check("ruleset L11 not present (unverified)", "11" not in rules_doc.get("oddsByLevel", {}) and 11 not in lw)

    # 5. Star rules & unverified gates
    sr = rules_doc["starRules"]
    check("starRules 1..3 verified 1/3/9", sr["1"]["poolCopiesOut"] == 1 and sr["2"]["poolCopiesOut"] == 3 and sr["3"]["poolCopiesOut"] == 9 and all(sr[str(i)]["verified"] for i in (1, 2, 3)))
    check("starRules 4 poolCopiesOut null & unverified", sr["4"]["poolCopiesOut"] is None and sr["4"]["verified"] is False)

    # 6. layout_baseline offsets & slot RVA
    check("decrypt slot RVA computed from terms", int(layout_doc["gaRva"]["decryptSlotRva"], 16) == (0x2425CB4 + 0x88F48F4))
    check("decrypt slot term sum string consistency", hex(int(layout_doc["gaRva"]["decryptSlotTermA"], 16) + int(layout_doc["gaRva"]["decryptSlotTermB"], 16))[2:].lower() in layout_doc["gaRva"]["decryptSlotRva"].lower())

    remap = {
        "i8ChairId_i16": "i8ChairId", "iTAC_Level_enc": "iTAC_Level", "iTAC_Exp_enc": "iTAC_Exp",
        "m_iPlayerLife_enc": "m_iPlayerLife", "m_iFakeLife_plain_mirror": "m_iFakeLife",
        "m_iFakeExp_plain_mirror": "m_iFakeExp", "m_iFakeMoney_plain_mirror": "m_iFakeMoney",
    }
    field_mismatches = []
    for grp, d in baseline["fieldOffsetsLive"].items():
        for k, v in d.items():
            if not isinstance(v, str) or not v.startswith("0x"):
                continue
            if k == "refreshMoney_decoy":
                continue
            nk = remap.get(k, k)
            got = layout_doc["verifiedLiveFieldOffsets"].get(grp, {}).get(nk)
            if got != int(v, 16):
                field_mismatches.append((grp, nk, v, got))
    check("layout_baseline verifiedLiveFieldOffsets match baseline", not field_mismatches, str(field_mismatches[:10]))

    for fname, doc in (("units.json", units_doc), ("pool.json", pool_doc), ("odds.json", odds_doc), ("ruleset.json", rules_doc), ("layout_baseline.json", layout_doc)):
        check(f"{fname} identity fields match manifest",
              doc.get("season") == manifest["season"] and str(doc.get("setId")) == manifest["mode"] and doc.get("version") == manifest["clientDataVersion"])

    report = {
        "ok": not errors,
        "checksTotal": len(checks),
        "checksPassed": sum(1 for c in checks if c["ok"]),
        "checks": checks,
        "errors": errors,
        "chessSourceFile": str(chess_path),
        "chessInnerVersion": chess_outer.get("d") if isinstance(chess_outer.get("d"), str) else "object-wrapper",
        "poolSummaryObserved": psq,
    }
    OUT_REPORT.parent.mkdir(parents=True, exist_ok=True)
    OUT_REPORT.write_text(json.dumps(report, ensure_ascii=False, indent=2), encoding="utf-8")
    print(f"ruleset crosscheck: {report['checksPassed']}/{report['checksTotal']} passed, ok={report['ok']} -> {OUT_REPORT}")
    if errors:
        print("\n".join(errors[:20]))
    return 0 if report["ok"] else 1


if __name__ == "__main__":
    sys.exit(main())

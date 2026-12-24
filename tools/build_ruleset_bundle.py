#!/usr/bin/env python3
"""Build the S20 19.19.3 static ruleset bundle (6 deterministic JSON files).

Sources (read-only):
  - local chess.js cache (*.json whose outer["k"] ends with "/chess.js"; outer["d"] str or dict)
  - live_offsets_verified.json baseline
  - build/pool_nodes_live.json (63 captured CTAC_HeroKuNode rows)
  - data/dumps/live/prep-verified-20261224-032342/verified_state.json (full pool walk + odds cross-check)

Modes:
  default            generate manifest.json + 5 data files into --out-dir (deterministic bytes)
  --rehash-manifest  recompute files[*] SHA-256 and bundleFingerprint in <dir>/manifest.json only
"""
from __future__ import annotations

import argparse
import hashlib
import json
import re
import sys
from collections import Counter, defaultdict
from pathlib import Path

REPO_ROOT = Path(r"D:/jcc")
DEFAULT_OUT_DIR = Path(r"D:/jcc/data/sets/S20/19.19.3")
DEFAULT_CHESS_CACHE_DIR = Path(
    r"D:\WeGameApps\rail_apps\金铲铲之战 PC版（BETA测试）(2002867)\jkchess_hd_Data\Cache"
)
DEFAULT_BASELINE_JSON = Path(
    r"D:/jcc/data/dumps/baseline/jkchess_hd-2022.3.54f1/live_offsets_verified.json"
)
DEFAULT_POOL_NODES_JSON = Path(r"D:/jcc/build/pool_nodes_live.json")
DEFAULT_VERIFIED_STATE_JSON = Path(
    r"D:/jcc/data/dumps/live/prep-verified-20261224-032342/verified_state.json"
)

RULES_VERSION = "s20-19.19.3-verified-20261224"
EXPECTED_SEASON = "S20"
EXPECTED_SET_ID = "19"
EXPECTED_VERSION = "19.19.3"
COST_TIERS = [1, 2, 3, 4, 5]
EXPECTED_POOL_INIT = {"1": 30, "2": 25, "3": 18, "4": 10, "5": 9}
DATA_FILES = [
    "layout_baseline.json",
    "odds.json",
    "pool.json",
    "ruleset.json",
    "units.json",
]

GAME_ASSEMBLY_SHA256 = "F770C1A11C21FF212F3867F70CB53A0E5D193C1E4A30AC84B4F3DCC4E69AB60A"
METADATA_SHA256 = "e4507dd97f3dce11d8b941f62046ac2b3f380b519cb6ea56af6c0c9b75a14158"

FIELD_KEY_RENAMES = {
    "i8ChairId_i16": "i8ChairId",
    "iTAC_Level_enc": "iTAC_Level",
    "iTAC_Exp_enc": "iTAC_Exp",
    "m_iPlayerLife_enc": "m_iPlayerLife",
    "m_iFakeLife_plain_mirror": "m_iFakeLife",
    "m_iFakeExp_plain_mirror": "m_iFakeExp",
    "m_iFakeMoney_plain_mirror": "m_iFakeMoney",
}
LAYOUT_GROUPS = [
    "CSoGame",
    "CPlayerMgr",
    "CPlayer",
    "TAC_BuyHero",
    "TAC_HeroEntity",
    "CTAC_HeroPool",
    "CTAC_HeroKuGroup",
    "CTAC_HeroKuNode",
    "HeroShopSlotItemProxy",
]

STRICT_INT_RE = re.compile(r"^-?\d+$")


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def sha256_file(path: Path) -> str:
    return sha256_bytes(path.read_bytes())


def canonical_fingerprint_input(manifest: dict) -> str:
    canonical = (
        "season=" + str(manifest["season"]) + "\n"
        + "mode=" + str(manifest["mode"]) + "\n"
        + "clientDataVersion=" + str(manifest["clientDataVersion"]) + "\n"
        + "rulesVersion=" + str(manifest["rulesVersion"]) + "\n"
    )
    files = manifest["files"]
    for name in sorted(files.keys(), key=lambda s: s.encode("utf-8")):
        canonical += name + "=" + str(files[name]).lower() + "\n"
    return canonical


def compute_bundle_fingerprint(manifest: dict) -> str:
    canonical = canonical_fingerprint_input(manifest)
    return hashlib.sha256(canonical.encode("utf-8")).hexdigest()


def dump_pretty(obj) -> bytes:
    return json.dumps(obj, ensure_ascii=False, sort_keys=True, indent=2).encode("utf-8")


def dump_units(obj) -> bytes:
    pretty = dump_pretty(obj)
    if len(pretty) <= 200 * 1024:
        return pretty
    # Keep units.json within the ~100-200KB budget: compact, sorted keys, UTF-8, deterministic.
    return json.dumps(
        obj, ensure_ascii=False, sort_keys=True, separators=(",", ":")
    ).encode("utf-8")


def repo_rel_or_abs(path: Path) -> str:
    resolved = path.resolve()
    try:
        rel = resolved.relative_to(REPO_ROOT.resolve())
        return rel.as_posix()
    except ValueError:
        return str(resolved)


def rehash_manifest_dir(target_dir: Path) -> int:
    manifest_path = target_dir / "manifest.json"
    raw = manifest_path.read_bytes()
    manifest = json.loads(raw.decode("utf-8-sig"))
    if not isinstance(manifest, dict):
        raise SystemExit(f"manifest.json is not an object: {manifest_path}")
    files = manifest.get("files")
    if not isinstance(files, dict) or not files:
        files = {}
    names = sorted(files.keys(), key=lambda s: s.encode("utf-8")) if files else sorted(DATA_FILES)
    new_files = {}
    for name in names:
        if "/" in name or "\\" in name or ".." in name or not name:
            raise SystemExit(f"invalid file name in manifest files: {name!r}")
        fp = target_dir / name
        if not fp.is_file():
            raise SystemExit(f"missing file listed in manifest: {fp}")
        new_files[name] = sha256_file(fp)
    manifest["files"] = new_files
    manifest["bundleFingerprint"] = compute_bundle_fingerprint(manifest)
    manifest_path.write_bytes(dump_pretty(manifest))
    print(f"[rehash-manifest] updated {manifest_path} bundleFingerprint={manifest['bundleFingerprint']}")
    return 0


def load_chess_cache(cache_dir: Path):
    if not cache_dir.is_dir():
        raise SystemExit(f"chess cache dir not found: {cache_dir}")
    candidates = []
    for p in sorted(cache_dir.glob("*.json"), key=lambda x: str(x)):
        try:
            raw = p.read_bytes()
            outer = json.loads(raw.decode("utf-8-sig"))
        except Exception:
            continue
        if not isinstance(outer, dict):
            continue
        if not str(outer.get("k", "")).endswith("/chess.js"):
            continue
        d_raw = outer.get("d")
        try:
            if isinstance(d_raw, dict):
                d = d_raw
            elif isinstance(d_raw, str):
                d = json.loads(d_raw)
            else:
                continue
        except Exception:
            continue
        if isinstance(d, dict) and isinstance(d.get("data"), dict) and d["data"]:
            candidates.append((p, raw, outer, d))
    if not candidates:
        raise SystemExit(f"no valid /chess.js cache entry found in {cache_dir}")

    # Prefer exact expected version/season/setId match deterministically; require exactly one such match.
    matching = []
    for item in candidates:
        d = item[3]
        if (
            str(d.get("version")) == EXPECTED_VERSION
            and str(d.get("season")) == EXPECTED_SEASON
            and str(d.get("setId")) == EXPECTED_SET_ID
        ):
            matching.append(item)
    chosen_pool = matching if matching else candidates
    if len(chosen_pool) != 1:
        raise SystemExit(
            f"expected exactly 1 matching chess.js cache entry, got {len(chosen_pool)}: "
            + ", ".join(str(c[0]) for c in chosen_pool)
        )
    return chosen_pool[0]


def parse_trait_fields(species, cls):
    traits = set()
    sentinels = set()
    for field in (species, cls):
        text = "" if field is None else str(field)
        for raw_tok in text.split("|"):
            tok = raw_tok.strip()
            if tok == "":
                continue
            if not STRICT_INT_RE.match(tok):
                raise AssertionError(f"non-numeric trait token {tok!r} in species={species!r} class={cls!r}")
            val = int(tok, 10)
            if val in (0, -1):
                sentinels.add(val)
            else:
                assert val > 0, f"unexpected non-positive trait id {val}"
                traits.add(val)
    return sorted(traits), sorted(sentinels)


def parse_int_or_none(value):
    if value is None:
        return None
    text = str(value).strip()
    if not STRICT_INT_RE.match(text):
        return None
    return int(text, 10)


def build_bundle(args) -> int:
    out_dir = Path(args.out_dir)
    baseline_path = Path(args.baseline_json)
    pool_nodes_path = Path(args.pool_nodes_json)
    verified_state_path = Path(args.verified_state_json)

    baseline_bytes = baseline_path.read_bytes()
    baseline_sha = sha256_bytes(baseline_bytes)
    baseline = json.loads(baseline_bytes.decode("utf-8-sig"))

    rpv = baseline["rulesetAndPoolVerified"]
    pool_init = {str(k): int(v) for k, v in rpv["poolInitCountByCost"].items()}
    assert pool_init == EXPECTED_POOL_INIT, f"poolInitCountByCost mismatch: {pool_init}"

    level_weights = {
        str(k): [int(x) for x in row] for k, row in rpv["levelWeightsPercent"].items()
    }
    assert set(level_weights.keys()) == {str(i) for i in range(1, 11)}, level_weights.keys()
    for k in range(1, 11):
        row = level_weights[str(k)]
        assert len(row) == 5 and all(x >= 0 for x in row) and sum(row) == 100, (k, row)

    vs = json.loads(verified_state_path.read_bytes().decode("utf-8-sig"))
    sa = vs["snapshotA"]

    # Cross-check odds against verified_state.json snapshotA.levelWeights ([[cost, pct], ...]).
    vs_weights_raw = sa["levelWeights"]
    assert set(vs_weights_raw.keys()) == {str(i) for i in range(1, 11)}, vs_weights_raw.keys()
    for lv in range(1, 11):
        pairs = vs_weights_raw[str(lv)]
        kv = {int(p[0]): int(p[1]) for p in pairs}
        assert len(pairs) == 5 and set(kv.keys()) == {1, 2, 3, 4, 5}, (lv, pairs)
        row_from_vs = [kv[c] for c in COST_TIERS]
        assert row_from_vs == level_weights[str(lv)], (lv, row_from_vs, level_weights[str(lv)])

    # Normalize poolSummaryByQuality (live format: [kinds, sumCount, sumInit] or dict) and assert sumInit.
    psq_raw = sa["poolSummaryByQuality"]
    assert set(psq_raw.keys()) == {str(q) for q in range(1, 6)}, psq_raw.keys()
    psq_obs = {}
    for q in range(1, 6):
        entry = psq_raw[str(q)]
        if isinstance(entry, dict):
            kinds = int(entry["kinds"])
            sum_count = int(entry["sumCount"])
            sum_init = int(entry["sumInit"])
        else:
            kinds, sum_count, sum_init = int(entry[0]), int(entry[1]), int(entry[2])
        assert sum_init == kinds * pool_init[str(q)], (q, kinds, sum_init, pool_init[str(q)])
        psq_obs[str(q)] = {"kinds": kinds, "sumCount": sum_count, "sumInit": sum_init}

    pool_nodes = json.loads(pool_nodes_path.read_bytes().decode("utf-8-sig"))
    assert isinstance(pool_nodes, list) and len(pool_nodes) == 63, len(pool_nodes)
    for n in pool_nodes:
        assert int(n["mapKey"]) == int(n["confID"]), n
        assert str(int(n["mapKey"]))[0] == "1", n
    known_live_subset = sorted({int(n["mapKey"]) for n in pool_nodes})
    assert len(known_live_subset) == 63
    known_live_set = set(known_live_subset)

    cache_path, cache_raw, _outer, inner = load_chess_cache(Path(args.chess_cache_dir))
    cache_sha = sha256_bytes(cache_raw)
    chess = inner["data"]
    assert len(chess) == 487, f"expected 487 chess rows, got {len(chess)}"
    for k in chess.keys():
        assert isinstance(k, str) and len(k) == 5 and k.isdigit() and k[0] in "1234", k

    for n in pool_nodes:
        mk = str(int(n["mapKey"]))
        assert mk in chess, f"live pool key {mk} missing in chess.js"
        assert int(n["quality"]) == int(chess[mk]["price"]), (mk, n["quality"], chess[mk]["price"])

    groups = defaultdict(list)
    for k, row in chess.items():
        groups[int(k) % 10000].append((int(k), row))

    assert len(groups) == 128, f"expected 128 suffix groups, got {len(groups)}"
    group_size_dist = Counter(len(g) for g in groups.values())
    assert group_size_dist == Counter({4: 119, 3: 1, 1: 8}), group_size_dist

    group_root1 = {}
    group_star_order_ids = {}
    for gk, rows in groups.items():
        names = {str(r.get("name")) for _, r in rows}
        prices = {str(r.get("price")) for _, r in rows}
        assert len(names) == 1, f"group {gk} has differing names: {names}"
        assert len(prices) == 1, f"group {gk} has differing prices: {prices}"
        ones = [kid for kid, _ in rows if str(kid)[0] == "1"]
        assert len(ones) == 1, f"group {gk} must have exactly one 1-prefix root, got {ones}"
        group_root1[gk] = ones[0]

        ordered = sorted(rows, key=lambda kr: int(str(kr[0])[0]))
        prefixes = [int(str(kid)[0]) for kid, _ in ordered]
        assert prefixes == list(range(1, len(ordered) + 1)), (gk, prefixes)
        group_star_order_ids[gk] = [kid for kid, _ in ordered]

        sell_prices_nonneg = []
        for _, r in ordered:
            sp = parse_int_or_none(r.get("sellPrice"))
            if sp is not None and sp >= 0:
                sell_prices_nonneg.append(sp)
        if sell_prices_nonneg:
            assert all(
                sell_prices_nonneg[i] <= sell_prices_nonneg[i + 1]
                for i in range(len(sell_prices_nonneg) - 1)
            ), (gk, sell_prices_nonneg)

    assert "13567" in chess and int(chess["13567"]["price"]) == 4
    assert str(chess["13567"]["name"]) == "悠米"
    assert int(chess["17553"]["price"]) == 5
    assert int(chess["12557"]["price"]) == 2

    units = []
    for k in sorted(chess.keys(), key=lambda s: int(s)):
        row = chess[k]
        definition_id = int(k)
        group = definition_id % 10000
        root1 = group_root1[group]
        star = int(k[0])
        assert group_star_order_ids[group][star - 1] == definition_id, (k, group_star_order_ids[group])
        cost_tier = int(str(row["price"]))
        hero_type = int(str(row["heroType"]))
        pool_eligible = (hero_type == 0 and cost_tier in COST_TIERS)
        pool_key = root1 if pool_eligible else 0
        shop_price = cost_tier if 1 <= cost_tier <= 5 else None
        parsed_sell = parse_int_or_none(row.get("sellPrice"))
        # sellPrice "-1" is an unsellable-summon sentinel -> JSON null (sellGold is >=0 or null).
        sell_gold = parsed_sell if (parsed_sell is not None and parsed_sell >= 0) else None
        traits, sentinels = parse_trait_fields(row.get("species"), row.get("class"))
        picture = str(row.get("picture", ""))
        name = str(row["name"])
        assert name != ""
        in_live_subset = root1 in known_live_set
        if in_live_subset:
            assert pool_eligible and pool_key == root1

        units.append(
            {
                "definitionId": definition_id,
                "poolKey": pool_key,
                "star": star,
                "costTier": cost_tier,
                "shopPrice": shop_price,
                "sellGold": sell_gold,
                "poolEligible": pool_eligible,
                "name": name,
                "heroType": hero_type,
                "traits": traits,
                "sentinelFlags": sentinels,
                "picture": picture,
                "inKnownLivePoolKeySubset": in_live_subset,
            }
        )

    units_by_def = {u["definitionId"]: u for u in units}
    assert len(units_by_def) == 487
    assert units_by_def[11550]["poolKey"] == 11550
    assert units_by_def[21550]["poolKey"] == 11550 and units_by_def[21550]["star"] == 2
    assert units_by_def[31550]["poolKey"] == 11550
    assert units_by_def[13567]["costTier"] == 4 and units_by_def[13567]["shopPrice"] == 4
    assert units_by_def[11565]["poolKey"] == 11565
    assert units_by_def[22557]["poolKey"] == 12557 and units_by_def[22557]["star"] == 2

    pool_entries_map = {}
    for u in units:
        if not u["poolEligible"]:
            assert u["poolKey"] == 0
            continue
        pk = u["poolKey"]
        ct = u["costTier"]
        if pk in pool_entries_map:
            assert pool_entries_map[pk]["costTier"] == ct
        else:
            pool_entries_map[pk] = {
                "poolKey": pk,
                "costTier": ct,
                "initialCopies": pool_init[str(ct)],
                "shopEligible": True,
                "verified": True,
                "inKnownLivePoolKeySubset": pk in known_live_set,
            }
    pool_entries = [pool_entries_map[pk] for pk in sorted(pool_entries_map.keys())]
    assert all(pk in pool_entries_map for pk in known_live_subset)

    inner_meta = {
        "version": str(inner.get("version")),
        "season": str(inner.get("season")),
        "setId": str(inner.get("setId")),
        "time": str(inner.get("time")),
    }
    assert inner_meta["version"] == EXPECTED_VERSION
    assert inner_meta["season"] == EXPECTED_SEASON
    assert inner_meta["setId"] == EXPECTED_SET_ID

    units_doc = {
        "season": EXPECTED_SEASON,
        "setId": EXPECTED_SET_ID,
        "version": EXPECTED_VERSION,
        "count": len(units),
        "costTiers": COST_TIERS,
        "buyPriceFieldIgnored": "all '0' decoy; shopCost uses live TAC_BuyHero._iCostMoney cross-checked with chess.js price",
        "poolKeySemantics": "poolKey = 1-star group root (min id with prefix '1' in id%10000 suffix group) for poolEligible units; 0 otherwise; inKnownLivePoolKeySubset marks form-group root membership in the 63 captured live pool node keys",
        "units": units,
    }

    pool_doc = {
        "season": EXPECTED_SEASON,
        "setId": EXPECTED_SET_ID,
        "version": EXPECTED_VERSION,
        "poolInitCountByCost": pool_init,
        "poolInitCountVerified": True,
        "poolCountPrimaryPlane": "CTAC_HeroKuNode.m_iCount",
        "shopLeftCountSemantics": "TAC_BuyHero._iLeftCount mirrors CTAC_HeroKuNode.m_iCount in same window; never sum iLeftCount into pool deductions",
        "knownLivePoolKeysSubset": known_live_subset,
        "poolSummaryByQualityObserved": psq_obs,
        "sourceEvidence": "live CTAC_HeroKuNode.m_iInitCount per quality singleton {1:30,2:25,3:18,4:10,5:9} across full walk in prep-verified-20261224-032342 + pool_nodes_live.json + live_offsets_verified.json",
        "entries": pool_entries,
    }

    odds_doc = {
        "season": EXPECTED_SEASON,
        "setId": EXPECTED_SET_ID,
        "version": EXPECTED_VERSION,
        "verified": True,
        "costTiers": COST_TIERS,
        "source": "live CTAC_HeroPool.m_mapLevelWeigth cross-checked with live_offsets_verified.json and verified_state.json (every row sum=100)",
        "levelWeightsPercent": level_weights,
    }

    ruleset_doc = {
        "season": EXPECTED_SEASON,
        "setId": EXPECTED_SET_ID,
        "version": EXPECTED_VERSION,
        "rulesVersion": RULES_VERSION,
        "modeKey": EXPECTED_SET_ID,
        "costTiers": COST_TIERS,
        "costTierCount": 5,
        "maxStar": 4,
        "maxLevelWithVerifiedOdds": 10,
        "shopSlots": 5,
        "shopSlotsVerified": True,
        "refreshCost": None,
        "refreshCostVerified": False,
        "refreshCostLiveFieldNote": "CPlayer.refreshCost (CostData*) -> CostValue; read live, never hardcode 2",
        "starRules": {
            "1": {"mergeArity": 3, "poolCopiesOut": 1, "verified": True},
            "2": {"mergeArity": 3, "poolCopiesOut": 3, "verified": True},
            "3": {"mergeArity": 3, "poolCopiesOut": 9, "verified": True},
            "4": {"mergeArity": 3, "poolCopiesOut": None, "verified": False},
        },
        "interestBands": [],
        "interestBandsCandidate": [10, 20, 30, 50],
        "interestCap": None,
        "interestVerified": False,
        "xpToNext": {},
        "xpVerified": False,
        "renormalizeEmptyCostBands": True,
        "renormalizeEmptyCostBandsVerified": False,
        "shopReturnBeforeRefresh": True,
        "shopReturnBeforeRefreshVerified": False,
        "poolCountPrimaryPlane": "CTAC_HeroKuNode.m_iCount",
        "eliminationReturnRule": "unverified_interval_envelope",
        "starPoolConsumptionSource": "standard 3-merge: star1/2/3 poolCopiesOut = 1/3/9 (mergeArity 3); 4-star pool consumption NOT verified -> null/verified=false so runtime fails closed",
    }

    term_a = 0x2425CB4
    term_b = 0x88F48F4
    decrypt_slot_rva = hex(term_a + term_b)
    assert term_a + term_b == 0xAD1A5A8
    expr = str(baseline["intWrapperCrypto"]["slotRvaExpression"])
    expr_hex_tokens = re.findall(r"0x[0-9a-fA-F]+", expr)
    assert int(expr_hex_tokens[-1], 16) == int(decrypt_slot_rva, 16), (expr, decrypt_slot_rva)
    decrypt_fn_rva = str(baseline["intWrapperCrypto"]["decryptFnRva"])
    encrypt_fn_rva = str(baseline["intWrapperCrypto"]["encryptFnRva"])
    assert int(decrypt_fn_rva, 16) == 0x2425C70
    assert int(encrypt_fn_rva, 16) == 0x2425ED0

    field_offsets_live = baseline["fieldOffsetsLive"]
    verified_offsets = {}
    for group in LAYOUT_GROUPS:
        assert group in field_offsets_live, f"missing group {group} in baseline fieldOffsetsLive"
        gmap = {}
        for k, v in field_offsets_live[group].items():
            if k == "refreshMoney_decoy":
                continue
            if not (isinstance(v, str) and v.lower().startswith("0x")):
                continue
            canonical_key = FIELD_KEY_RENAMES.get(k, k)
            gmap[canonical_key] = int(v, 16)
            # Also expose canonical runtime FieldInfo alias m_iTAC_Money alongside m_iTAC_Money_enc.
            if canonical_key == "m_iTAC_Money_enc":
                gmap["m_iTAC_Money"] = int(v, 16)
        verified_offsets[group] = gmap

    cplayer_offsets = verified_offsets["CPlayer"]
    for required_name in (
        "i8ChairId",
        "iTAC_Level",
        "iTAC_Exp",
        "m_iPlayerLife",
        "m_iFakeMoney",
        "m_iTAC_Money",
        "m_iTAC_Money_enc",
        "m_stTACBuyHero",
    ):
        assert required_name in cplayer_offsets, (required_name, cplayer_offsets)
    assert "refreshMoney_decoy" not in cplayer_offsets and "note" not in cplayer_offsets
    assert verified_offsets["TAC_BuyHero"]["stHeroEntity"] == 0x10
    assert "m_heroPool" in verified_offsets["CTAC_HeroPool"]
    assert "_player" in verified_offsets["CTAC_HeroPool"]

    layout_doc = {
        "schema": 1,
        "season": EXPECTED_SEASON,
        "setId": EXPECTED_SET_ID,
        "version": EXPECTED_VERSION,
        "source": {
            "baselinePath": repo_rel_or_abs(baseline_path),
            "baselineSha256": baseline_sha,
            "gameAssemblySha256": GAME_ASSEMBLY_SHA256,
            "metadataSha256": METADATA_SHA256,
            "verifiedAt": baseline["verifiedAt"],
        },
        "gaRva": {
            "asmVecBegin": "0xB0C8A28",
            "asmVecEnd": "0xB0C8A30",
            "classCacheSlot": "0xB0C97E8",
            "globalMetadataSlot": "0xB0C99E8",
            "decryptSlotRva": decrypt_slot_rva,
            "decryptSlotTermA": f"0x{term_a:X}",
            "decryptSlotTermB": f"0x{term_b:X}",
            "decryptFnRva": decrypt_fn_rva,
            "encryptFnRva": encrypt_fn_rva,
        },
        "verifiedLiveFieldOffsets": verified_offsets,
        "poolInitCountByCost": pool_init,
        "levelWeightsPercent": level_weights,
    }

    out_dir.mkdir(parents=True, exist_ok=True)
    docs = [
        ("units.json", units_doc, dump_units(units_doc)),
        ("pool.json", pool_doc, dump_pretty(pool_doc)),
        ("odds.json", odds_doc, dump_pretty(odds_doc)),
        ("ruleset.json", ruleset_doc, dump_pretty(ruleset_doc)),
        ("layout_baseline.json", layout_doc, dump_pretty(layout_doc)),
    ]
    for name, _obj, payload in docs:
        (out_dir / name).write_bytes(payload)

    files_map = {}
    for name in DATA_FILES:
        files_map[name] = sha256_file(out_dir / name)
        assert re.fullmatch(r"[0-9a-f]{64}", files_map[name])

    manifest = {
        "schema": 1,
        "season": EXPECTED_SEASON,
        "mode": EXPECTED_SET_ID,
        "setId": EXPECTED_SET_ID,
        "clientDataVersion": EXPECTED_VERSION,
        "rulesVersion": RULES_VERSION,
        "clientBuildGuid": "",
        "source": {
            "chessJsCachePath": str(cache_path.resolve()),
            "chessJsCacheSha256": cache_sha,
            "chessJsInnerMeta": inner_meta,
            "baselineJsonPath": repo_rel_or_abs(baseline_path),
            "baselineJsonSha256": baseline_sha,
            "verifiedAt": baseline["verifiedAt"],
            "collector": "tools/build_ruleset_bundle.py",
        },
        "verified": {
            "poolInitialCopies": True,
            "levelWeightsL1_L10": True,
            "starPoolConsumption1To3": True,
            "starPoolConsumption4": False,
            "shopCostFieldCrossChecked": True,
            "interestBands": False,
            "refreshCostStatic": False,
            "renormalizeEmptyCostBands": False,
            "shopReturnBeforeRefresh": False,
        },
        "files": files_map,
        "bundleFingerprint": "",
    }
    manifest["bundleFingerprint"] = compute_bundle_fingerprint(manifest)
    (out_dir / "manifest.json").write_bytes(dump_pretty(manifest))

    # Post-write self-check against bytes actually on disk.
    reread_manifest = json.loads((out_dir / "manifest.json").read_bytes().decode("utf-8"))
    assert compute_bundle_fingerprint(reread_manifest) == reread_manifest["bundleFingerprint"]
    for name, expected_sha in reread_manifest["files"].items():
        assert sha256_file(out_dir / name) == expected_sha, name
    for name, _obj, _payload in docs:
        parsed = json.loads((out_dir / name).read_bytes().decode("utf-8"))
        assert parsed["season"] == EXPECTED_SEASON
        assert parsed["setId"] == EXPECTED_SET_ID
        assert parsed["version"] == EXPECTED_VERSION

    units_size = (out_dir / "units.json").stat().st_size
    summary = {
        "outDir": str(out_dir),
        "chessCachePath": str(cache_path.resolve()),
        "chessCacheSha256": cache_sha,
        "chessRows": len(units),
        "suffixGroups": len(groups),
        "groupSizeDist": {str(k): v for k, v in sorted(group_size_dist.items())},
        "distinctPoolKeys": len(pool_entries),
        "poolEligibleRows": sum(1 for u in units if u["poolEligible"]),
        "nonPoolRows": sum(1 for u in units if not u["poolEligible"]),
        "knownLivePoolKeysSubsetCount": len(known_live_subset),
        "poolSummaryByQualityObserved": psq_obs,
        "unitsJsonBytes": units_size,
        "filesBytes": {name: (out_dir / name).stat().st_size for name, _o, _b in docs}
        | {"manifest.json": (out_dir / "manifest.json").stat().st_size},
        "bundleFingerprint": manifest["bundleFingerprint"],
        "innerMeta": inner_meta,
    }
    print(json.dumps(summary, ensure_ascii=False, indent=2))
    return 0


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description="Build S20 19.19.3 ruleset bundle or rehash manifest.")
    parser.add_argument("--out-dir", default=str(DEFAULT_OUT_DIR), help="output bundle directory")
    parser.add_argument("--chess-cache-dir", default=str(DEFAULT_CHESS_CACHE_DIR), help="WeGame Cache directory")
    parser.add_argument("--baseline-json", default=str(DEFAULT_BASELINE_JSON), help="live_offsets_verified.json path")
    parser.add_argument("--pool-nodes-json", default=str(DEFAULT_POOL_NODES_JSON), help="pool_nodes_live.json path")
    parser.add_argument(
        "--verified-state-json",
        default=str(DEFAULT_VERIFIED_STATE_JSON),
        help="verified_state.json path",
    )
    parser.add_argument(
        "--rehash-manifest",
        metavar="DIR",
        default=None,
        help="only recompute files SHA-256 and bundleFingerprint in DIR/manifest.json",
    )
    args = parser.parse_args(argv)
    if args.rehash_manifest is not None:
        return rehash_manifest_dir(Path(args.rehash_manifest))
    return build_bundle(args)


if __name__ == "__main__":
    sys.exit(main())

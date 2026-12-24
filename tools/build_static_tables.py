#!/usr/bin/env python3
"""Build S20 19.19.3 static traits / items / augments JSON tables + manifest.

Sources (read-only):
  - local cache *.json files whose outer["k"] ends with /trait.js, /equip.js, /hex.js
    (outer["d"] may be a JSON string or an already-parsed dict)
  - /chess.js cache for species/class set cross-check
  - main ruleset bundle manifest.json and units.json (never modified here)

Modes:
  default                        generate traits.json, items.json, augments.json,
                                 static_tables_manifest.json into --out-dir
  --rehash-manifest <dir>        recompute files[*] SHA-256 and bindingFingerprint in
                                 <dir>/static_tables_manifest.json only
"""
from __future__ import annotations

import argparse
import hashlib
import json
from collections import Counter, defaultdict
from pathlib import Path

REPO_ROOT = Path(r"D:/jcc")
DEFAULT_OUT_DIR = Path(r"D:/jcc/data/sets/S20/19.19.3")
DEFAULT_CACHE_DIR = Path(
    r"D:\WeGameApps\rail_apps\金铲铲之战 PC版（BETA测试）(2002867)\jkchess_hd_Data\Cache"
)

EXPECTED_SEASON = "S20"
EXPECTED_SET_ID = "19"
EXPECTED_VERSION = "19.19.3"

KIND_MAPPING = {
    "基础装备": "Basic",
    "成型装备": "Completed",
    "光明武器": "Radiant",
    "神器装备": "Artifact",
    "转职纹章": "Emblem",
    "辅助装备": "Support",
    "特殊装备": "Special",
    "-1": "Unknown",
}

REQUIRED_DATA_FILES = ("traits.json", "items.json", "augments.json")


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def sha256_file(path: Path) -> str:
    return sha256_bytes(path.read_bytes())


def dump_pretty(obj) -> bytes:
    return json.dumps(obj, ensure_ascii=False, sort_keys=True, indent=2).encode("utf-8")


def canonical_fingerprint_input(manifest: dict) -> str:
    canonical = (
        f"season={manifest['season']}\n"
        f"mode={manifest['mode']}\n"
        f"clientDataVersion={manifest['clientDataVersion']}\n"
        f"rulesVersion={manifest['rulesVersion']}\n"
    )
    files = manifest["files"]
    for name in sorted(files.keys(), key=lambda s: s.encode("utf-8")):
        canonical += f"{name}={str(files[name]).lower()}\n"
    return canonical


def compute_binding_fingerprint(manifest: dict) -> str:
    return sha256_bytes(canonical_fingerprint_input(manifest).encode("utf-8"))


def is_safe_file_name(name: str) -> bool:
    return (
        bool(name)
        and name not in (".", "..")
        and "/" not in name
        and "\\" not in name
        and ".." not in name
    )


def rehash_manifest_dir(target_dir: Path) -> int:
    manifest_path = target_dir / "static_tables_manifest.json"
    manifest = json.loads(manifest_path.read_bytes().decode("utf-8-sig"))
    if not isinstance(manifest, dict):
        raise SystemExit(f"static_tables_manifest.json is not an object: {manifest_path}")
    files = manifest.get("files")
    if not isinstance(files, dict) or not files:
        files = {name: "" for name in REQUIRED_DATA_FILES}
    new_files = {}
    for name in sorted(files.keys(), key=lambda s: s.encode("utf-8")):
        if not is_safe_file_name(name):
            raise SystemExit(f"invalid file name in static_tables_manifest files: {name!r}")
        fp = target_dir / name
        if not fp.is_file():
            raise SystemExit(f"missing file listed in static_tables_manifest: {fp}")
        new_files[name] = sha256_file(fp).lower()
    manifest["files"] = new_files
    manifest["bindingFingerprint"] = compute_binding_fingerprint(manifest)
    manifest_path.write_bytes(dump_pretty(manifest))
    print(
        f"[rehash-manifest] updated {manifest_path} "
        f"bindingFingerprint={manifest['bindingFingerprint']}"
    )
    return 0


def load_cache_table(cache_dir: Path, suffix: str) -> tuple[Path, bytes, dict, dict]:
    if not cache_dir.is_dir():
        raise SystemExit(f"cache dir not found: {cache_dir}")
    matches = []
    for p in sorted(cache_dir.glob("*.json"), key=lambda x: str(x)):
        try:
            raw = p.read_bytes()
            outer = json.loads(raw.decode("utf-8-sig"))
        except Exception:
            continue
        if not isinstance(outer, dict):
            continue
        if not str(outer.get("k", "")).endswith(suffix):
            continue
        d_raw = outer.get("d")
        try:
            d = d_raw if isinstance(d_raw, dict) else json.loads(d_raw)
        except Exception:
            continue
        if isinstance(d, dict) and isinstance(d.get("data"), dict) and d["data"]:
            matches.append((p.resolve(), raw, d, d["data"]))
    assert len(matches) == 1, f"expected exactly one cache entry for {suffix}, got {len(matches)}"
    return matches[0]


def assert_inner_meta(d: dict, label: str) -> dict:
    meta = {
        "version": d.get("version"),
        "season": d.get("season"),
        "setId": str(d.get("setId")),
        "time": d.get("time"),
    }
    assert meta["version"] == EXPECTED_VERSION, f"{label} version mismatch: {meta}"
    assert meta["season"] == EXPECTED_SEASON, f"{label} season mismatch: {meta}"
    assert meta["setId"] == EXPECTED_SET_ID, f"{label} setId mismatch: {meta}"
    assert isinstance(meta["time"], str) and meta["time"], f"{label} missing time"
    return meta


def parse_pipe_ints(value) -> set[int]:
    out: set[int] = set()
    for tok in str(value if value is not None else "").split("|"):
        tok = tok.strip()
        if tok in ("", "0", "-1"):
            continue
        out.add(int(tok))
    return out


def build_traits(trait_data: dict, chess_data: dict, units_doc: dict) -> dict:
    assert len(trait_data) == 108, f"trait.js row count expected 108, got {len(trait_data)}"
    groups: dict[int, list[dict]] = defaultdict(list)
    for key, row in trait_data.items():
        assert isinstance(row, dict), f"trait row {key} is not a dict"
        cid = int(row["checkId"])
        assert cid > 0, f"non-positive checkId {cid}"
        assert type(row["type"]) is int and row["type"] in (0, 1), f"bad trait type {row['type']}"
        assert isinstance(row["name"], str) and row["name"], f"empty trait name for {cid}"
        assert isinstance(row["desc"], str), f"non-string desc for {cid}"
        groups[cid].append(row)

    species_check_ids = {cid for cid, rows in groups.items() if int(rows[0]["type"]) == 0}
    class_check_ids = {cid for cid, rows in groups.items() if int(rows[0]["type"]) == 1}

    species_from_chess: set[int] = set()
    class_from_chess: set[int] = set()
    for row in chess_data.values():
        species_from_chess |= parse_pipe_ints(row.get("species"))
        class_from_chess |= parse_pipe_ints(row.get("class"))
    assert species_check_ids == species_from_chess, (
        f"species set mismatch: only_trait={sorted(species_check_ids - species_from_chess)} "
        f"only_chess={sorted(species_from_chess - species_check_ids)}"
    )
    assert class_check_ids == class_from_chess, (
        f"class set mismatch: only_trait={sorted(class_check_ids - class_from_chess)} "
        f"only_chess={sorted(class_from_chess - class_check_ids)}"
    )
    assert not (species_check_ids & class_check_ids), "species and class checkId overlap"

    traits_out = []
    for cid in sorted(groups.keys()):
        rows = groups[cid]
        assert len({r["name"] for r in rows}) == 1, f"group {cid} has multiple names"
        assert len({int(r["type"]) for r in rows}) == 1, f"group {cid} has multiple types"
        assert len({int(r["maxLevel"]) for r in rows}) == 1, f"group {cid} maxLevel mismatch"
        rows_sorted = sorted(rows, key=lambda r: int(r["level"]))
        level_nums = [int(r["level"]) for r in rows_sorted]
        assert level_nums == list(range(1, len(rows) + 1)), f"group {cid} level sequence {level_nums}"
        max_level = int(rows_sorted[0]["maxLevel"])
        assert max_level == len(rows), f"group {cid} maxLevel != len(rows)"
        nums = [int(r["num"]) for r in rows_sorted]
        assert all(n > 0 for n in nums), f"group {cid} non-positive threshold {nums}"
        assert all(nums[i] >= nums[i - 1] for i in range(1, len(nums))), f"group {cid} thresholds decrease"
        for r in rows_sorted:
            num_list = [int(x) for x in str(r["numList"]).split("|") if x.strip() != ""]
            assert num_list == nums, f"group {cid} numList {num_list} != nums {nums}"
        ttype = int(rows_sorted[0]["type"])
        levels = [
            {"level": int(r["level"]), "num": int(r["num"]), "desc": r["desc"]}
            for r in rows_sorted
        ]
        traits_out.append(
            {
                "checkId": cid,
                "name": rows_sorted[0]["name"],
                "type": ttype,
                "kind": "species" if ttype == 0 else "class",
                "maxLevel": max_level,
                "thresholds": nums,
                "levels": levels,
            }
        )

    assert len(traits_out) == 49, f"expected 49 traits, got {len(traits_out)}"
    assert len(species_check_ids) == 35 and len(class_check_ids) == 14
    check_id_set = {t["checkId"] for t in traits_out}
    unit_traits = {int(tid) for u in units_doc["units"] for tid in u.get("traits", [])}
    assert unit_traits <= check_id_set, f"units.json traits missing from trait.js: {sorted(unit_traits - check_id_set)}"
    assert unit_traits == check_id_set, f"trait.js checkIds unused by units.json: {sorted(check_id_set - unit_traits)}"

    return {
        "season": EXPECTED_SEASON,
        "setId": EXPECTED_SET_ID,
        "version": EXPECTED_VERSION,
        "count": len(traits_out),
        "traits": traits_out,
    }


def build_items(equip_data: dict, trait_check_ids: set[int]) -> dict:
    assert len(equip_data) == 172, f"equip.js row count expected 172, got {len(equip_data)}"
    item_ids = {int(k) for k in equip_data.keys()}
    assert len(item_ids) == 172, "duplicate item ids in equip.js"

    items_out = []
    recipe_count = 0
    emblem_count = 0
    for k, row in equip_data.items():
        assert isinstance(row, dict), f"equip row {k} not a dict"
        item_id = int(row["id"])
        assert item_id == int(k), f"equip outer key {k} != id {row['id']}"
        assert item_id > 0, f"non-positive item id {item_id}"
        assert isinstance(row["name"], str) and row["name"], f"empty item name for {item_id}"
        raw_type = row["type"]
        assert isinstance(raw_type, str), f"non-string item type for {item_id}"
        kind = KIND_MAPPING.get(raw_type, "Unknown")

        s1 = int(row["synthesis1"])
        s2 = int(row["synthesis2"])
        assert (s1 == 0) == (s2 == 0), f"item {item_id} partial synthesis ({s1}, {s2})"
        if s1 == 0:
            components = []
        else:
            assert s1 > 0 and s2 > 0, f"item {item_id} non-positive components ({s1}, {s2})"
            assert s1 in item_ids and s2 in item_ids, f"item {item_id} component not in equip table"
            components = [s1, s2]
            recipe_count += 1

        fetter_raw = row.get("fetterID")
        fetter_str = "" if fetter_raw is None else str(fetter_raw).strip()
        if fetter_str in ("", "0", "-1"):
            emblem_trait_id = None
        else:
            emblem_trait_id = int(fetter_str)
            assert emblem_trait_id > 0 and emblem_trait_id in trait_check_ids, (
                f"item {item_id} emblemTraitId {emblem_trait_id} not in trait checkIds"
            )
            emblem_count += 1

        items_out.append(
            {
                "id": item_id,
                "name": row["name"],
                "rawType": raw_type,
                "kind": kind,
                "components": components,
                "emblemTraitId": emblem_trait_id,
            }
        )

    items_out.sort(key=lambda x: x["id"])
    assert recipe_count == 55 and len(items_out) - recipe_count == 117
    assert emblem_count == 21, f"expected 21 emblem items, got {emblem_count}"
    assert all(i["id"] != 0 and 0 not in i["components"] for i in items_out)

    return {
        "season": EXPECTED_SEASON,
        "setId": EXPECTED_SET_ID,
        "version": EXPECTED_VERSION,
        "count": len(items_out),
        "kindMapping": dict(KIND_MAPPING),
        "items": items_out,
    }


def build_augments(hex_data: dict) -> dict:
    assert len(hex_data) == 364, f"hex.js row count expected 364, got {len(hex_data)}"
    seen_ids: set[int] = set()
    augments_out = []
    level_counts: Counter[int] = Counter()
    for k, v in hex_data.items():
        assert isinstance(v, dict), f"hex row {k} not a dict"
        assert str(k) == str(v["id"]), f"hex outer key {k} != id {v['id']}"
        aid = int(v["id"])
        assert aid > 0 and aid not in seen_ids, f"bad or duplicate augment id {aid}"
        seen_ids.add(aid)
        level = int(v["level"])
        assert 1 <= level <= 3, f"unexpected augment level {level}"
        level_counts[level] += 1
        assert type(v["is_legend"]) is int and v["is_legend"] in (0, 1), (
            f"augment {aid} is_legend not int 0/1: {v['is_legend']!r}"
        )
        is_legend = v["is_legend"] != 0
        het_raw = v.get("hero_enhancement_type", "0")
        het_str = str(het_raw).strip()
        assert het_str.lstrip("-").isdigit(), f"augment {aid} non-numeric hero_enhancement_type {het_raw!r}"
        hero_et = int(het_str) if het_str else 0
        assert isinstance(v["name"], str) and v["name"], f"augment {aid} empty name"
        assert isinstance(v["desc"], str) and isinstance(v["icon"], str), f"augment {aid} bad desc/icon"
        augments_out.append(
            {
                "id": aid,
                "name": v["name"],
                "level": level,
                "isLegend": is_legend,
                "heroEnhancementType": hero_et,
                "desc": v["desc"],
                "icon": v["icon"],
            }
        )

    augments_out.sort(key=lambda x: x["id"])
    assert dict(level_counts) == {1: 97, 2: 146, 3: 121}, f"augment level distribution {dict(level_counts)}"

    return {
        "season": EXPECTED_SEASON,
        "setId": EXPECTED_SET_ID,
        "version": EXPECTED_VERSION,
        "count": len(augments_out),
        "augments": augments_out,
    }


def generate(out_dir: Path, cache_dir: Path) -> int:
    main_manifest_path = out_dir / "manifest.json"
    if not main_manifest_path.is_file():
        main_manifest_path = DEFAULT_OUT_DIR / "manifest.json"
    units_path = out_dir / "units.json"
    if not units_path.is_file():
        units_path = DEFAULT_OUT_DIR / "units.json"
    main_manifest = json.loads(main_manifest_path.read_bytes().decode("utf-8-sig"))
    units_doc = json.loads(units_path.read_bytes().decode("utf-8-sig"))
    assert isinstance(main_manifest, dict) and isinstance(units_doc, dict)

    season = str(main_manifest["season"])
    mode = str(main_manifest["mode"])
    client_data_version = str(main_manifest["clientDataVersion"])
    rules_version = str(main_manifest["rulesVersion"])
    assert season == EXPECTED_SEASON and mode == EXPECTED_SET_ID
    assert client_data_version == EXPECTED_VERSION

    trait_path, trait_raw, trait_inner, trait_data = load_cache_table(cache_dir, "/trait.js")
    equip_path, equip_raw, equip_inner, equip_data = load_cache_table(cache_dir, "/equip.js")
    hex_path, hex_raw, hex_inner, hex_data = load_cache_table(cache_dir, "/hex.js")
    chess_path, chess_raw, _chess_inner, chess_data = load_cache_table(cache_dir, "/chess.js")

    trait_meta = assert_inner_meta(trait_inner, "trait.js")
    equip_meta = assert_inner_meta(equip_inner, "equip.js")
    hex_meta = assert_inner_meta(hex_inner, "hex.js")
    assert trait_meta["time"] == equip_meta["time"] == hex_meta["time"]

    chess_sha = sha256_bytes(chess_raw)
    expected_chess_sha = main_manifest.get("source", {}).get("chessJsCacheSha256")
    if expected_chess_sha:
        assert chess_sha.lower() == str(expected_chess_sha).lower(), (
            f"chess.js cache sha256 {chess_sha} != main manifest chessJsCacheSha256 {expected_chess_sha} "
            f"({chess_path})"
        )

    traits_doc = build_traits(trait_data, chess_data, units_doc)
    trait_check_ids = {t["checkId"] for t in traits_doc["traits"]}
    items_doc = build_items(equip_data, trait_check_ids)
    augments_doc = build_augments(hex_data)

    out_dir.mkdir(parents=True, exist_ok=True)
    payloads = {
        "traits.json": dump_pretty(traits_doc),
        "items.json": dump_pretty(items_doc),
        "augments.json": dump_pretty(augments_doc),
    }
    files_sha = {}
    for name, data in payloads.items():
        (out_dir / name).write_bytes(data)
        files_sha[name] = sha256_bytes(data)

    manifest = {
        "schema": 1,
        "season": season,
        "mode": mode,
        "setId": str(main_manifest.get("setId", mode)),
        "clientDataVersion": client_data_version,
        "rulesVersion": rules_version,
        "source": {
            "tables": {
                "trait.js": {
                    "path": str(trait_path),
                    "sha256": sha256_bytes(trait_raw),
                    "version": trait_meta["version"],
                    "season": trait_meta["season"],
                    "setId": trait_meta["setId"],
                    "time": trait_meta["time"],
                    "rows": len(trait_data),
                },
                "equip.js": {
                    "path": str(equip_path),
                    "sha256": sha256_bytes(equip_raw),
                    "version": equip_meta["version"],
                    "season": equip_meta["season"],
                    "setId": equip_meta["setId"],
                    "time": equip_meta["time"],
                    "rows": len(equip_data),
                },
                "hex.js": {
                    "path": str(hex_path),
                    "sha256": sha256_bytes(hex_raw),
                    "version": hex_meta["version"],
                    "season": hex_meta["season"],
                    "setId": hex_meta["setId"],
                    "time": hex_meta["time"],
                    "rows": len(hex_data),
                },
            },
            "chessJsCacheSha256": str(expected_chess_sha) if expected_chess_sha else chess_sha,
            "collectedBy": "tools/build_static_tables.py",
        },
        "verified": {
            "staticCacheVersionBound": True,
            "traitSpeciesClassMappingCrossChecked": True,
            "itemRecipeClosureInEquipTable": True,
            "emblemTraitIdInTraitCheckIds": True,
            "runtimeLinkageVerified": False,
        },
        "counts": {
            "traits": len(traits_doc["traits"]),
            "items": len(items_doc["items"]),
            "augments": len(augments_doc["augments"]),
        },
        "files": files_sha,
        "bindingFingerprint": "",
    }
    manifest["bindingFingerprint"] = compute_binding_fingerprint(manifest)
    (out_dir / "static_tables_manifest.json").write_bytes(dump_pretty(manifest))

    print(f"[build_static_tables] wrote 4 static files to {out_dir}")
    print(f"  traits={manifest['counts']['traits']} (species=35, class=14), "
          f"items={manifest['counts']['items']} (recipes=55, emblems=21), "
          f"augments={manifest['counts']['augments']}")
    print(f"  bindingFingerprint={manifest['bindingFingerprint']}")
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out-dir", default=str(DEFAULT_OUT_DIR), help="output directory")
    parser.add_argument("--cache-dir", default=str(DEFAULT_CACHE_DIR), help="client cache directory")
    parser.add_argument(
        "--rehash-manifest",
        metavar="DIR",
        default=None,
        help="only recompute files SHA-256 and bindingFingerprint in DIR/static_tables_manifest.json",
    )
    args = parser.parse_args()
    if args.rehash_manifest is not None:
        return rehash_manifest_dir(Path(args.rehash_manifest))
    return generate(Path(args.out_dir), Path(args.cache_dir))


if __name__ == "__main__":
    raise SystemExit(main())

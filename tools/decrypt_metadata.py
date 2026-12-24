#!/usr/bin/env python3
"""Offline IL2CPP metadata extractor for the verified jkchess_hd build.

Pipeline (read-only against GameAssembly.dll on disk; never loads/executes it):
  1. Locate PE resource ID 130.
  2. Decrypt outer XXTEA (6 rounds, key "E8FF" padded to 16 bytes, trailing length word).
  3. Restore the custom 32-byte prefix at metadata offset 0x08 using the 20-round ChaCha
     block function with the game's custom state layout.
  4. Decrypt each metadata string and string-literal entry with its position-derived
     256-byte table XOR phase (functions 0x1805553A0 / 0x180555590).
  5. Repack into stock IL2CPP v31 header order so standard Il2CppDumper can parse it.

Constants belong to the build recorded in docs/07. Re-verify offsets on any new build.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import struct
import subprocess
import tempfile
import time
from pathlib import Path

EXPECTED_GA_SHA256 = "f770c1a11c21ff212f3867f70cb53a0e5d193c1e4a30ac84b4f3dcc4e69ab60a"
EXPECTED_XXTEA_SHA256 = "00ec8b8deaee6a0a9761def44bd361fb964444d80a9e9e324aa70a076c87a193"
EXPECTED_FIXED_SHA256 = "e4507dd97f3dce11d8b941f62046ac2b3f380b519cb6ea56af6c0c9b75a14158"
RESOURCE_ID_METADATA = 130

VA_CHACHA_KEY = 0x18B07B9F0
VA_NAME_XOR_TABLE = 0x18B07BA20
VA_LIT_XOR_TABLE = 0x18B07BB20

CHACHA_CONSTS = [
    (-1943564068) & 0xFFFFFFFF,
    (-224430489) & 0xFFFFFFFF,
    408857201,
    714305991,
]
XXTEA_KEY_WORDS = (0x46463845, 0, 0, 0)  # b"E8FF" + 12 NUL bytes, little-endian
XXTEA_DELTA = 0x9E3779B9
MASK32 = 0xFFFFFFFF


def sha256(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def extract_resource_by_id(pe_path: Path, resource_id: int) -> bytes:
    import pefile

    pe = pefile.PE(str(pe_path), fast_load=True)
    pe.parse_data_directories(
        directories=[pefile.DIRECTORY_ENTRY["IMAGE_DIRECTORY_ENTRY_RESOURCE"]]
    )
    for type_entry in pe.DIRECTORY_ENTRY_RESOURCE.entries:
        if not hasattr(type_entry, "directory"):
            continue
        for name_entry in type_entry.directory.entries:
            if name_entry.id != resource_id or not hasattr(name_entry, "directory"):
                continue
            for lang_entry in name_entry.directory.entries:
                rva = lang_entry.data.struct.OffsetToData
                size = lang_entry.data.struct.Size
                data = pe.get_data(rva, size)
                if len(data) == size:
                    return data
    raise RuntimeError(f"PE resource id {resource_id} not found in {pe_path}")


def read_va_bytes(pe_path: Path, va: int, size: int) -> bytes:
    import pefile

    pe = pefile.PE(str(pe_path), fast_load=True)
    return pe.get_data(va - pe.OPTIONAL_HEADER.ImageBase, size)


def compile_xxtea_helper() -> Path | None:
    """Compile tools/xxtea_decrypt.cpp into build/tools/ if MSVC is present."""
    root = Path(__file__).resolve().parent.parent
    src = root / "tools" / "xxtea_decrypt.cpp"
    out_dir = root / "build" / "tools"
    out_dir.mkdir(parents=True, exist_ok=True)
    exe = out_dir / "xxtea_decrypt.exe"
    if exe.exists() and exe.stat().st_mtime >= src.stat().st_mtime:
        return exe
    vcvars = Path(r"C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat")
    if not vcvars.exists():
        return None
    obj = out_dir / "xxtea_decrypt.obj"
    cmd = f'call "{vcvars}" >nul && cl /nologo /O2 /std:c++17 /EHsc "{src}" /Fo"{obj}" /Fe"{exe}"'
    proc = subprocess.run(cmd, shell=True, capture_output=True, text=True, timeout=120)
    if proc.returncode != 0 or not exe.exists():
        import sys
        print("xxtea helper compile failed:", proc.returncode, proc.stdout[-1000:], proc.stderr[-1000:], file=sys.stderr)
        return None
    return exe


def xxtea_decrypt_pure_python(raw: bytes) -> bytes:
    """Pure-Python reference fallback (slow on ~71MB input, kept for cross-checking)."""
    n = (len(raw) + 3) // 4
    v = [0] * n
    for i, byte in enumerate(raw):
        v[i >> 2] |= byte << ((i & 3) * 8)
    key = XXTEA_KEY_WORDS
    total = (-1253254570 - XXTEA_DELTA * (0x34 // n)) & MASK32
    rounds = 0
    while total != 0:
        e = (total >> 2) & 3
        y = v[0]
        for p in range(n - 1, 0, -1):
            z = v[p - 1]
            mx = (
                (((z >> 5) ^ ((y << 2) & MASK32)) + ((y >> 3) ^ ((z << 4) & MASK32)) & MASK32)
                ^ ((total ^ y) + (key[(p & 3) ^ e] ^ z)) & MASK32
            ) & MASK32
            v[p] = (v[p] - mx) & MASK32
            y = v[p]
        z = v[n - 1]
        mx = (
            (((z >> 5) ^ ((y << 2) & MASK32)) + ((y >> 3) ^ ((z << 4) & MASK32)) & MASK32)
            ^ ((total ^ y) + (key[0] ^ z)) & MASK32
        ) & MASK32
        v[0] = (v[0] - mx) & MASK32
        total = (total + XXTEA_DELTA) & MASK32
        rounds += 1
        if rounds > 64:
            raise RuntimeError("XXTEA round count exceeded bound")
    out_len = v[n - 1]
    if not (4 * n - 7 <= out_len <= 4 * n - 4):
        raise RuntimeError(f"XXTEA length word invalid: {out_len}")
    out = bytearray(out_len)
    for i in range(out_len):
        out[i] = (v[i >> 2] >> ((i & 3) * 8)) & 0xFF
    return bytes(out)


def xxtea_decrypt_blob(raw: bytes, force_python: bool = False) -> bytes:
    key_hex = b"".join(k.to_bytes(4, "little") for k in XXTEA_KEY_WORDS).hex()
    helper = None if force_python else compile_xxtea_helper()
    if helper is not None:
        with tempfile.TemporaryDirectory(prefix="jcc-xxtea-") as td:
            inp = Path(td) / "in.bin"
            outp = Path(td) / "out.bin"
            inp.write_bytes(raw)
            proc = subprocess.run(
                [str(helper), str(inp), str(outp), key_hex],
                capture_output=True,
                text=True,
                timeout=60,
            )
            if proc.returncode != 0:
                raise RuntimeError(f"xxtea_decrypt helper failed ({proc.returncode}): {proc.stderr}")
            return outp.read_bytes()
    return xxtea_decrypt_pure_python(raw)


def rotl32(x: int, n: int) -> int:
    return ((x << n) | (x >> (32 - n))) & MASK32


def quarter_round(x: list[int], a: int, b: int, c: int, d: int) -> None:
    x[a] = (x[a] + x[b]) & MASK32
    x[d] = rotl32(x[d] ^ x[a], 16)
    x[c] = (x[c] + x[d]) & MASK32
    x[b] = rotl32(x[b] ^ x[c], 12)
    x[a] = (x[a] + x[b]) & MASK32
    x[d] = rotl32(x[d] ^ x[a], 8)
    x[c] = (x[c] + x[d]) & MASK32
    x[b] = rotl32(x[b] ^ x[c], 7)


def chacha20_block_words(state16: list[int]) -> bytes:
    x = list(state16)
    for _ in range(10):
        quarter_round(x, 0, 4, 8, 12)
        quarter_round(x, 1, 5, 9, 13)
        quarter_round(x, 2, 6, 10, 14)
        quarter_round(x, 3, 7, 11, 15)
        quarter_round(x, 0, 5, 10, 15)
        quarter_round(x, 1, 6, 11, 12)
        quarter_round(x, 2, 7, 8, 13)
        quarter_round(x, 3, 4, 9, 14)
    return b"".join(struct.pack("<I", (x[i] + state16[i]) & MASK32) for i in range(16))


def decrypt_and_repack(
    unpacked: bytes, key32: bytes, name_tab: bytes, lit_tab: bytes
) -> tuple[bytes, dict]:
    b = bytearray(unpacked)
    if len(b) < 0x100:
        raise RuntimeError("unpacked metadata smaller than v31 header")
    magic, version = struct.unpack_from("<II", b, 0)
    if magic != 0xFAB11BAF or version != 31:
        raise RuntimeError(f"unexpected outer header magic={magic:#x} version={version}")

    kw = list(struct.unpack("<8I", key32))
    stream = chacha20_block_words(CHACHA_CONSTS + kw + [0, 0, kw[0], kw[1]])
    b[8:40] = bytes(x ^ y for x, y in zip(bytes(b[8:40]), stream[:32]))
    (
        string_off,
        string_size,
        events_off,
        events_size,
        lit_data_off,
        lit_tab_size,
        lit_data_size,
        lit_tab_off,
    ) = struct.unpack("<8I", b[8:40])

    for label, off, size in (
        ("string", string_off, string_size),
        ("events", events_off, events_size),
        ("stringLiteralData", lit_data_off, lit_data_size),
        ("stringLiteral", lit_tab_off, lit_tab_size),
    ):
        if off < 0x100 or size < 0 or off + size > len(b):
            raise RuntimeError(f"{label} range invalid: off={off:#x} size={size:#x}")

    # 1. Metadata identifier/string pool (lazy in-place routine 0x1805553A0).
    pool_start = string_off
    pool_end = string_off + string_size
    pos = pool_start
    str_count = 0
    ttab = name_tab
    while pos < pool_end:
        rel = pos - pool_start
        prod = (((string_off + rel) & MASK32) * (string_size & MASK32)) & MASK32
        k = (((prod % 0x11D53) & 0xF) << 4) & 0xFF
        while True:
            if pos >= pool_end:
                raise RuntimeError("name string ran past pool end")
            v = b[pos] ^ ttab[k]
            b[pos] = v
            k = (k + 1) & 0xFF
            pos += 1
            if v == 0:
                break
        str_count += 1

    # 2. String literals (routine 0x180555590). Literal table entries are (length, dataIndex).
    lit_count = lit_tab_size // 8
    for i in range(lit_count):
        length, data_index = struct.unpack_from("<II", b, lit_tab_off + i * 8)
        if lit_data_off + data_index + length > len(b):
            raise RuntimeError(f"string literal {i} out of bounds")
        phase = ((i & 0xFF) + (((length & 0xFF) * (data_index & 0xFF)) & 0xFF)) & 0xF
        k = (phase << 4) & 0xFF
        off = lit_data_off + data_index
        for j in range(length):
            b[off + j] ^= lit_tab[k]
            k = (k + 1) & 0xFF

    # 3. Repack sections into stock v31 order. Internal references are pool-relative
    # indices (string byte offset in string pool, index into stringLiteral array),
    # so moving whole sections and updating header offsets preserves all references.
    orig_pair4_off = struct.unpack_from("<I", unpacked, 8 + 4 * 8)[0]
    pair31_limit = len(unpacked)
    last_off, last_size = struct.unpack_from("<II", unpacked, 8 + 30 * 8)
    if last_off + last_size != pair31_limit:
        raise RuntimeError(f"last table does not end at EOF: {last_off + last_size:#x} vs {pair31_limit:#x}")
    tail_bytes = bytes(b[orig_pair4_off:pair31_limit])

    sections = [
        (bytes(b[lit_tab_off : lit_tab_off + lit_tab_size])),
        (bytes(b[lit_data_off : lit_data_off + lit_data_size])),
        (bytes(b[string_off : string_off + string_size])),
        (bytes(b[events_off : events_off + events_size])),
    ]
    section_sizes = [len(s) for s in sections]

    out = bytearray(0x100)
    struct.pack_into("<II", out, 0, 0xFAB11BAF, 31)
    offsets = []
    cur = 0x100
    for blob in sections:
        while cur % 8:
            out.append(0)
            cur += 1
        offsets.append(cur)
        out.extend(blob)
        cur += len(blob)
    while cur % 8:
        out.append(0)
        cur += 1
    tail_new_off = cur
    out.extend(tail_bytes)
    cur += len(tail_bytes)

    new_pairs = list(zip(offsets, section_sizes))
    for i in range(4, 31):
        oo, ss = struct.unpack_from("<II", unpacked, 8 + i * 8)
        new_pairs.append((tail_new_off + (oo - orig_pair4_off), ss))
    for i, (no, ss) in enumerate(new_pairs):
        struct.pack_into("<II", out, 8 + i * 8, no, ss)

    meta = {
        "stringCount": str_count,
        "stringPoolSize": string_size,
        "stringLiteralCount": lit_count,
        "stringLiteralDataSize": lit_data_size,
        "eventsSize": events_size,
        "repackedSize": len(out),
    }
    return bytes(out), meta


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--game-assembly", type=Path, required=True)
    ap.add_argument("--out", type=Path, required=True, help="output standard global-metadata.dat")
    ap.add_argument("--raw-out", type=Path, help="optional path for outer XXTEA-decrypted blob")
    ap.add_argument("--manifest", type=Path, help="optional JSON manifest path")
    ap.add_argument("--force-build", action="store_true", help="allow a different GameAssembly SHA-256")
    ap.add_argument("--python-xxtea", action="store_true", help="use slow pure-Python XXTEA fallback instead of C++ helper")
    args = ap.parse_args()

    t0 = time.time()
    ga_hash = sha256(args.game_assembly.read_bytes())
    if ga_hash != EXPECTED_GA_SHA256 and not args.force_build:
        raise SystemExit(
            f"GameAssembly.dll SHA-256 {ga_hash} != expected {EXPECTED_GA_SHA256}; "
            "re-verify constants or pass --force-build"
        )

    raw_res = extract_resource_by_id(args.game_assembly, RESOURCE_ID_METADATA)
    unpacked = xxtea_decrypt_blob(raw_res, force_python=args.python_xxtea)
    if args.raw_out:
        args.raw_out.parent.mkdir(parents=True, exist_ok=True)
        args.raw_out.write_bytes(unpacked)

    key32 = read_va_bytes(args.game_assembly, VA_CHACHA_KEY, 32)
    name_tab = read_va_bytes(args.game_assembly, VA_NAME_XOR_TABLE, 256)
    lit_tab = read_va_bytes(args.game_assembly, VA_LIT_XOR_TABLE, 256)
    fixed, meta = decrypt_and_repack(unpacked, key32, name_tab, lit_tab)

    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_bytes(fixed)
    manifest = {
        "method": "GameAssembly PE resource 130 -> XXTEA(E8FF) -> ChaCha header -> table-XOR strings/literals -> v31 repack",
        "gameAssemblySha256": ga_hash,
        "resourceId": RESOURCE_ID_METADATA,
        "encryptedResourceSize": len(raw_res),
        "xxteaSha256": sha256(unpacked),
        "fixedMetadataSha256": sha256(fixed),
        "fixedMetadataSize": len(fixed),
        "elapsedSeconds": round(time.time() - t0, 2),
        "verifiedBaselineHashesMatch": (
            sha256(unpacked) == EXPECTED_XXTEA_SHA256 and sha256(fixed) == EXPECTED_FIXED_SHA256
        ),
        **meta,
    }
    if args.manifest:
        args.manifest.parent.mkdir(parents=True, exist_ok=True)
        args.manifest.write_text(json.dumps(manifest, indent=2, ensure_ascii=False), encoding="utf-8")
    print(json.dumps(manifest, indent=2, ensure_ascii=False))
    if sha256(fixed) != EXPECTED_FIXED_SHA256 and not args.force_build:
        raise SystemExit("fixed metadata SHA-256 mismatch on verified baseline")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

"""Standalone compiler for GTA 6 Ukrainian Localization (`LOCDB v2`).

Zero external dependencies — uses Python 3 standard library only.

Binary format (`LOCDB` v2, little-endian):
  Header (32 bytes):
    0x00: 4B  magic          = b"LOCD"
    0x04: u32 version        = 2
    0x08: u32 global_count   = G
    0x0C: u32 override_count = O
    0x10: u32 flags          = 0
    0x14: 12B lang_code      = UTF-8 NUL-padded language code (e.g. "uk_UA")
  Global index (G * 8 bytes):
    u32 key_hash
    u32 str_offset   (byte offset inside UTF-8 string pool)
  Table-scoped override index (O * 16 bytes):
    u64 table_fingerprint
    u32 key_hash
    u32 str_offset
  String pool:
    Deduplicated NUL-terminated UTF-8 strings
"""

from __future__ import annotations

import argparse
import json
import struct
import sys
from collections import defaultdict
from dataclasses import dataclass
from pathlib import Path

LOCDB_MAGIC = b"LOCD"
LOCDB_VERSION = 2
LOCDB_HEADER_FMT = "<4sIIII12s"
LOCDB_HEADER_SIZE = 32


@dataclass(frozen=True)
class LocdbData:
    """Decoded contents of a `LOCDB` v2 binary database."""

    lang_code: str
    globals_map: dict[int, str]
    overrides: dict[tuple[int, int], str]


def encode_locdb_v2(
    globals_map: dict[int, str],
    overrides: dict[tuple[int, int], str] | None = None,
    lang_code: str = "uk_UA",
) -> bytes:
    """Serialize global and table-scoped translations into a `LOCDB` v2 binary blob."""
    overrides = overrides or {}
    lang_bytes = lang_code.encode("utf-8")[:11]
    lang_padded = lang_bytes.ljust(12, b"\x00")

    pool_buf = bytearray()
    str_to_offset: dict[str, int] = {}

    def intern_string(text: str, label: str) -> int:
        existing = str_to_offset.get(text)
        if existing is not None:
            return existing
        encoded = text.encode("utf-8")
        if b"\x00" in encoded:
            raise ValueError(f"NUL byte in translation for {label}")
        off = len(pool_buf)
        pool_buf.extend(encoded)
        pool_buf.append(0)
        str_to_offset[text] = off
        return off

    global_items = sorted(globals_map.items(), key=lambda kv: kv[0])
    global_buf = bytearray()
    for key_hash, text in global_items:
        if not (0 <= key_hash <= 0xFFFFFFFF):
            raise ValueError(f"key_hash out of uint32 range: {key_hash:#x}")
        soff = intern_string(text, f"hash {key_hash:#010x}")
        global_buf.extend(struct.pack("<II", key_hash, soff))

    override_items = sorted(overrides.items(), key=lambda kv: (kv[0][0], kv[0][1]))
    override_buf = bytearray()
    for (table_fp, key_hash), text in override_items:
        if not (0 <= table_fp <= 0xFFFFFFFFFFFFFFFF):
            raise ValueError(f"table_fingerprint out of uint64 range: {table_fp:#x}")
        if not (0 <= key_hash <= 0xFFFFFFFF):
            raise ValueError(f"key_hash out of uint32 range: {key_hash:#x}")
        soff = intern_string(text, f"override ({table_fp:#018x}, {key_hash:#010x})")
        override_buf.extend(struct.pack("<QII", table_fp, key_hash, soff))

    header = struct.pack(
        LOCDB_HEADER_FMT,
        LOCDB_MAGIC,
        LOCDB_VERSION,
        len(global_items),
        len(override_items),
        0,
        lang_padded,
    )
    return header + bytes(global_buf) + bytes(override_buf) + bytes(pool_buf)


def decode_locdb_v2(data: bytes) -> LocdbData:
    """Deserialize a `LOCDB` v2 binary blob back into `LocdbData`."""
    if len(data) < LOCDB_HEADER_SIZE or data[:4] != LOCDB_MAGIC:
        raise ValueError("Invalid LOCDB magic or truncated header")

    _magic, version, global_count, override_count, _flags, lang_raw = struct.unpack_from(
        LOCDB_HEADER_FMT, data, 0
    )
    if version != LOCDB_VERSION:
        raise ValueError(f"Unsupported LOCDB version: {version}")

    globals_end = LOCDB_HEADER_SIZE + global_count * 8
    overrides_end = globals_end + override_count * 16
    if overrides_end > len(data):
        raise ValueError("Truncated LOCDB index tables")

    pool = data[overrides_end:]

    def read_pool_str(soff: int) -> str:
        if soff >= len(pool):
            raise ValueError(f"String offset {soff} out of bounds (pool size {len(pool)})")
        end = pool.find(b"\x00", soff)
        if end == -1:
            raise ValueError(f"Unterminated string in LOCDB at offset {soff}")
        return pool[soff:end].decode("utf-8")

    globals_map: dict[int, str] = {}
    for i in range(global_count):
        kh, soff = struct.unpack_from("<II", data, LOCDB_HEADER_SIZE + i * 8)
        globals_map[kh] = read_pool_str(soff)

    overrides: dict[tuple[int, int], str] = {}
    for i in range(override_count):
        tfp, kh, soff = struct.unpack_from("<QII", data, globals_end + i * 16)
        overrides[(tfp, kh)] = read_pool_str(soff)

    lang_code = lang_raw.split(b"\x00", 1)[0].decode("utf-8", errors="replace")
    return LocdbData(lang_code=lang_code, globals_map=globals_map, overrides=overrides)


def split_globals_and_overrides(
    records: list[tuple[int | None, int, str]],
) -> tuple[dict[int, str], dict[tuple[int, int], str]]:
    """Split `(table_fingerprint, key_hash, text)` rows into global map + collision overrides."""
    by_hash: dict[int, list[tuple[int | None, str]]] = defaultdict(list)
    for tfp, kh, text in records:
        if text:
            by_hash[kh].append((tfp, text))

    globals_map: dict[int, str] = {}
    overrides: dict[tuple[int, int], str] = {}

    for kh, occurrences in by_hash.items():
        distinct_texts = {t for _, t in occurrences}
        globals_map[kh] = occurrences[-1][1]
        if len(distinct_texts) > 1:
            for tfp, text in occurrences:
                if tfp is not None:
                    overrides[(tfp, kh)] = text

    return globals_map, overrides


def collect_json_records(
    translations_dir: Path,
    target_field: str = "uk",
) -> tuple[list[tuple[int | None, int, str]], int]:
    """Collect `(table_fingerprint, key_hash, text)` recursively from JSON files."""
    if not translations_dir.is_dir():
        raise FileNotFoundError(f"Translations directory not found: {translations_dir}")

    rows: list[tuple[int | None, int, str]] = []
    file_count = 0

    for fp in sorted(translations_dir.rglob("*.json")):
        try:
            doc = json.loads(fp.read_text(encoding="utf-8"))
        except Exception as exc:
            raise ValueError(f"Failed to parse JSON file {fp}: {exc}") from exc

        entries = doc.get("entries")
        if not isinstance(entries, list):
            continue

        file_count += 1
        tfp_hex = doc.get("table_fingerprint")
        table_fp: int | None = None
        if tfp_hex:
            try:
                table_fp = int(str(tfp_hex), 16)
            except ValueError as exc:
                raise ValueError(f"Invalid table_fingerprint {tfp_hex!r} in {fp}") from exc

        for idx, item in enumerate(entries):
            if not isinstance(item, dict):
                continue
            h_hex = item.get("hash")
            if not h_hex:
                continue
            text = str(item.get(target_field) or item.get("target") or "")
            if not text:
                continue
            if "\x00" in text:
                raise ValueError(f"NUL byte detected in {fp} entry #{idx} (hash={h_hex})")
            try:
                key_hash = int(str(h_hex), 16)
            except ValueError as exc:
                raise ValueError(f"Invalid hash {h_hex!r} in {fp} entry #{idx}") from exc
            rows.append((table_fp, key_hash, text))

    return rows, file_count


def build_locdb_file(
    translations_dir: Path,
    output_path: Path,
    lang_code: str = "uk_UA",
    target_field: str = "uk",
    allow_empty: bool = False,
) -> tuple[int, int, int, int]:
    """Compile JSON translations into `<lang>.locdb`. Returns `(files, globals, overrides, bytes)`."""
    rows, file_count = collect_json_records(translations_dir, target_field=target_field)
    if not rows and not allow_empty:
        raise RuntimeError(
            f"No translated entries found in {translations_dir}. "
            "Add JSON files to translations/ or pass --allow-empty."
        )

    globals_map, overrides = split_globals_and_overrides(rows)
    blob = encode_locdb_v2(globals_map, overrides, lang_code=lang_code)

    decoded = decode_locdb_v2(blob)
    if len(decoded.globals_map) != len(globals_map) or len(decoded.overrides) != len(overrides):
        raise RuntimeError("LOCDB v2 round-trip verification failed")

    output_path.parent.mkdir(parents=True, exist_ok=True)
    output_path.write_bytes(blob)
    return file_count, len(globals_map), len(overrides), len(blob)


def main() -> None:
    repo_root = Path(__file__).resolve().parent
    parser = argparse.ArgumentParser(
        description="Compile GTA 6 Ukrainian localization JSON files into LOCDB v2 binary."
    )
    parser.add_argument(
        "--translations-dir",
        type=Path,
        default=repo_root / "translations",
        help="Directory containing translation JSON files (default: ./translations).",
    )
    parser.add_argument(
        "--lang",
        default="uk_UA",
        help="Target language code stored in LOCDB header (default: uk_UA).",
    )
    parser.add_argument(
        "--field",
        default="uk",
        help="JSON field containing target translation (default: uk).",
    )
    parser.add_argument(
        "--output",
        type=Path,
        default=None,
        help="Output .locdb path (default: ./release/<lang>.locdb).",
    )
    parser.add_argument(
        "--allow-empty",
        action="store_true",
        help="Allow building an empty .locdb when no translation JSON files exist yet.",
    )
    args = parser.parse_args()

    out_path = args.output or (repo_root / "release" / f"{args.lang}.locdb")
    try:
        file_cnt, g_cnt, o_cnt, size = build_locdb_file(
            args.translations_dir,
            out_path,
            lang_code=args.lang,
            target_field=args.field,
            allow_empty=args.allow_empty,
        )
    except Exception as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        sys.exit(1)

    print(
        f"Built {out_path} ({args.lang}): "
        f"{file_cnt} JSON file(s), {g_cnt:,} globals, {o_cnt:,} overrides ({size:,} bytes), verified."
    )


if __name__ == "__main__":
    main()

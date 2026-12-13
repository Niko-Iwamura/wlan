#!/usr/bin/env python3
"""Regenerate src/oui_table.h from the IEEE Registration Authority registries.

Downloads MA-L, MA-M, MA-S and legacy IAB assignments. CID is intentionally
excluded: a CID is not an allocation for generating EUI-48/MAC addresses.

Usage:
    python3 scripts/update_oui.py
    python3 scripts/update_oui.py --check
"""
from __future__ import annotations

import argparse
import csv
import io
import sys
import urllib.request
import unicodedata
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
OUTPUT = ROOT / "src" / "oui_table.h"
HEADER = ["Registry", "Assignment", "Organization Name", "Organization Address"]
REGISTRIES = (
    ("MA-L", "https://standards-oui.ieee.org/oui/oui.csv", 6, 30_000, "OUI_MAL_MAP"),
    ("MA-M", "https://standards-oui.ieee.org/oui28/mam.csv", 7, 4_000, "OUI_MAM_MAP"),
    ("MA-S", "https://standards-oui.ieee.org/oui36/oui36.csv", 9, 4_000, "OUI_MAS_MAP"),
    ("IAB", "https://standards-oui.ieee.org/iab/iab.csv", 9, 1_000, "OUI_IAB_MAP"),
)


def fetch(url: str) -> bytes:
    request = urllib.request.Request(url, headers={"User-Agent": "wlan-oui-table-updater/1.0"})
    with urllib.request.urlopen(request, timeout=120) as response:
        if response.status != 200:
            raise RuntimeError(f"{url}: HTTP {response.status}")
        return response.read()


def load_registry(label: str, url: str, prefix_len: int, minimum: int):
    raw = fetch(url).decode("utf-8-sig")
    reader = csv.DictReader(io.StringIO(raw))
    if reader.fieldnames != HEADER:
        raise ValueError(f"{label}: unexpected CSV header {reader.fieldnames!r}")
    rows = []
    seen = set()
    duplicates = 0
    for line, row in enumerate(reader, start=2):
        prefix = row["Assignment"].strip().upper()
        vendor = "".join(ch for ch in row["Organization Name"].strip()\n                         if unicodedata.category(ch) != "Cf")
        if row["Registry"] != label or len(prefix) != prefix_len:
            raise ValueError(f"{label}:{line}: invalid registry or prefix length")
        try:
            int(prefix, 16)
        except ValueError as exc:
            raise ValueError(f"{label}:{line}: invalid hexadecimal prefix {prefix!r}") from exc
        if not vendor:
            raise ValueError(f"{label}:{line}: empty registrant")
        if prefix in seen:
            duplicates += 1
            continue  # Preserve the first IEEE row for duplicate MA-L assignments.
        seen.add(prefix)
        rows.append((prefix, vendor))
    if len(rows) < minimum:
        raise ValueError(f"{label}: only {len(rows)} unique rows; expected at least {minimum}")
    rows.sort(key=lambda item: item[0])
    print(f"{label}: {len(rows)} unique assignments ({duplicates} duplicate rows skipped)",
          file=sys.stderr)
    return rows


def c_string(value: str) -> str:
    return '"' + (value.replace("\\", "\\\\").replace('"', '\\"')
                  .replace("\n", "\\n").replace("\r", "\\r")
                  .replace("\t", "\\t")) + '"'


def generate() -> str:
    loaded = []
    for label, url, prefix_len, minimum, array_name in REGISTRIES:
        loaded.append((array_name, load_registry(label, url, prefix_len, minimum)))
    output = (
        "/* Generated from IEEE Registration Authority MA-L, MA-M, MA-S and IAB CSV registries.\n"
        " * Sources: standards-oui.ieee.org/{oui/oui.csv,oui28/mam.csv,oui36/oui36.csv,iab/iab.csv}\n"
        " * Regenerate with: python3 scripts/update_oui.py\n"
        " * Duplicate assignments are kept by first occurrence in IEEE file order.\n"
        " */\n"
        "typedef struct { const gchar *prefix; const gchar *vendor; } OuiEntry;\n\n"
    )
    for array_name, rows in loaded:
        output += f"static const OuiEntry {array_name}[] = {{\n"
        for prefix, vendor in rows:
            output += f"    {{ {c_string(prefix)}, {c_string(vendor)} }},\n"
        output += "    { NULL, NULL }\n};\n\n"
    output += (
        "#define OUI_MAL_COUNT (G_N_ELEMENTS(OUI_MAL_MAP) - 1)\n"
        "#define OUI_MAM_COUNT (G_N_ELEMENTS(OUI_MAM_MAP) - 1)\n"
        "#define OUI_MAS_COUNT (G_N_ELEMENTS(OUI_MAS_MAP) - 1)\n"
        "#define OUI_IAB_COUNT (G_N_ELEMENTS(OUI_IAB_MAP) - 1)\n"
    )
    return output


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--check", action="store_true",
                        help="fail if the checked-in header differs from the current IEEE data")
    args = parser.parse_args()
    generated = generate()
    if args.check:
        if not OUTPUT.exists() or OUTPUT.read_text(encoding="utf-8") != generated:
            print(f"{OUTPUT} is stale; run python3 scripts/update_oui.py", file=sys.stderr)
            return 1
        print(f"{OUTPUT} is current", file=sys.stderr)
        return 0
    OUTPUT.write_text(generated, encoding="utf-8")
    print(f"Wrote {OUTPUT} ({len(generated):,} characters)", file=sys.stderr)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

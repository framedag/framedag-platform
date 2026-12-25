#!/usr/bin/env python3
# Copyright (C) <2026> FrameDAG
# SPDX-License-Identifier: Apache-2.0
"""Check a CycloneDX SBOM against FrameDAG's license policy.

Usage:
    license_policy.py sbom.cdx.json [sbom2.cdx.json ...] [--strict]

Policy:
  * Deny: GPL / AGPL / SSPL / BUSL / Commons-Clause / non-free / non-commercial
    (including CC-BY-NC) and similar copyleft or restricted licenses.
  * Review: LGPL / MPL / EPL / CDDL / EUPL (allowed only with the documented
    dynamic-linking and notice obligations; reported as warnings).
  * Allow: permissive licenses (Apache-2.0, MIT, BSD, ISC, BSL-1.0, Zlib,
    HPND, CC-BY-*, 0BSD, BlueOak, public domain).
  * Missing/unknown licenses are warnings by default and failures with
    --strict.
"""

from __future__ import annotations

import argparse
import json
import re
import sys
from dataclasses import dataclass

ALLOW = "ALLOW"
REVIEW = "REVIEW"
UNKNOWN = "UNKNOWN"
DENY = "DENY"
_RANK = {ALLOW: 0, REVIEW: 1, UNKNOWN: 2, DENY: 3}

PERMISSIVE_PREFIXES = (
    "Apache",
    "MIT",
    "BSD",
    "ISC",
    "0BSD",
    "BSL",
    "Boost",
    "Zlib",
    "HPND",
    "PSF",
    "Python",
    "PostgreSQL",
    "X11",
    "CC0",
    "Unlicense",
    "WTFPL",
    "BlueOak",
    "Unicode",
    "OpenSSL",
    "SSLeay",
    "Libpng",
    "NCSA",
    "JSON",
    "CC-BY",
)

REVIEW_PREFIXES = ("LGPL", "MPL", "EPL", "CDDL", "CPAL", "OSL", "EUPL", "Artistic")

DENY_PATTERNS = (
    r"\bAGPL",  # AGPL-*
    r"(?<!L)\bGPL",  # GPL-* but not LGPL-*
    r"\bSSPL",
    r"\bBUSL",
    r"Commons-Clause",
    r"Elastic-?License",
    r"NonCommercial",
    r"CC-BY-NC",
    r"-NC-",
    r"UNLICENSED",
    r"Proprietary",
)


@dataclass
class Result:
    status: str
    reason: str = ""


def classify_atom(atom: str) -> Result:
    text = atom.strip().strip("()")
    if not text:
        return Result(UNKNOWN, "empty license")
    # `X WITH Y` is treated as X; exceptions are reviewed separately.
    with_part = ""
    if " WITH " in text.upper():
        idx = text.upper().find(" WITH ")
        with_part = text[idx + 6 :].strip()
        text = text[:idx].strip()
    upper = text.upper()
    for pat in DENY_PATTERNS:
        if re.search(pat, text, flags=re.IGNORECASE):
            return Result(DENY, f"disallowed license '{atom}'")
    if upper.startswith("LICENSEREF-"):
        return Result(UNKNOWN, f"custom license reference '{atom}'")
    for prefix in REVIEW_PREFIXES:
        if upper.startswith(prefix.upper()):
            return Result(REVIEW, f"review license '{atom}'" + (f" WITH {with_part}" if with_part else ""))
    for prefix in PERMISSIVE_PREFIXES:
        if upper.startswith(prefix.upper()):
            return Result(ALLOW, text)
    if upper in {"PUBLIC DOMAIN", "PD", "CC0-1.0"}:
        return Result(ALLOW, text)
    return Result(UNKNOWN, f"unknown license '{atom}'")


def _split_top_level(expr: str, op: str) -> list[str]:
    parts = re.split(rf"\s+{op}\s+", expr, flags=re.IGNORECASE)
    return [p.strip().strip("()") for p in parts if p.strip()]


def evaluate_expression(expr: str) -> Result:
    expr = " ".join(expr.split())
    or_parts = _split_top_level(expr, "OR")
    if len(or_parts) > 1:
        results = [evaluate_expression(p) for p in or_parts]
        best = min(results, key=lambda r: _RANK[r.status])
        return best
    and_parts = _split_top_level(expr, "AND")
    if len(and_parts) > 1:
        results = [evaluate_expression(p) for p in and_parts]
        worst = max(results, key=lambda r: _RANK[r.status])
        details = ", ".join(r.reason for r in results if r.reason)
        return Result(worst.status, details)
    return classify_atom(expr)


def component_license_strings(comp: dict) -> list[str]:
    out: list[str] = []
    for item in comp.get("licenses") or []:
        if not isinstance(item, dict):
            continue
        if "expression" in item and item["expression"]:
            out.append(str(item["expression"]))
        lic = item.get("license")
        if isinstance(lic, dict):
            out.append(str(lic.get("id") or lic.get("name") or ""))
    if not out:
        lic = comp.get("license")
        if isinstance(lic, str) and lic:
            out.append(lic)
        elif isinstance(lic, list):
            out.extend(str(x) for x in lic if x)
    return [x for x in out if x]


def evaluate_component(comp: dict) -> Result:
    lics = component_license_strings(comp)
    if not lics:
        return Result(UNKNOWN, "no license metadata")
    results = [evaluate_expression(lic) for lic in lics]
    # Multiple listed licenses are alternatives unless they are all required;
    # treat the best result as representative but keep a deny if no
    # alternative is acceptable.
    best = min(results, key=lambda r: _RANK[r.status])
    return best


def check_file(path: str) -> tuple[list[tuple[str, str, Result]], dict[str, int]]:
    data = json.load(open(path, "r", encoding="utf-8"))
    comps = data.get("components") if isinstance(data, dict) else data
    if not isinstance(comps, list):
        raise SystemExit(f"{path}: not a CycloneDX SBOM (missing components list)")
    findings: list[tuple[str, str, Result]] = []
    counts = {ALLOW: 0, REVIEW: 0, UNKNOWN: 0, DENY: 0}
    for comp in comps:
        if not isinstance(comp, dict):
            continue
        name = str(comp.get("name") or "<unnamed>")
        version = str(comp.get("version") or "")
        res = evaluate_component(comp)
        counts[res.status] += 1
        if res.status != ALLOW:
            findings.append((name, version, res))
    return findings, counts


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("sboms", nargs="+", help="CycloneDX JSON SBOM file(s)")
    ap.add_argument("--strict", action="store_true", help="fail on unknown/missing licenses too")
    args = ap.parse_args()

    total = {ALLOW: 0, REVIEW: 0, UNKNOWN: 0, DENY: 0}
    all_findings: list[tuple[str, str, str, Result]] = []
    for path in args.sboms:
        findings, counts = check_file(path)
        for k in total:
            total[k] += counts[k]
        for name, ver, res in findings:
            all_findings.append((path, name, ver, res))

    print("License policy summary:")
    for key in (ALLOW, REVIEW, UNKNOWN, DENY):
        print(f"  {key:<8} {total[key]}")
    for path, name, ver, res in all_findings:
        tag = "DENY" if res.status == DENY else ("REVIEW" if res.status == REVIEW else "UNKNOWN")
        print(f"[{tag}] {name}{('@' + ver) if ver else ''}: {res.reason} ({path})")

    failed = total[DENY] > 0 or (args.strict and (total[UNKNOWN] > 0))
    if failed:
        print("License policy check FAILED")
        return 1
    print("License policy check passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())

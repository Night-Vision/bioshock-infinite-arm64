#!/usr/bin/env python3
"""Apply, check, or restore the Apple Silicon OpenGL performance preset for XEngine.ini.

Operates ONLY on the user's local Aspyr config file
(~/Documents/Aspyr/BioShock Infinite/XGame/Config/XEngine.ini).
Never touches Steam GameData. Creates a one-time XEngine.ini.bak before editing.
"""
from __future__ import annotations

import argparse
import os
import shutil
import sys
from pathlib import Path

DEFAULT_INI = Path.home() / "Documents" / "Aspyr" / "BioShock Infinite" / "XGame" / "Config" / "XEngine.ini"

# Verified OpenGL-over-Metal tuning preset (keeps native resolution & Ultra TextureDetailLevel=4).
# Cuts >16.67 ms GPU spikes ~3x (6.2% -> 2.2%) and <35 FPS dips (8.2% -> 4.9%).
PERF_SYSTEM_SETTINGS: dict[str, str] = {
    "HDAOHighQuality": "False",
    "UseHalfResAmbientShadows": "True",
    "AmbientOcclusionLevel": "1",
    "LODDistanceBiasLevel": "2",
    "MassiveLODDistanceBias": "0.500000",
    "StaticMeshLODDistanceBias": "0.500000",
    "SkeletalMeshLODDistanceBias": "0.500000",
    "ParticleSystemLODDistanceBias": "0.500000",
    "CullDistanceBias": "1.000000",
    "DynamicShadowsLevel": "1",
    "MaxPerObjectShadowResolution": "1024",
    "UnbuiltNumWholeSceneDynamicShadowCascades": "2",
    "ShadowFilterQualityBias": "0",
    "UseHighQualityLightShaftRendering": "False",
    "UseHighQualityBloom": "False",
    "MaxAnisotropy": "8",
    "TextureFilteringLevel": "2",
}


def _norm_val(val: str) -> str:
    s = val.strip()
    if s.lower() in ("true", "false"):
        return s.lower()
    try:
        return f"{float(s):.6f}"
    except ValueError:
        return s


def check_ini(ini_path: Path) -> tuple[bool, list[tuple[str, str, str]]]:
    """Return (exists, diffs) where diffs are (key, current, target) mismatches."""
    if not ini_path.is_file():
        return False, []
    text = ini_path.read_bytes().decode("utf-8", errors="replace")
    current: dict[str, str] = {}
    in_sys = False
    for line in text.splitlines():
        s = line.strip()
        if s.startswith("[") and s.endswith("]"):
            in_sys = (s == "[SystemSettings]")
            continue
        if in_sys and "=" in s and not s.startswith(";"):
            k, v = s.split("=", 1)
            if k in PERF_SYSTEM_SETTINGS:
                current[k] = v.strip()
    diffs: list[tuple[str, str, str]] = []
    for k, target in PERF_SYSTEM_SETTINGS.items():
        cur = current.get(k, "<missing>")
        if cur == "<missing>" or _norm_val(cur) != _norm_val(target):
            diffs.append((k, cur, target))
    return True, diffs


def apply_ini(ini_path: Path, quiet: bool = False) -> int:
    if not ini_path.is_file():
        if not quiet:
            print(f"  perf-config: skipped ({ini_path} not created yet; run the game once, then re-run scripts/apply_perf_config.py)")
        return 0

    raw = ini_path.read_bytes()
    eol = "\r\n" if b"\r\n" in raw else "\n"
    text = raw.decode("utf-8", errors="replace")
    lines = text.splitlines(keepends=True)

    in_sys = False
    found_sys = False
    seen: set[str] = set()
    changed = 0
    new_lines: list[str] = []

    for line in lines:
        s = line.strip()
        if s.startswith("[") and s.endswith("]"):
            if in_sys:
                for k, target in PERF_SYSTEM_SETTINGS.items():
                    if k not in seen:
                        new_lines.append(f"{k}={target}{eol}")
                        seen.add(k)
                        changed += 1
            in_sys = (s == "[SystemSettings]")
            if in_sys:
                found_sys = True
            new_lines.append(line)
            continue
        if in_sys and "=" in s and not s.startswith(";"):
            k, v = s.split("=", 1)
            if k in PERF_SYSTEM_SETTINGS:
                target = PERF_SYSTEM_SETTINGS[k]
                seen.add(k)
                if _norm_val(v) != _norm_val(target):
                    new_lines.append(f"{k}={target}{eol}")
                    changed += 1
                else:
                    new_lines.append(line)
                continue
        new_lines.append(line)

    if in_sys:
        for k, target in PERF_SYSTEM_SETTINGS.items():
            if k not in seen:
                new_lines.append(f"{k}={target}{eol}")
                seen.add(k)
                changed += 1

    if not found_sys:
        if not quiet:
            print(f"  perf-config: skipped ([SystemSettings] section not found in {ini_path})")
        return 0

    if changed == 0:
        if not quiet:
            print(f"  perf-config: already applied ({ini_path})")
        return 0

    bak = ini_path.with_suffix(".ini.bak")
    if not bak.exists():
        shutil.copy2(ini_path, bak)
    ini_path.write_bytes("".join(new_lines).encode("utf-8"))
    if not quiet:
        print(f"  perf-config: applied {changed} OpenGL perf settings to {ini_path} (backup: {bak})")
    return 0


def restore_ini(ini_path: Path, quiet: bool = False) -> int:
    bak = ini_path.with_suffix(".ini.bak")
    if not bak.is_file():
        print(f"ERROR: backup not found: {bak}", file=sys.stderr)
        return 1
    shutil.copy2(bak, ini_path)
    if not quiet:
        print(f"  perf-config: restored {ini_path} from {bak}")
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description="Manage Apple Silicon OpenGL perf preset in XEngine.ini")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--apply", action="store_true", help="Apply preset (default; creates one-time .bak)")
    mode.add_argument("--check", action="store_true", help="Check whether preset is active (read-only)")
    mode.add_argument("--restore", action="store_true", help="Restore XEngine.ini from XEngine.ini.bak")
    parser.add_argument("--ini", type=Path, default=DEFAULT_INI, help="Path to XEngine.ini")
    parser.add_argument("--quiet", action="store_true", help="Suppress status output")
    args = parser.parse_args()

    if args.restore:
        return restore_ini(args.ini, quiet=args.quiet)
    if args.check:
        exists, diffs = check_ini(args.ini)
        if not exists:
            if not args.quiet:
                print(f"  perf-config: XEngine.ini not present yet ({args.ini})")
            return 0
        if not diffs:
            if not args.quiet:
                print(f"  perf-config: active ({len(PERF_SYSTEM_SETTINGS)}/{len(PERF_SYSTEM_SETTINGS)} settings matched)")
            return 0
        if not args.quiet:
            print(f"  perf-config: not active ({len(diffs)}/{len(PERF_SYSTEM_SETTINGS)} settings differ; run scripts/apply_perf_config.py --apply)")
        return 1
    return apply_ini(args.ini, quiet=args.quiet)


if __name__ == "__main__":
    raise SystemExit(main())

#!/usr/bin/env python3
"""Contract test for ISteamApps slot 6 (BIsDlcInstalled), bs_game_data_root(),
ISteamFriends slot 0 (GetPersonaName), and ISteamRemoteStorage slot 5 (SetSyncPlatforms)."""
import os
import pathlib
import re
import subprocess
import sys
import tempfile

REPO = pathlib.Path(__file__).resolve().parent.parent
TB = (REPO / "src/recomp/thunk_bridge.c").read_text()
SHARD411_PATH = REPO / "src/recomp/x86_shards/x86_shard_411.c"
SHARD409_PATH = REPO / "src/recomp/x86_shards/x86_shard_409.c"


def extract_c_function(src: str, signature_prefix: str) -> str:
    idx = src.find(signature_prefix)
    assert idx != -1, f"missing function: {signature_prefix}"
    brace = src.find("{", idx)
    depth = 0
    for pos in range(brace, len(src)):
        if src[pos] == "{":
            depth += 1
        elif src[pos] == "}":
            depth -= 1
            if depth == 0:
                return src[idx : pos + 1]
    raise AssertionError(f"unclosed function: {signature_prefix}")


def test_static_wiring():
    checks = [
        ("slot 6 dispatch in ISteamApps",
         "if (slot == 6) ret_eax = bs_steam_dlc_installed(a1);", TB),
        ("named AppID constants for DLCA/DLCB/DLCC",
         "BS_APPID_DLC_DLCB = 214931u", TB),
        ("ISteamFriends slot 0 dispatch",
         "if (s_rstorage_on && iface == 2 && slot == 0)", TB),
        ("ISteamFriends persona helper",
         "bs_steam_persona_name_vma()", TB),
        ("ISteamRemoteStorage slot 5 SetSyncPlatforms",
         "case 5: ret = have ? 1 : 0; break;", TB),
    ]
    if SHARD411_PATH.exists() and SHARD409_PATH.exists():
        shard411 = SHARD411_PATH.read_text()
        shard409 = SHARD409_PATH.read_text()
        checks.extend([
            ("guest IsDLCInstalled calls ISteamApps vtable +0x18 (slot 6)",
             "x86_call(cpu, MEM32((uint32_t)(cpu->eax + 0x00000018u)));", shard411),
            ("guest AppID map has 0x34792/0x34793/0x34794",
             "0x34793u", shard411),
            ("guest Init calls ISteamFriends slot 0 into [this+0x11c]",
             "cpu->eax = (uint32_t)((uint32_t)(cpu->esi + 0x0000011cu));", shard409),
        ])
    for label, needle, hay in checks:
        assert needle in hay, f"FAIL: {label} (missing: {needle})"


def test_compiled_gamedata_root_and_dlc_probe():
    m = re.search(r"enum\s*\{\s*BS_APPID_DLC_DLCA[\s\S]*?\};", TB)
    assert m, "missing BS_APPID_DLC enum"
    fn_root = extract_c_function(TB, "static const char* bs_game_data_root(void) {")
    fn_dlc = extract_c_function(TB, "static uint32_t bs_steam_dlc_installed(uint32_t app_id) {")

    harness = f"""
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static const char* bs_game_data_root(void);
{m.group(0)}
{fn_dlc}
{fn_root}

int main(int argc, char** argv) {{
    if (argc < 2) return 2;
    if (chdir(argv[1]) != 0) return 3;
    const char* r = bs_game_data_root();
    printf("ROOT=%s\\n", r);
    printf("DLCA=%u DLCB=%u DLCC=%u BONUS=%u\\n",
           bs_steam_dlc_installed(BS_APPID_DLC_DLCA),
           bs_steam_dlc_installed(BS_APPID_DLC_DLCB),
           bs_steam_dlc_installed(BS_APPID_DLC_DLCC),
           bs_steam_dlc_installed(BS_APPID_DLC_BONUS_FIRST));
    return 0;
}}
"""
    with tempfile.TemporaryDirectory() as td:
        base = pathlib.Path(td).resolve()
        gd = base / "BioShock3.app" / "Contents" / "GameData"
        win32 = gd / "Binaries" / "Win32"
        win32.mkdir(parents=True)
        (gd / "DLC" / "DLCB").mkdir(parents=True)
        (gd / "DLC" / "DLCC").mkdir(parents=True)

        c_path = base / "harness.c"
        bin_path = base / "harness"
        c_path.write_text(harness)
        subprocess.run(["cc", "-Wall", "-Werror", str(c_path), "-o", str(bin_path)], check=True)

        # Case 1: cwd is GameData/Binaries/Win32 (after guest chdir); must trim to GameData
        env = {k: v for k, v in os.environ.items() if k not in ("BS_DLC", "BS_DLC_ALL", "BS_GAMEDATA_DIR")}
        out = subprocess.check_output([str(bin_path), str(win32)], env=env, text=True)
        assert f"ROOT={gd}" in out, out
        assert "DLCA=0 DLCB=1 DLCC=1 BONUS=0" in out, out

        # Case 2: BS_DLC=0 disables all DLC reporting
        env_off = dict(env, BS_DLC="0")
        out_off = subprocess.check_output([str(bin_path), str(win32)], env=env_off, text=True)
        assert "DLCA=0 DLCB=0 DLCC=0 BONUS=0" in out_off, out_off


def test_compiled_relative_dir_alias_rejection():
    fn_root = extract_c_function(TB, "static const char* bs_game_data_root(void) {")
    fn_chk = extract_c_function(TB, "static const char* bs_accept_alias_checked(")
    fn_acc = extract_c_function(TB, "static const char* bs_accept_alias(")
    fn_ov = extract_c_function(TB, "static const char* bs_override_lookup(")
    fn_sf = extract_c_function(TB, "static const char* bs_pkg_sf_alias(")
    fn_upk = extract_c_function(TB, "static const char* bs_pkg_upk_alias(")
    fn_home = extract_c_function(TB, "static const char* bs_aspyr_home_remap(")
    fn_res = extract_c_function(TB, "static const char* bs_resolve_shipped_path(")

    harness = f"""
#include <dirent.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

{fn_root}
{fn_chk}
{fn_acc}
{fn_ov}
{fn_sf}
{fn_upk}
{fn_home}
{fn_res}

int main(int argc, char** argv) {{
    if (argc < 2) return 2;
    if (chdir(argv[1]) != 0) return 3;
    char s1[1280], s2[1280], s3[1280];
    const char* r1 = bs_resolve_shipped_path("Engine", s1, sizeof(s1));
    const char* r2 = bs_resolve_shipped_path("XGame/CookedPCConsole_FR/Engine.xxx", s2, sizeof(s2));
    const char* r3 = bs_resolve_shipped_path("Engine/Config", s3, sizeof(s3));
    printf("R1=%s\\nR2=%s\\nR3=%s\\n", r1, r2, r3);
    return 0;
}}
"""
    with tempfile.TemporaryDirectory() as td:
        base = pathlib.Path(td).resolve()
        gd = base / "BioShock3.app" / "Contents" / "GameData"
        win32 = gd / "Binaries" / "Win32"
        win32.mkdir(parents=True)
        (gd / "Engine" / "Config").mkdir(parents=True)
        (gd / "Engine" / "Config" / "BaseEngine.ini").write_text("[Engine]\n")
        (gd / "XGame" / "CookedPCConsole_FR").mkdir(parents=True)
        (gd / "XGame" / "CookedPCConsole_FR" / "Engine.xxx").write_bytes(b"pkg")

        c_path = base / "harness_fs.c"
        bin_path = base / "harness_fs"
        c_path.write_text(harness)
        subprocess.run(["cc", "-Wall", "-Werror", str(c_path), "-o", str(bin_path)], check=True)

        env = {k: v for k, v in os.environ.items() if k not in ("BS_ASSET_OVERRIDE", "BS_ASPYR_HOME", "BS_PKG_REMAP")}
        out = subprocess.check_output([str(bin_path), str(win32)], env=env, text=True)
        assert "R1=Engine\n" in out, out
        assert f"R2={gd}/XGame/CookedPCConsole_FR/Engine.xxx\n" in out, out
        assert f"R3={gd}/Engine/Config\n" in out, out


if __name__ == "__main__":
    test_static_wiring()
    test_compiled_gamedata_root_and_dlc_probe()
    test_compiled_relative_dir_alias_rejection()
    print("PASS steam_dlc_contract")

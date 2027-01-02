#!/usr/bin/env python3
"""Contract tests for bs_rewrite_save_root() in src/recomp/thunk_bridge.c.

Standalone runner: python3 tests/test_save_root_rewrite.py (no pytest here).
The C function is extracted from the real source and compiled into a tiny
harness so the tests exercise the shipped implementation, not a Python copy.
"""
import pathlib
import re
import subprocess
import tempfile

ROOT = pathlib.Path(__file__).resolve().parent.parent
SOURCE = ROOT / "src" / "recomp" / "thunk_bridge.c"


def extract_function(name):
    text = SOURCE.read_text()
    pattern = re.compile(r"(?:static\s+)?[A-Za-z_][A-Za-z0-9_ \*]*?\b" + re.escape(name)
                          + r"\s*\([^;{]*?\)\s*\{")
    match = pattern.search(text)
    if not match:
        raise AssertionError("function not found: " + name)
    brace = text.index("{", match.end() - 1)
    depth = 0
    for index in range(brace, len(text)):
        if text[index] == "{":
            depth += 1
        elif text[index] == "}":
            depth -= 1
            if depth == 0:
                return text[match.start():index + 1]
    raise AssertionError("unterminated function: " + name)


HEADER = "\n".join(["#include <stdio.h>", "#include <stdlib.h>",
                      "#include <string.h>", "#include <sys/stat.h>",
                      "#include <pthread.h>"])

ENV_SETUP = "\n".join([
    "    if (argc < 3) return 2;",
    "    if (argc < 10 || strcmp(argv[9], \"no_env\") != 0) {",
    "        if (argv[1][0]) setenv(\"BS_SAVE_ROOT\", argv[1], 1);",
    "        if (argc > 3 && argv[3][0]) setenv(\"BS_SAVE_MODE\", argv[3], 1);",
    "        if (argc > 4 && argv[4][0]) setenv(\"BS_STEAM_STAGE\", argv[4], 1);",
    "        if (argc > 5 && argv[5][0]) setenv(\"HOME\", argv[5], 1);",
    "        if (argc > 6 && argv[6][0]) setenv(\"BS_STEAM_ROOT\", argv[6], 1);",
    "        if (argc > 7 && argv[7][0]) setenv(\"BS_STEAM_ACCOUNT\", argv[7], 1);",
    "        if (argc > 8 && argv[8][0]) setenv(\"BS_SAVE_ALLOW_OVERWRITE\", argv[8], 1);",
    "        if (argc > 10 && argv[10][0]) setenv(\"BS_STEAM_APPID\", argv[10], 1);",
    "    }",
])


def compile_and_run(helpers, main, args):
    harness = HEADER + "\n\nstatic pthread_mutex_t g_saveroot_mu = PTHREAD_MUTEX_INITIALIZER;\n\n" + "\n\n".join(helpers) + "\n" + main + "\n"
    with tempfile.TemporaryDirectory() as temporary_directory:
        source = pathlib.Path(temporary_directory) / "harness.c"
        binary = pathlib.Path(temporary_directory) / "harness"
        source.write_text(harness)
        compiled = subprocess.run(
            ["clang", "-std=gnu11", "-O0", "-pthread", "-o", str(binary), str(source)],
            capture_output=True, text=True, timeout=60)
        assert compiled.returncode == 0, compiled.stderr
        result = subprocess.run([str(binary)] + args, capture_output=True, text=True, timeout=20)
        assert result.returncode == 0, result.stderr
        return result.stdout.strip(), result.stderr


def run_rewrite_full(save_root=None, path=None, mode=None, stage=None, home=None,
                     steam_root=None, steam_account=None, allow_overwrite=None,
                     steam_appid=None, no_env=False):
    helpers = [extract_function(name) for name in (
               "bs_lexical_normalize", "bs_map_state", "bs_map_rule",
               "bs_steam_staging_mode", "bs_steam_real_mode", "bs_steam_any_mode",
               "bs_steam_account", "bs_steam_root", "bs_steam_path_under",
               "bs_steam_remote_base", "bs_steam_under_client_tree",
               "bs_rewrite_save_root")]
    main = "\n".join([
        "int main(int argc, char** argv) {",
        ENV_SETUP,
        "    char out[4096] = {0};",
        "    int rewritten = bs_rewrite_save_root(argv[2], out, sizeof(out));",
        "    const char* rule = bs_map_rule();",
        "    if (rule && strcmp(rule, \"refused\") == 0) printf(\"REFUSED %s\\n\", argv[2]);",
        "    else if (rewritten) printf(\"REWRITTEN %s\\n\", out);",
        "    else printf(\"UNTOUCHED %s\\n\", argv[2]);",
        "    return 0;",
        "}",
    ])
    args = [save_root or "", path or "", mode or "", stage or "", home or "",
            steam_root or "", steam_account or "", allow_overwrite or "",
            "no_env" if no_env else "", steam_appid or ""]
    return compile_and_run(helpers, main, args)


def run_rewrite(*args, **kwargs):
    return run_rewrite_full(*args, **kwargs)[0]


def run_write_guard(path, mode="steam", steam_root=None, steam_account=None,
                    stage=None, save_root=None, allow_overwrite=None):
    helpers = [extract_function(name) for name in (
               "bs_lexical_normalize", "bs_map_state", "bs_map_rule",
               "bs_steam_staging_mode", "bs_steam_real_mode", "bs_steam_any_mode",
               "bs_steam_account", "bs_steam_root", "bs_steam_remote_base",
               "bs_steam_path_under", "bs_saveroot_log_once", "bs_steam_write_guard")]
    main = "\n".join([
        "int main(int argc, char** argv) {",
        ENV_SETUP,
        "    printf(\"%s\\n\", bs_steam_write_guard(argv[2]) ? \"REFUSED\" : \"ALLOWED\");",
        "    return 0;",
        "}",
    ])
    args = [save_root or "", path, mode or "", stage or "", "",
            steam_root or "", steam_account or "", allow_overwrite or "", "", ""]
    return compile_and_run(helpers, main, args)


PROFILE = "/Users/u/Documents/Aspyr/BioShock Infinite/"
SAVE_PATH = PROFILE + "Binaries/Win32/../../XGame/SaveData/Slot1/save.sav"
REAL_ROOT = str(ROOT / "build" / "verify_steam_root")
REAL_ACCOUNT = "79592962"
REAL_BASE = REAL_ROOT + "/userdata/79592962/8870/remote"


def real_rewrite(path, **overrides):
    options = dict(mode="steam", home="/tmp/steamhome", steam_root=REAL_ROOT,
                   steam_account=REAL_ACCOUNT)
    options.update(overrides)
    return run_rewrite(None, path, **options)


# ── Existing 7 cases (stage coverage must keep passing) ─────────────────────


def test_aspyr_prefix_is_rewritten():
    output = run_rewrite("/tmp/x",
                         "/Users/u/Documents/Aspyr/BioShock Infinite/Binaries/Win32/"
                         "../../XGame/SaveData/")
    assert output == "REWRITTEN /tmp/x/XGame/SaveData", output


def test_shipped_path_untouched():
    output = run_rewrite("/tmp/x", "GameData/XGame/Config/XEngine.ini")
    assert output == "UNTOUCHED GameData/XGame/Config/XEngine.ini", output


def test_steam_savedata_rule():
    output = run_rewrite(
        "/tmp/x", SAVE_PATH, mode="steam", stage="/tmp/steamstage", home="/tmp/steamhome")
    assert output == "REWRITTEN /tmp/steamstage/savedata/Slot1/save.sav", output


def test_steam_profile_rule():
    output = run_rewrite(
        "/tmp/x", PROFILE + "Binaries/Win32/../../XGame/profile.bin",
        mode="steam", stage="/tmp/steamstage", home="/tmp/steamhome")
    assert output == "REWRITTEN /tmp/steamstage/profile.bin", output


def test_steam_refuses_client_files():
    steam = "/tmp/steamhome/Library/Application Support/Steam"
    for path in (steam + "/userdata/79592962/8870/remotecache.vdf",
                  steam + "/config/config.vdf"):
        output = run_rewrite("/tmp/x", path, mode="steam",
                             stage="/tmp/steamstage", home="/tmp/steamhome")
        assert output == "REFUSED " + path, output


def test_steam_appid_is_8870():
    path = ("/tmp/steamhome/Library/Application Support/Steam/userdata/"
             "79592962/319630/remote/profile.bin")
    output = run_rewrite("/tmp/x", path, mode="steam",
                          stage="/tmp/steamstage", home="/tmp/steamhome")
    assert output == "REFUSED " + path, output


def test_steam_managed_tree_refused():
    path = ("/tmp/steamhome/Library/Application Support/Steam/userdata/"
             "79592962/8870/remote/profile.bin")
    output = run_rewrite("/tmp/x", path, mode="steam",
                          stage="/tmp/steamstage", home="/tmp/steamhome")
    assert output == "REFUSED " + path, output

# ── Real Steam-client mapping ──────────────────────────────────────────────


def test_real_steam_savedata_file():
    output = real_rewrite(SAVE_PATH)
    assert output == "REWRITTEN " + REAL_BASE + "/savedata/Slot1/save.sav", output


def test_real_steam_savedata_directory_is_lowercase():
    output = real_rewrite(PROFILE + "XGame/SaveData")
    assert output == "REWRITTEN " + REAL_BASE + "/savedata", output


def test_real_steam_profile_file_is_remotefile():
    output = real_rewrite(PROFILE + "XGame/profile.bin")
    assert output == "REWRITTEN " + REAL_BASE + "/profile.bin", output


def test_real_steam_config_path_untouched():
    path = PROFILE + "XGame/Config/XUserOptions.ini"
    assert real_rewrite(path) == "UNTOUCHED " + path
    engine_path = PROFILE + "Engine/Config/UE3Engine.ini"
    assert real_rewrite(engine_path) == "UNTOUCHED " + engine_path


def test_real_steam_refuses_client_files_and_other_appids():
    paths = (REAL_ROOT + "/userdata/79592962/8870/remotecache.vdf",
             REAL_ROOT + "/config/config.vdf",
             REAL_ROOT + "/librarycache/shaders",
             REAL_ROOT + "/userdata/79592962/319630/remote/profile.bin",
             REAL_ROOT + "/userdata/12345678/8870/remote/profile.bin",
             "/tmp/steamhome/Library/Application Support/Steam/userdata/"
             "79592962/8870/remote/profile.bin")
    for path in paths:
        assert real_rewrite(path) == "REFUSED " + path, path


def test_real_steam_requires_explicit_digit_account():
    for account in (None, "", "../x", "795a2962", "79592962/../../etc"):
        output = real_rewrite(SAVE_PATH, steam_account=account)
        assert output == "REFUSED " + SAVE_PATH, (account, output)


def test_real_steam_ignores_steam_appid_env():
    output = real_rewrite(SAVE_PATH, steam_appid="319630")
    assert output == "REWRITTEN " + REAL_BASE + "/savedata/Slot1/save.sav", output


def test_real_steam_traversal_cannot_escape_remote():
    config_escape = PROFILE + "XGame/SaveData/../../Config/XUserOptions.ini"
    assert real_rewrite(config_escape) == "UNTOUCHED " + config_escape
    profile_escape = PROFILE + "XGame/SaveData/../../../profile.bin"
    assert real_rewrite(profile_escape) == "UNTOUCHED " + profile_escape
    client_escape = REAL_ROOT + "/userdata/79592962/8870/remote/../../319630/remote/x"
    assert real_rewrite(client_escape) == "REFUSED " + client_escape


def test_default_no_env_is_byte_identical():
    output, stderr = run_rewrite_full(path=SAVE_PATH, no_env=True)
    assert output == "UNTOUCHED " + SAVE_PATH, output
    assert stderr == "", stderr


def test_explicit_workspace_and_local_modes():
    expected = "REWRITTEN /tmp/wsroot/XGame/SaveData/Slot1/save.sav"
    for mode in ("workspace", "local"):
        assert run_rewrite("/tmp/wsroot", SAVE_PATH, mode=mode) == expected


def test_steam_with_stage_still_stages_and_steam_stage_alias():
    staged = real_rewrite(SAVE_PATH, stage="/tmp/steamstage")
    assert staged == "REWRITTEN /tmp/steamstage/savedata/Slot1/save.sav", staged
    alias = run_rewrite(None, SAVE_PATH, mode="steam-stage", home="/tmp/steamhome",
                        steam_root=REAL_ROOT, steam_account=REAL_ACCOUNT)
    assert alias == ("REWRITTEN /tmp/steamhome/Documents/bioshock-infinite-arm64/"
                     "build/steam_stage/savedata/Slot1/save.sav"), alias

# ── Write guard (real Steam mode only) ─────────────────────────────────────


def test_write_guard_blocks_existing_unless_opted_in():
    with tempfile.TemporaryDirectory() as temporary_directory:
        remote = pathlib.Path(temporary_directory) / "userdata" / REAL_ACCOUNT / "8870" / "remote"
        (remote / "savedata").mkdir(parents=True)
        existing = remote / "savedata" / "Slot1.sav"
        existing.write_bytes(b"old")
        output, stderr = run_write_guard(str(existing), steam_root=temporary_directory,
                                          steam_account=REAL_ACCOUNT)
        assert output == "REFUSED", output
        assert "[steammap] REFUSED=overwrite " + str(existing) in stderr, stderr
        output, _ = run_write_guard(str(existing), steam_root=temporary_directory,
                                     steam_account=REAL_ACCOUNT, allow_overwrite="1")
        assert output == "ALLOWED", output
        output, _ = run_write_guard(str(remote / "savedata" / "new.sav"),
                                     steam_root=temporary_directory,
                                     steam_account=REAL_ACCOUNT)
        assert output == "ALLOWED", output


def test_write_guard_ignores_stage_workspace_and_invalid_account():
    with tempfile.TemporaryDirectory() as temporary_directory:
        existing = pathlib.Path(temporary_directory) / "existing.sav"
        existing.write_bytes(b"old")
        cases = (
            dict(mode="steam", stage=str(pathlib.Path(temporary_directory) / "stage")),
            dict(mode="workspace", save_root=str(pathlib.Path(temporary_directory) / "ws")),
            dict(steam_account="../x"),
        )
        for options in cases:
            options_with_defaults = dict(steam_root=temporary_directory,
                                         steam_account=REAL_ACCOUNT)
            options_with_defaults.update(options)
            output, _ = run_write_guard(str(existing), **options_with_defaults)
            assert output == "ALLOWED", (options, output)


if __name__ == "__main__":
    failures = []
    for name, case in sorted(globals().items()):
        if not name.startswith("test_") or not callable(case):
            continue
        try:
            case()
            print("PASS", name)
        except Exception as exc:  # noqa: BLE001 - standalone runner reports all cases
            failures.append(name)
            print("FAIL", name, repr(exc))
    raise SystemExit(1 if failures else 0)
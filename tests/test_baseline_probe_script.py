#!/usr/bin/env python3
"""Contract of tools/run_baseline_probe.sh - the harness for the documented config."""
import os, pathlib, subprocess, tempfile

SCRIPT = pathlib.Path("tools/run_baseline_probe.sh")

# arm -> the two variables the runner must actually see (None = must be unset)
ENV_MODES = {
    "documented":  ("1", "1"),
    "no-tolerant": (None, "1"),
    "no-probe":    ("1", None),
}

# The line the real runner prints from its own default (x86_trap.c:388); it is
# what build/p4_gfxlife.log:6 recorded. The stubs reproduce it, and the harness
# must refuse a run whose line differs.
GUEST_CMDLINE = "[runner] guest cmdline: BioShock3 -forcePretendUserHasDX10Card"
WRONG_GUEST_CMDLINE = "[runner] guest cmdline: BioShock3"

# Stands in for build/x86_trap_runner: reports the env it was given, the cwd it
# was started in and the cmdline it composed, then exits with a watchdog code.
# No GameData, no wait.
STUB_RUNNER = """#!/bin/sh
printf 'stub-env BS_CONFIG_TOLERANT=%s BS_GFX_PROBE=%s BS_GUEST_ARGV=%s X86_ALARM=%s BS_FRAME_DUMP=%s\\n' \
  "${BS_CONFIG_TOLERANT-<unset>}" "${BS_GFX_PROBE-<unset>}" "${BS_GUEST_ARGV-<unset>}" "${X86_ALARM-<unset>}" "${BS_FRAME_DUMP-<unset>}"
printf 'stub-cwd %s\\n' "$(pwd)"
printf '%s\\n' "@GUEST_CMDLINE@"
exit 142
""".replace("@GUEST_CMDLINE@", GUEST_CMDLINE)

# Same, but the cmdline it reports is not the baseline one: the harness must fail.
WRONG_CMDLINE_RUNNER = """#!/bin/sh
printf '%s\\n' "@GUEST_CMDLINE@"
exit 0
""".replace("@GUEST_CMDLINE@", WRONG_GUEST_CMDLINE)

# Writes past the harness's 16,000,000-byte cap *itself* and unbounded (no `| head`),
# so when the harness's head closes the pipe this process dies of SIGPIPE and the
# status the harness must record is 141 - the case a nested `| head` would hide.
SELF_FLOOD_RUNNER = """#!/bin/sh
printf '%s\\n' "@GUEST_CMDLINE@"
printf 'stub-self-flood begin\\n'
exec yes 'self flood filler line'
""".replace("@GUEST_CMDLINE@", GUEST_CMDLINE)


def write_stub(directory, name, text):
    path = pathlib.Path(directory) / name
    path.write_text(text)
    path.chmod(0o755)
    return path


def make_gamedata(directory):
    gamedata = pathlib.Path(directory) / "BioShock3.app" / "Contents" / "GameData"
    gamedata.mkdir(parents=True)
    return gamedata


def line_starting_with(text, prefix):
    for line in text.splitlines():
        if line.startswith(prefix):
            return line
    return ""


def main():
    assert SCRIPT.is_file(), "tools/run_baseline_probe.sh missing"
    assert os.access(SCRIPT, os.X_OK), "harness is not executable"

    with tempfile.TemporaryDirectory() as td:
        r = subprocess.run([str(SCRIPT), f"{td}/x.log", "bogus"], capture_output=True, text=True)
        assert r.returncode == 1, f"unknown env-mode must exit 1, got {r.returncode}"
        assert "unknown env-mode" in r.stderr, r.stderr

        env = dict(os.environ, BS_BASELINE_RUNNER=f"{td}/absent")
        r = subprocess.run([str(SCRIPT), f"{td}/x.log", "documented"], capture_output=True, text=True, env=env)
        assert r.returncode == 1, f"missing runner must exit 1, got {r.returncode}"
        assert "runner not found" in r.stderr, r.stderr

    # Success path: exit 0 once the log exists, and the log carries the three
    # facts the harness must state itself (runner env, cwd, mode) plus EXIT=.
    with tempfile.TemporaryDirectory() as td:
        gamedata = make_gamedata(td)
        stub = write_stub(td, "stub_runner", STUB_RUNNER)
        for mode, (tolerant, probe) in ENV_MODES.items():
            log = pathlib.Path(td) / f"{mode}.log"
            env = dict(os.environ, BS_BASELINE_RUNNER=str(stub), BS_BASELINE_GAMEDATA=str(gamedata))
            env.pop("BS_CONFIG_TOLERANT", None)
            env.pop("BS_GFX_PROBE", None)
            r = subprocess.run([str(SCRIPT), str(log), mode], capture_output=True, text=True, env=env)
            assert r.returncode == 0, f"{mode}: expected exit 0, got {r.returncode}: {r.stderr}"
            assert r.stdout.strip().endswith(f"{mode}.log"), f"{mode}: stdout must echo the log path: {r.stdout!r}"
            text = log.read_text()
            stub_env = line_starting_with(text, "stub-env ")
            expected = "stub-env BS_CONFIG_TOLERANT=%s BS_GFX_PROBE=%s " % (tolerant or "<unset>", probe or "<unset>")
            assert stub_env.startswith(expected), f"{mode}: runner env wrong: {stub_env!r}"
            assert "BS_GUEST_ARGV=<unset>" in stub_env, \
                f"{mode}: the harness must not set BS_GUEST_ARGV (boolean knob): {stub_env!r}"
            assert "X86_ALARM=60" in stub_env, \
                f"{mode}: the watchdog must default to 60 s, not 30 (frames at 1200/2400): {stub_env!r}"
            # The echo proves the frame ticks reached the runner; the header line
            # alone would only prove the harness can printf.
            assert "BS_FRAME_DUMP=1200,2400" in stub_env, \
                f"{mode}: BS_FRAME_DUMP must reach the runner: {stub_env!r}"
            assert line_starting_with(text, "stub-cwd ").endswith("BioShock3.app/Contents/GameData"), \
                f"{mode}: runner cwd wrong: {line_starting_with(text, 'stub-cwd ')!r}"
            assert line_starting_with(text, "[runner] cwd -> ").endswith("Contents/GameData"), text
            assert line_starting_with(text, "[baseline-probe] env-mode -> ").endswith(mode), text
            assert line_starting_with(text, "[baseline-probe] alarm -> ") == \
                "[baseline-probe] alarm -> 60s", text
            assert line_starting_with(text, "[baseline-probe] frames -> ") == \
                "[baseline-probe] frames -> 1200,2400", text
            assert line_starting_with(text, "[baseline-probe] cap -> ") == \
                "[baseline-probe] cap -> head -c 16000000 bytes", text
            assert text.splitlines()[-1] == "EXIT=142", f"{mode}: EXIT line is {text.splitlines()[-1]!r}"

        # BS_BASELINE_ALARM moves the effective watchdog, in the header and in what
        # the runner receives - not just one of the two.
        override_log = pathlib.Path(td) / "alarm15.log"
        env = dict(os.environ, BS_BASELINE_RUNNER=str(stub), BS_BASELINE_GAMEDATA=str(gamedata),
                   BS_BASELINE_ALARM="15")
        r = subprocess.run([str(SCRIPT), str(override_log), "documented"], capture_output=True, text=True, env=env)
        assert r.returncode == 0, f"alarm override must still succeed: {r.stderr}"
        text = override_log.read_text()
        assert line_starting_with(text, "[baseline-probe] alarm -> ") == "[baseline-probe] alarm -> 15s", text
        assert "X86_ALARM=15" in line_starting_with(text, "stub-env "), text

        # Cap: a run that floods itself past the cap must stay bounded, say so in a
        # greppable way, and record the SIGPIPE status the cap caused - not 0, and
        # not head's. A relative out-log must land in the invoking cwd, not inside
        # GameData.
        flood = write_stub(td, "self_flood_runner", SELF_FLOOD_RUNNER)
        env = dict(os.environ, BS_BASELINE_RUNNER=str(flood), BS_BASELINE_GAMEDATA=str(gamedata))
        r = subprocess.run([str(SCRIPT.resolve()), "rel.log", "documented"], capture_output=True, text=True, cwd=td, env=env)
        assert r.returncode == 0, f"truncated run must still exit 0, got {r.returncode}: {r.stderr}"
        log = pathlib.Path(td) / "rel.log"
        assert log.is_file(), "relative out-log was not written next to the invoking cwd"
        assert 16000000 <= log.stat().st_size < 16010000, f"cap not applied: {log.stat().st_size} bytes"
        lines = log.read_text().splitlines()
        assert "[baseline-probe] TRUNCATED=1" in lines, "a truncated log must carry the greppable flag"
        assert any(line.startswith("[baseline-probe] WARNING ") and "16000000-byte cap" in line
                   for line in lines), f"a truncated log must warn and name the cap: {lines[-3:]}"
        assert lines[-1] == "EXIT=141", \
            f"the cap's SIGPIPE must be the recorded runner status, not head's: {lines[-1]!r}"

        # Guest cmdline: a log whose cmdline differs from the baseline must fail the
        # run and name both lines, instead of producing a silently different arm.
        wrong = write_stub(td, "wrong_cmdline_runner", WRONG_CMDLINE_RUNNER)
        env = dict(os.environ, BS_BASELINE_RUNNER=str(wrong), BS_BASELINE_GAMEDATA=str(gamedata))
        r = subprocess.run([str(SCRIPT), str(pathlib.Path(td) / "wrong.log"), "documented"],
                           capture_output=True, text=True, env=env)
        assert r.returncode == 1, f"a wrong guest cmdline must fail the run, got {r.returncode}: {r.stdout!r}"
        assert GUEST_CMDLINE in r.stderr, f"the failure must name the expected cmdline: {r.stderr!r}"
        assert WRONG_GUEST_CMDLINE in r.stderr, f"the failure must name the composed cmdline: {r.stderr!r}"
        assert r.stdout.strip() == "", f"a failed run must not echo a log path: {r.stdout!r}"

    print("test_baseline_probe_script: PASS")


if __name__ == "__main__":
    main()

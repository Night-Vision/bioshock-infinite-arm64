#!/usr/bin/env python3
"""The checker must never report 'absent' for a run that never reached the probe."""
import json, pathlib, subprocess, tempfile

CHECK = pathlib.Path("tools/check_baseline_probe.py")
CWD  = "[runner] cwd -> /x/BioShock3.app/Contents/GameData\n"
LIVE = "[gfqlife#GFxEngineTick#1] now_us=1 th=0x1 caller=0x00400000 a0=0 a1=0 a2=0 a3=0\n"

def check(text, td):
    log = pathlib.Path(td) / "l.log"
    log.write_text(text)
    r = subprocess.run(["python3", str(CHECK), str(log)], capture_output=True, text=True)
    return r.returncode, json.loads(r.stdout)

def main():
    assert CHECK.is_file(), "tools/check_baseline_probe.py missing"
    with tempfile.TemporaryDirectory() as td:
        rc, out = check(CWD + LIVE + "[gfqlife#MovieInit#1] x\n[gfqlife#MovieInit#2] x\n"
                        "[gfqlife#MovieStart#1] x\n[gfqlife#MovieStart#2] x\nEXIT=142\n", td)
        assert (rc, out["verdict"]) == (0, "reproduces"), (rc, out)
        assert out["counts"]["MovieInit"] == 2 and out["cwd_ok"] is True, out

        rc, out = check(CWD + "EXIT=139\n", td)
        assert (rc, out["verdict"]) == (2, "dead-run"), (rc, out)
        assert out["probe_live"] is False, out

        rc, out = check(CWD + LIVE + "EXIT=142\n", td)
        assert (rc, out["verdict"]) == (0, "absent"), (rc, out)
        assert out["counts"]["MovieInit"] == 0, out

        # A capped log outranks every other verdict: the sample is short, so it can
        # never be reported as "reproduces" or "absent".
        rc, out = check(CWD + LIVE + "[baseline-probe] TRUNCATED=1\nexit=141\n", td)
        assert (rc, out["verdict"]) == (3, "truncated"), (rc, out)
        assert out["truncated"] is True, out

        # n is a running total, so a re-printed n must not be counted twice: the
        # max per name is the count, and a half-reproduced lifecycle is not
        # "reproduces" (it stays a live but non-reproducing sample).
        rc, out = check(CWD + LIVE + "[gfqlife#MovieInit#1] x\n[gfqlife#MovieInit#1] x\n"
                        "[gfqlife#MovieStart#1] x\n[gfqlife#MovieStart#1] x\nEXIT=142\n", td)
        assert out["counts"]["MovieInit"] == 1 and out["counts"]["MovieStart"] == 1, out
        assert (rc, out["verdict"]) == (0, "partial"), (rc, out)

        # TRUNCATED outranks a complete reproduction too, and EXIT= is still read
        # (141 here is the cap's SIGPIPE, not a guest signal - the verdict says so).
        rc, out = check(CWD + LIVE + "[gfqlife#MovieInit#1] x\n[gfqlife#MovieInit#2] x\n"
                        "[gfqlife#MovieStart#1] x\n[gfqlife#MovieStart#2] x\n"
                        "[baseline-probe] TRUNCATED=1\nEXIT=141\n", td)
        assert (rc, out["verdict"]) == (3, "truncated"), (rc, out)
        assert out["counts"]["MovieInit"] == 2 and out["exit_code"] == 141, out

        # cwd_ok is its own fact: a log without the runner's cwd line is not
        # "cwd_ok" even when the probe ran.
        rc, out = check(LIVE + "EXIT=142\n", td)
        assert out["cwd_ok"] is False and (rc, out["verdict"]) == (0, "absent"), out

        # Exactly one JSON line on stdout, nothing on stderr: Task 3 parses it.
        log = pathlib.Path(td) / "one_line.log"
        log.write_text(CWD + LIVE + "EXIT=142\n")
        r = subprocess.run(["python3", str(CHECK), str(log)], capture_output=True, text=True)
        assert len(r.stdout.splitlines()) == 1, r.stdout
        assert r.stderr == "", r.stderr

        # A1: the harness writes TRUNCATED=1 *after* the run, so 141 alone must be
        # enough - here with a complete 2/2 body, which must not be a "reproduces".
        rc, out = check(CWD + LIVE + "[gfqlife#MovieInit#1] x\n[gfqlife#MovieInit#2] x\n"
                        "[gfqlife#MovieStart#1] x\n[gfqlife#MovieStart#2] x\nEXIT=141\n", td)
        assert (rc, out["verdict"]) == (3, "truncated"), (rc, out)
        assert out["truncated"] is True and out["exit_code"] == 141, out

        # A2: "partial" is the live-but-short lifecycle, in all three shapes.
        for init_n, start_n in ((1, 0), (1, 1), (2, 1)):
            text = CWD + LIVE
            text += "".join(f"[gfqlife#MovieInit#{n}] x\n" for n in range(1, init_n + 1))
            text += "".join(f"[gfqlife#MovieStart#{n}] x\n" for n in range(1, start_n + 1))
            rc, out = check(text + "EXIT=142\n", td)
            assert (rc, out["verdict"]) == (0, "partial"), (init_n, start_n, rc, out)
            assert (out["counts"]["MovieInit"], out["counts"]["MovieStart"]) == (init_n, start_n), out

        # A3: the probe names in this binary are FGFxEngineTick / UGFxInteractionTick /
        # ViewportTick / GFxClassRegister - ANY [gfqlife#...] line is liveness, and the
        # names actually present are counted (the plan's GFxEngineTick/GFxInteractionTick
        # do not exist in real output).
        real = CWD + \
            "[gfqlife#FGFxEngineTick#1] x\n[gfqlife#UGFxInteractionTick#1] x\n" \
            "[gfqlife#ViewportTick#1] x\n[gfqlife#GFxClassRegister#1] x\n" \
            "[gfqlife#MovieInit#1] x\n[gfqlife#MovieInit#2] x\n" \
            "[gfqlife#MovieStart#1] x\n[gfqlife#MovieStart#2] x\nEXIT=142\n"
        rc, out = check(real, td)
        assert out["probe_live"] is True, out
        assert (rc, out["verdict"]) == (0, "reproduces"), (rc, out)
        for name in ("FGFxEngineTick", "UGFxInteractionTick", "ViewportTick", "GFxClassRegister"):
            assert out["counts"][name] == 1, (name, out["counts"])
        rc, out = check(CWD + "[gfqlife#FGFxEngineTick#1] x\nEXIT=142\n", td)
        assert out["probe_live"] is True, out
        assert (rc, out["verdict"]) == (0, "absent"), (rc, out)

        # A4: anchors must be strict and tolerate CRLF - trailing junk is not a value.
        rc, out = check(CWD + LIVE + "EXIT=142junk\n", td)
        assert out["exit_code"] is None and out["truncated"] is False, out
        rc, out = check(CWD + LIVE + "EXIT=142\r\n", td)
        assert out["exit_code"] == 142 and (rc, out["verdict"]) == (0, "absent"), (rc, out)
        rc, out = check(CWD + LIVE + "[baseline-probe] TRUNCATED=1\r\nEXIT=141\r\n", td)
        assert (rc, out["verdict"]) == (3, "truncated"), (rc, out)
        rc, out = check(CWD + LIVE + "[baseline-probe] TRUNCATED=1junk\nEXIT=142\n", td)
        assert out["truncated"] is False and (rc, out["verdict"]) == (0, "absent"), (rc, out)
    print("test_check_baseline_probe: PASS")

if __name__ == "__main__":
    main()

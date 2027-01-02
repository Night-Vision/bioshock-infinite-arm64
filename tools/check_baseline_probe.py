#!/usr/bin/env python3
"""Classify one log written by tools/run_baseline_probe.sh.

    python3 tools/check_baseline_probe.py <log>

Prints exactly one JSON object (one line, nothing else on stdout) and exits:

    0  reproduces | absent | partial
    2  dead-run
    3  truncated

The reason this checker exists: a log with zero MovieInit lines is only a
negative if the run actually reached the probe. A run that died early
(SIGSEGV/SIGALRM) and a run cut by the harness's byte cap both print zero probe
lines, and both must be reported as such - never as "absent".

Precedence: truncated > dead-run > partial > reproduces/absent.
"truncated" wins because a capped log is a short sample: it can be neither a
positive nor a negative. It is detected by the harness's marker line OR by
EXIT=141, because the marker is written after the run and a harness killed
between the pipe and that write would otherwise look like a full-body log.

Input lines this reads (see the harness):
    [gfqlife#<Name>#<n>] ...              n is a running total per name
    [runner] cwd -> .../Contents/GameData the cwd the runner started in
    [baseline-probe] TRUNCATED=1          the harness hit its output cap
    EXIT=<n>                              the runner's status (last line)

Any [gfqlife#...] line counts as liveness: the probe names in this binary are
FGFxEngineTick, UGFxInteractionTick, ViewportTick, GFxClassRegister, MovieInit
and MovieStart, not the GFxEngineTick/GFxInteractionTick the plan first guessed.

Plan: docs/superpowers/plans/2026-12-11-config-baseline-retest.md (Task 2).
"""
import json
import pathlib
import re
import sys

COUNT_RE = re.compile(r"\[gfqlife#([A-Za-z_]+)#(\d+)\]")
CWD_RE = re.compile(r"\[runner\] cwd -> (.*GameData)")
EXIT_RE = re.compile(r"^EXIT=(\d+)\r?$", re.M)
TRUNCATED_RE = re.compile(r"^\[baseline-probe\] TRUNCATED=1\r?$", re.M)

# Always reported, in this order (Task 3 reads the MovieInit/MovieStart columns
# by name). Any other [gfqlife#<Name>#n] seen in the log is reported too, after
# these, sorted, so a rename cannot hide a probe behind a zero.
REPORTED_NAMES = ("MovieInit", "MovieStart", "GFxEngineTick", "GFxInteractionTick")

VERDICT_EXIT_CODES = {
    "reproduces": 0,
    "absent": 0,
    "partial": 0,
    "dead-run": 2,
    "truncated": 3,
}


def analyse(log_text):
    maximum_per_name = {}
    for name, number in COUNT_RE.findall(log_text):
        maximum_per_name[name] = max(maximum_per_name.get(name, 0), int(number))

    counts = {name: maximum_per_name.get(name, 0) for name in REPORTED_NAMES}
    for name in sorted(set(maximum_per_name) - set(REPORTED_NAMES)):
        counts[name] = maximum_per_name[name]

    probe_live = bool(maximum_per_name)
    exit_match = EXIT_RE.search(log_text)
    exit_code = int(exit_match.group(1)) if exit_match else None
    # The harness writes TRUNCATED=1 after the run, so the marker alone is not
    # enough: 141 is documented as "the cap killed it with SIGPIPE" and means the
    # same thing even when the harness never got to write the marker.
    #
    # 141 == "the cap cut it". SINGLE PRODUCER in this path: tools/
    # run_baseline_probe.sh pipes the runner through `head -c 16000000`, and head
    # exiting at the cap is the only thing here that gives a process SIGPIPE (the
    # runner arms no SIGPIPE handler and the string 141 appears nowhere in src/ -
    # re-grep `SIGPIPE|141` under src/runner/ before changing the invocation).
    # That is an assumption to re-validate, not a proof: a runner, or a wrapper
    # added in front of it, that exits 141 for its own reasons would make this
    # rule report a false "truncated".
    truncated = TRUNCATED_RE.search(log_text) is not None or exit_code == 141

    movie_init = counts["MovieInit"]
    movie_start = counts["MovieStart"]
    if truncated:
        verdict = "truncated"
    elif not probe_live:
        verdict = "dead-run"
    elif movie_init >= 2 and movie_start >= 2:
        verdict = "reproduces"
    elif movie_init == 0:
        verdict = "absent"
    else:
        # 0 < MovieInit < 2, or MovieInit >= 2 with MovieStart < 2: the movie
        # lifecycle started but did not reach the baseline's 2/2. Its own label,
        # so Task 3 cannot tally three different situations as "absent".
        verdict = "partial"

    return {
        "cwd_ok": CWD_RE.search(log_text) is not None,
        "probe_live": probe_live,
        "truncated": truncated,
        "counts": counts,
        "exit_code": exit_code,
        "verdict": verdict,
    }


def main(argv):
    if len(argv) != 2:
        print("usage: tools/check_baseline_probe.py <log>", file=sys.stderr)
        return 1
    log_path = pathlib.Path(argv[1])
    try:
        # errors="replace": a crash log can carry guest bytes that are not UTF-8,
        # and a decode error must not become "cannot classify".
        log_text = log_path.read_text(encoding="utf-8", errors="replace")
    except OSError as error:
        print(f"error: cannot read log {log_path}: {error}", file=sys.stderr)
        return 1
    result = analyse(log_text)
    print(json.dumps(result))
    return VERDICT_EXIT_CODES[result["verdict"]]


if __name__ == "__main__":
    sys.exit(main(sys.argv))

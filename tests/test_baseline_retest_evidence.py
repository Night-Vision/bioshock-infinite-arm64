#!/usr/bin/env python3
"""The evidence file must carry every run, and every number must match its log."""
import json, pathlib, re, subprocess, sys

EV = pathlib.Path("build/baseline_retest_results.md")
CHECKER = pathlib.Path("tools/check_baseline_probe.py")
LOG_DIR = pathlib.Path("build")

COLUMNS = ("arm", "run", "bytes", "exit", "cwd_ok", "probe_live",
           "MovieInit", "MovieStart", "var1200", "var2400", "verdict")

def cells(row):
    return [cell.strip() for cell in row.split("|")[1:-1]]

def maybe_number(text):
    return int(text) if text.isdigit() else None

def main():
    assert EV.is_file(), "build/baseline_retest_results.md missing"
    text = EV.read_text()
    rows = [l for l in text.splitlines() if l.startswith("| ") and "arm" not in l and "---" not in l]
    assert len(rows) == 9, f"expected 9 run rows (3 arms x 3), got {len(rows)}"
    for arm in ("documented", "no-tolerant", "no-probe"):
        assert sum(arm in r for r in rows) == 3, f"arm {arm} does not have 3 rows"
    assert re.search(r"^RESULT: (reproduces|absent|dead-run|truncated) frames=(black|non-black|absent)$", text, re.M), "no RESULT line"

    checked = skipped = 0
    for row in rows:
        values = cells(row)
        assert len(values) == len(COLUMNS), f"row has {len(values)} columns, expected {len(COLUMNS)}: {row}"
        record = dict(zip(COLUMNS, values))
        arm, run = record["arm"], record["run"]

        # A silent probe cannot report a count: "n/a" is the only legal value, and
        # prose alone does not stop a later editor from writing the old zeros back.
        if arm == "no-probe":
            for column in ("MovieInit", "MovieStart"):
                assert record[column] == "n/a", \
                    f"a silent probe must read n/a, not {record[column]!r}, in {column}: {row}"

        # A capped sample is not a result: it had to be re-run (Ruling 6).
        assert record["verdict"] != "truncated", f"a truncated row must have been re-run: {row}"
        if arm == "documented":
            assert record["verdict"] == "reproduces", f"documented run must reproduce: {row}"

        # Content, not shape: the row must agree with the checker on its own log.
        log = LOG_DIR / f"baseline_{arm}_r{run}.log"
        if not log.is_file():
            print(f"SKIP(no log): {log}")
            skipped += 1
            continue
        result = subprocess.run([sys.executable, str(CHECKER), str(log)], capture_output=True, text=True)
        reported = json.loads(result.stdout)
        assert record["verdict"] == reported["verdict"], \
            f"{log}: row says {record['verdict']!r}, checker says {reported['verdict']!r}"
        for column in ("MovieInit", "MovieStart"):
            claimed = maybe_number(record[column])
            if claimed is not None:
                assert claimed == reported["counts"][column], \
                    f"{log}: row says {column} {claimed}, checker says {reported['counts'][column]}"
        assert record["probe_live"] == str(reported["probe_live"]).lower(), \
            f"{log}: row says probe_live {record['probe_live']!r}, checker says {reported['probe_live']}"
        checked += 1

    print(f"rows checked against their logs: {checked}, skipped: {skipped}")
    # build/ is gitignored and disposable: a PASS that cross-checked no log at all
    # would validate nothing, so an evidence file with no surviving logs fails -
    # while a partial absence stays a SKIP (logs are allowed to age out individually).
    assert checked > 0, "no log cross-checked; evidence unvalidated"
    print("test_baseline_retest_evidence: PASS")

if __name__ == "__main__":
    main()

#!/usr/bin/env python3
"""The ruling must be recoverable after this session ends AND name what it found."""
import pathlib, re

LEDGER = pathlib.Path(".superpowers/sdd/2026-12-11-config-baseline-retest/progress.md")
STATE  = pathlib.Path("docs/STATE.md")

# Two accepted ledger spellings for a numbered ruling: the Task 4 heading this
# plan recorded ("## Ruling N (Task 4) - <verdict> / frames=...", which carries
# the frame verdict) and the shorter form the plan's step text wrote down
# ("Ruling N: <verdict> - ..."). Both must name one of the four verdicts - the
# set grew to include "truncated" (Ruling 6), so the regex admits it.
TASK4_HEADING_RE = re.compile(
    r"^## Ruling (\d+) \(Task 4\) - (reproduces|absent|dead-run|truncated)"
    r"(?: / frames=(?:black|non-black|absent))?$", re.M)
SHORT_FORM_RE = re.compile(r"^Ruling (\d+): (reproduces|absent|dead-run|truncated) \u2014 ", re.M)


def ruling_section(ledger):
    """The recorded ruling, from its heading to the next '##' section (or EOF)."""
    heading = TASK4_HEADING_RE.search(ledger) or SHORT_FORM_RE.search(ledger)
    if not heading:
        return None
    following = re.compile(r"^## ", re.M).search(ledger, heading.end())
    return ledger[heading.start():following.start() if following else len(ledger)]


def state_bullet(state):
    for line in state.splitlines():
        if line.startswith("- **2026-12-11") and "config-baseline re-test" in line:
            return line
    return ""


def main():
    assert LEDGER.is_file(), "ledger missing"
    section = ruling_section(LEDGER.read_text())
    assert section, "no ruling line in ledger"
    assert re.match(r"## Ruling 9 ", section), "the ledger does not record Ruling 9"
    # Substance, not just a heading: a ruling that does not name the cause must fail.
    assert "BS_GFX_PROBE" in section, "Ruling 9 never names BS_GFX_PROBE"
    assert "config difference" in section, "Ruling 9 does not state the config-difference conclusion"

    state = STATE.read_text()
    assert "baseline_retest_results.md" in state, "docs/STATE.md does not name the evidence"
    bullet = state_bullet(state)
    assert bullet, "docs/STATE.md has no 2026-12-11 config-baseline bullet"
    assert "BS_GFX_PROBE" in bullet, "the STATE bullet does not name BS_GFX_PROBE"
    print("test_baseline_ruling_recorded: PASS")

if __name__ == "__main__":
    main()

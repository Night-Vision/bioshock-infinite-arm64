#!/usr/bin/env python3
"""Parse the BS_FLOWC=[fc#] census lines."""
import re
import sys

LINE_RE = re.compile(r'^\[fc#\] obj=0x([0-9a-fA-F]{8}) cls="([^"]*)" name="([^"]*)" live=([01])'
                     r' name_default=([01]) in_arena=([01])')
MGR_RE = re.compile(r'^\[fc#\] mgr=0x([0-9a-fA-F]{8}) cur=0x([0-9a-fA-F]{8}) cur_cls="([^"]*)" timer=0x([0-9a-fA-F]{8})')

FAMILIES = ("UXCertUtilityScreen", "UXPressStartScreen", "UXMainMenu",
            "UXSinglePlayerMenu", "UXScreenManager")


def parse_obj_lines(text):
    """Return a list of dicts for every well-formed [fc#] obj= line."""
    out = []
    for raw in text.splitlines():
        m = LINE_RE.match(raw.strip())
        if not m:
            continue
        rec = {'obj': int(m.group(1), 16), 'cls': m.group(2),
               'name': m.group(3), 'live': int(m.group(4)),
               'name_default': int(m.group(5)), 'in_arena': int(m.group(6))}
        # live must be consistent with its two raw predicates (Critical 1).
        rec['live_ok'] = rec['live'] == (0 if rec['name_default'] else
                                         (1 if rec['in_arena'] else 0))
        out.append(rec)
    return out


FAMILY_ALT = {
    'UXCertUtilityScreen': 'XCertUtilityScreen',
    'UXPressStartScreen': 'XPressStartScreen',
    'UXMainMenu': 'XMainMenu',
    'UXSinglePlayerMenu': 'XSinglePlayerMenu',
    'UXScreenManager': 'XScreenManager',
}


def count_family(records, family, live_only=True):
    """R20: a family counts its UX* spelling AND its X* (runtime) spelling.

    live_only defaults to True so CDO/archetype rows do not inflate instance counts.
    """
    alt = FAMILY_ALT.get(family)
    return sum(1 for r in records
               if (r['cls'] == family or r['cls'] == alt)
               and (r['live'] == 1 if live_only else True))


def main(argv):
    path = argv[1] if len(argv) > 1 else None
    if not path:
        print('usage: test_flowc_census.py <log>', file=sys.stderr)
        return 2
    with open(path, errors='replace') as f:
        text = f.read()
    records = parse_obj_lines(text)
    if not records:
        print('FAIL: no [fc#] obj= lines matched the census format')
        return 1
    print('parsed %d census records' % len(records))
    counts = {fam: count_family(records, fam) for fam in FAMILIES}
    for fam in FAMILIES:
        print('  %-22s %d' % (fam, counts[fam]))

    # The fixture holds one X* and one UX* PressStartScreen; BOTH must count (R20).
    if counts['UXPressStartScreen'] != 2:
        print('FAIL: expected 2 LIVE PressStartScreen (one X*, one UX*), got %d'
              % counts['UXPressStartScreen'])
        return 1

    # The fixture also has a Default__XPressStartScreen CDO; counting all rows must be 3.
    if count_family(records, 'UXPressStartScreen', live_only=False) != 3:
        print('FAIL: expected 3 PressStartScreen rows including the CDO, got %d'
              % count_family(records, 'UXPressStartScreen', live_only=False))
        return 1

    # The X* spelling alone must also resolve - this is the bug the round fixed.
    xonly = [{'obj': 1, 'cls': 'XScreenManager', 'name': 'm', 'live': 1}]
    if count_family(xonly, 'UXScreenManager') != 1:
        print('FAIL: XScreenManager not counted under UXScreenManager (R20 regression)')
        return 1

    # And it must not invent families that are absent from the fixture.
    for fam in ('UXCertUtilityScreen', 'UXMainMenu', 'UXSinglePlayerMenu'):
        if counts[fam] != 0:
            print('FAIL: %s should be absent from the fixture, got %d' % (fam, counts[fam]))
            return 1

    # Critical 1: live must be derived from the object, never a tautology.
    bad = [r for r in records if not r['live_ok']]
    if bad:
        print('FAIL: live= inconsistent with name_default/in_arena: %r' % bad[:3])
        return 1

    # A CDO named Default__* must never count as live.
    for r in records:
        if r['name'].startswith('Default__') and r['live'] != 0:
            print('FAIL: CDO %r reported live=%d' % (r['name'], r['live']))
            return 1

    # Critical 2: the mgr line must select a non-CDO manager.
    mgr = [MGR_RE.match(l.strip()) for l in text.splitlines()]
    mgr = [m for m in mgr if m]
    if not mgr:
        print('FAIL: no [fc#] mgr= line matched')
        return 1
    # Never assert a literal address: require the SELECTED object to be a live,
    # non-CDO row. That holds for any CDO, not just the one seen once.
    sel = int(mgr[0].group(1), 16)
    rows = [r for r in records if r['obj'] == sel]
    if not rows:
        print('FAIL: mgr=0x%08x does not correspond to any census obj line' % sel)
        return 1
    if rows[0]['name_default'] != 0 or rows[0]['live'] != 1:
        print('FAIL: mgr= selected %r (live=%d name_default=%d); must be live and non-CDO'
              % (rows[0]['name'], rows[0]['live'], rows[0]['name_default']))
        return 1

    # cur_cls must be PRINTED; its value stays empty until Task 2 names the field,
    # so asserting a non-empty value would make the suite fail on genuine output.
    if 'cur_cls=' not in mgr[0].group(0):
        print('FAIL: mgr= line is missing the cur_cls= field')
        return 1

    # A manager line must also parse.
    if not any(MGR_RE.match(l.strip()) for l in text.splitlines()):
        print('FAIL: no [fc#] mgr= line matched')
        return 1

    print('PASS: census ok (PressStart=2 across X*/UX*, live consistent, CDO not live, '
          'mgr row is live and non-CDO, cur_cls field printed)')
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
"""Pins the 32-bit Carbon FSCatalogInfo layout in thunk_bridge.c.

dataLogicalSize must land at +104 and dataPhysicalSize at +112; the old
writes of st.st_size to +88/+96 (inside the permissions/reserved area) are
the bug this guards against. Both catalog thunks must route through the
shared bs_fill_fscataloginfo helper.
"""
import pathlib, re, sys

ROOT = pathlib.Path(__file__).resolve().parents[1]
SRC = ROOT / "src" / "recomp" / "thunk_bridge.c"
text = SRC.read_text()

def func_body(name):
    # Anchor on the definition signature: thunk_FSGetCatalogInfo is a prefix
    # of thunk_FSGetCatalogInfoBulk, so a bare index() would match Bulk first.
    sig = re.compile(r"static int32_t " + re.escape(name) + r"\(")
    m = sig.search(text)
    i = m.start() if m else text.index(name)
    j = text.index("\nstatic ", i + 1)
    return text[i:j]

fails = []

if "bs_fill_fscataloginfo" not in text:
    fails.append("bs_fill_fscataloginfo helper missing")
else:
    helper = func_body("bs_fill_fscataloginfo")
    if "+ 104u" not in helper:
        fails.append("helper does not write dataLogicalSize at +104u")
    if "+ 112u" not in helper:
        fails.append("helper does not write dataPhysicalSize at +112u")

for fname in ("thunk_FSGetCatalogInfo", "thunk_FSGetCatalogInfoBulk"):
    body = func_body(fname)
    if "bs_fill_fscataloginfo(" not in body:
        fails.append(fname + " does not call bs_fill_fscataloginfo(")
    if "st.st_size" in body and re.search(r"\+\s*(88|96)u", body):
        fails.append(fname + " still writes st.st_size to +88/+96")

for needle in ("BS_WWISE_BANK_LOG", "[wwise-bank]"):
    n = text.count(needle)
    if n != 1:
        fails.append(f"{needle!r} occurs {n}x in thunk_bridge.c (R183 pin requires exactly 1)")

if fails:
    print("FAIL fscataloginfo_layout: " + "; ".join(fails))
    sys.exit(1)
print("PASS fscataloginfo_layout")

#!/bin/sh
# Installer contract regression: explicit --gamedata is binding, discovery still works,
# empty records refuse verify/diagnose, and a synthetic GameData records + verifies.
# Every fixture lives in one mktemp -d tree; no game file is ever read or copied by this test
# except the read-only discovery case, which uses the repo's find_gamedata.sh as-is.
set -u

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" 2>/dev/null && pwd) || exit 1
REPO_ROOT=$(CDPATH= cd -- "$SCRIPT_DIR/.." 2>/dev/null && pwd) || exit 1
INSTALL_SH="$REPO_ROOT/scripts/install.sh"
DISCOVER_SH="$REPO_ROOT/scripts/find_gamedata.sh"

if [ ! -f "$INSTALL_SH" ] || [ ! -f "$DISCOVER_SH" ]; then
    printf 'FAIL installer scripts missing under %s\n' "$REPO_ROOT" >&2
    exit 1
fi

# Fixtures stay under /private/tmp; never read or write the real Steam install.
FIXTURE_ROOT=$(mktemp -d /private/tmp/bs-installer-contract.XXXXXX) || exit 1
cleanup() { rm -rf "$FIXTURE_ROOT"; }
trap cleanup 0 1 2 3 15

# No host BS_* state leaks into a case; overrides are passed per command below.
unset BS_GAMEDATA BS_GAMEDATA_DIR BS_COOKED_CONTENT_DIR BS_APP_DIR BS_ASSET_OVERRIDE

CASES_TOTAL=0
CASES_FAILED=0
CASES_SKIPPED=0

finish_case() {
    CASES_TOTAL=$((CASES_TOTAL + 1))
    if [ "$2" -eq 1 ]; then
        printf 'PASS %s\n' "$1"
    else
        printf 'FAIL %s\n' "$1"
        CASES_FAILED=$((CASES_FAILED + 1))
    fi
}
skip_case() {
    CASES_TOTAL=$((CASES_TOTAL + 1))
    CASES_SKIPPED=$((CASES_SKIPPED + 1))
    printf 'SKIP %s: %s\n' "$1" "$2"
}

# Content snapshot: directory names plus a SHA-256 of every file, so the
# 'bundle unchanged' assertions catch edits, not just added/removed names.
hash_file() {
    if command -v shasum >/dev/null 2>&1; then
        shasum -a 256 "$1" | awk '{print $1}'
    elif command -v sha256sum >/dev/null 2>&1; then
        sha256sum "$1" | awk '{print $1}'
    else
        cksum "$1" | awk '{print $1}'
    fi
}
snapshot_tree() {
    snapshot_target=$1
    snapshot_out=$2
    {
        find "$snapshot_target" -type d -print | LC_ALL=C sort
        find "$snapshot_target" -type f -print | LC_ALL=C sort | while IFS= read -r snapshot_file; do
            printf 'H %s  %s\n' "$(hash_file "$snapshot_file")" "$snapshot_file"
        done
    } > "$snapshot_out"
}

# ---- Fixtures: dummy .xxx files, a dummy MacOS/BioShock3, a synthetic arm64 runner. ----
FAKE_BUNDLE="$FIXTURE_ROOT/BioShock3.app"
SYNTH_GAMEDATA="$FAKE_BUNDLE/Contents/GameData"
SYNTH_COOKED="$SYNTH_GAMEDATA/XGame/CookedPCConsole"
mkdir -p "$FAKE_BUNDLE/Contents/MacOS" "$SYNTH_COOKED"
: > "$SYNTH_GAMEDATA/package1.xxx"
: > "$SYNTH_COOKED/stream1.xxx"
printf '#!/bin/sh\nexit 0\n' > "$FAKE_BUNDLE/Contents/MacOS/BioShock3"
chmod 755 "$FAKE_BUNDLE/Contents/MacOS/BioShock3"

# Minimal 32-byte Mach-O 64-bit arm64 header: file(1) reports arm64, which is
# exactly what install.sh --verify checks. No real runner or game file is used.
RUNNER="$FIXTURE_ROOT/fake_runner_arm64"
printf '\317\372\355\376\014\000\000\001\000\000\000\000\002\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000' > "$RUNNER"
RUNNER_FILE_INFO=$(file -b "$RUNNER" 2>/dev/null || true)
case "$RUNNER_FILE_INFO" in
    *arm64*) ;;
    *) printf 'FAIL fixture: synthetic runner not arm64 (%s)\n' "$RUNNER_FILE_INFO" >&2; exit 1 ;;
esac

# ---- Case 1: explicit invalid --gamedata is binding (install + direct discovery). ----
BAD_PATH="$FIXTURE_ROOT/no-such-GameData"
case_ok=1
if BS_APP_DIR="$FIXTURE_ROOT/app-bound" bash "$INSTALL_SH" --install \
        --runner "$RUNNER" --gamedata "$BAD_PATH" \
        > "$FIXTURE_ROOT/c1-install.out" 2> "$FIXTURE_ROOT/c1-install.err"; then
    printf '  detail: install.sh exited 0 for invalid explicit --gamedata\n'; case_ok=0
fi
if grep -F -e "--gamedata $BAD_PATH" "$FIXTURE_ROOT/c1-install.err" >/dev/null; then :; else
    printf '  detail: install error does not name %s\n' "$BAD_PATH"; case_ok=0
fi
if grep -F -e 'path does not exist or is not a directory' "$FIXTURE_ROOT/c1-install.err" >/dev/null; then :; else
    printf '  detail: install error has no rejection reason\n'; case_ok=0
fi
if [ -e "$FIXTURE_ROOT/app-bound" ]; then
    printf '  detail: fallback install was created at %s\n' "$FIXTURE_ROOT/app-bound"; case_ok=0
fi
if bash "$DISCOVER_SH" "$BAD_PATH" \
        > "$FIXTURE_ROOT/c1-find.out" 2> "$FIXTURE_ROOT/c1-find.err"; then
    printf '  detail: find_gamedata.sh accepted an invalid explicit path\n'; case_ok=0
fi
if grep -F -e "--gamedata $BAD_PATH" "$FIXTURE_ROOT/c1-find.err" >/dev/null; then :; else
    printf '  detail: find_gamedata error does not name %s\n' "$BAD_PATH"; case_ok=0
fi
if [ ! -s "$FIXTURE_ROOT/c1-find.out" ]; then :; else
    printf '  detail: find_gamedata fell back and printed a path: %s\n' "$(cat "$FIXTURE_ROOT/c1-find.out")"; case_ok=0
fi
finish_case 'case1 explicit invalid --gamedata binds (no fallback)' "$case_ok"

# ---- Case 2: --install without --gamedata discovers a real install; skip if none. ----
if bash "$DISCOVER_SH" --check > "$FIXTURE_ROOT/c2-check.out" 2> "$FIXTURE_ROOT/c2-check.err"; then
    REAL_GAMEDATA=$(bash "$DISCOVER_SH" 2>/dev/null || true)
    case_ok=1
    if [ -n "$REAL_GAMEDATA" ]; then :; else
        printf '  detail: --check passed but discovery printed no path\n'; case_ok=0
    fi
    if BS_APP_DIR="$FIXTURE_ROOT/app-discovery" bash "$INSTALL_SH" --install \
            --runner "$RUNNER" > "$FIXTURE_ROOT/c2-install.out" 2> "$FIXTURE_ROOT/c2-install.err"; then :; else
        printf '  detail: install without --gamedata failed\n'; case_ok=0
    fi
    DISCOVERED_RECORD=$(cat "$FIXTURE_ROOT/app-discovery/Contents/Resources/gamedata.path" 2>/dev/null || true)
    if [ "$DISCOVERED_RECORD" = "$REAL_GAMEDATA" ]; then :; else
        printf '  detail: recorded %s, expected discovered %s\n' "$DISCOVERED_RECORD" "$REAL_GAMEDATA"; case_ok=0
    fi
    finish_case 'case2 --install discovers a real install without --gamedata' "$case_ok"
else
    skip_case 'case2 --install discovers a real install without --gamedata' 'no real GameData install on this machine'
fi

# ---- Case 3: empty path records (zip staging) refuse verify/diagnose. ----
EMPTY_APP="$FIXTURE_ROOT/app-empty-records"
mkdir -p "$EMPTY_APP/Contents/Resources"
: > "$EMPTY_APP/Contents/Resources/gamedata.path"
: > "$EMPTY_APP/Contents/Resources/cooked.path"
case_ok=1
for action in verify diagnose; do
    if BS_APP_DIR="$EMPTY_APP" bash "$INSTALL_SH" "--$action" \
            > "$FIXTURE_ROOT/c3-$action.out" 2> "$FIXTURE_ROOT/c3-$action.err"; then
        printf '  detail: --%s exited 0 with empty path records\n' "$action"; case_ok=0
    fi
    if grep -F -e 'no GameData recorded yet' "$FIXTURE_ROOT/c3-$action.err" >/dev/null; then :; else
        printf '  detail: --%s lacks the no GameData recorded yet message\n' "$action"; case_ok=0
    fi
done
finish_case 'case3 verify/diagnose refuse empty path records' "$case_ok"

# ---- Case 4: synthetic GameData recorded by --install, then verified. ----
SYNTH_APP="$FIXTURE_ROOT/app-synthetic"
case_ok=1
if BS_APP_DIR="$SYNTH_APP" bash "$INSTALL_SH" --install \
        --runner "$RUNNER" --gamedata "$SYNTH_GAMEDATA" \
        > "$FIXTURE_ROOT/c4-install.out" 2> "$FIXTURE_ROOT/c4-install.err"; then :; else
    printf '  detail: --install --gamedata rejected a valid synthetic tree\n'; case_ok=0
fi
SYNTH_RECORD=$(cat "$SYNTH_APP/Contents/Resources/gamedata.path" 2>/dev/null || true)
if [ "$SYNTH_RECORD" = "$SYNTH_GAMEDATA" ]; then :; else
    printf '  detail: recorded %s, expected %s\n' "$SYNTH_RECORD" "$SYNTH_GAMEDATA"; case_ok=0
fi
if BS_APP_DIR="$SYNTH_APP" bash "$INSTALL_SH" --verify \
        > "$FIXTURE_ROOT/c4-verify.out" 2> "$FIXTURE_ROOT/c4-verify.err"; then :; else
    printf '  detail: --verify failed for the recorded synthetic tree\n'; case_ok=0
fi
if grep -F -e "OK gamedata present: $SYNTH_GAMEDATA" "$FIXTURE_ROOT/c4-verify.out" >/dev/null; then :; else
    printf '  detail: --verify did not verify the synthetic GameData\n'; case_ok=0
fi
if grep -F -e '.xxx packages: 2' "$FIXTURE_ROOT/c4-verify.out" >/dev/null; then :; else
    printf '  detail: --verify did not count the two synthetic .xxx files\n'; case_ok=0
fi
if grep -F -e 'VERIFY OK' "$FIXTURE_ROOT/c4-verify.out" >/dev/null; then :; else
    printf '  detail: --verify did not print VERIFY OK\n'; case_ok=0
fi
finish_case 'case4 synthetic GameData records and verifies' "$case_ok"


# ---- Case 5: --app CONTAINING the game bundle must be refused without any write. ----
FAKE_BUNDLE_REAL=$(CDPATH= cd -- "$FAKE_BUNDLE" && pwd -P)
SYNTH_GAMEDATA_REAL=$(CDPATH= cd -- "$SYNTH_GAMEDATA" && pwd -P)
BEFORE_LIST="$FIXTURE_ROOT/c5-before.list"
AFTER_LIST="$FIXTURE_ROOT/c5-after.list"
snapshot_tree "$FAKE_BUNDLE" "$BEFORE_LIST"
case_ok=1
if bash "$INSTALL_SH" --install --app "$FAKE_BUNDLE" \
        --runner "$RUNNER" --gamedata "$SYNTH_GAMEDATA" \
        > "$FIXTURE_ROOT/c5-install.out" 2> "$FIXTURE_ROOT/c5-install.err"; then
    printf '  detail: --app containing the game bundle was accepted\n'; case_ok=0
fi
if grep -F -e "$FAKE_BUNDLE" -e "$FAKE_BUNDLE_REAL" "$FIXTURE_ROOT/c5-install.err" >/dev/null; then :; else
    printf '  detail: error does not name the requested --app path\n'; case_ok=0
fi
if grep -F -e "$SYNTH_GAMEDATA_REAL" "$FIXTURE_ROOT/c5-install.err" >/dev/null; then :; else
    printf '  detail: error does not name the GameData path\n'; case_ok=0
fi
if grep -F -e 'never writes into the game install' "$FIXTURE_ROOT/c5-install.err" >/dev/null; then :; else
    printf '  detail: error lacks the never-writes guarantee\n'; case_ok=0
fi
snapshot_tree "$FAKE_BUNDLE" "$AFTER_LIST"
if cmp -s "$BEFORE_LIST" "$AFTER_LIST"; then :; else
    printf '  detail: fake game bundle content snapshot changed:\n'
    diff "$BEFORE_LIST" "$AFTER_LIST" || true
    case_ok=0
fi
for marker_path in "$FAKE_BUNDLE/Contents/Info.plist" \
                   "$FAKE_BUNDLE/Contents/MacOS/BioShockInfinite" \
                   "$FAKE_BUNDLE/Contents/Resources"; do
    if [ -e "$marker_path" ]; then
        printf '  detail: installer wrote %s into the fake bundle\n' "$marker_path"; case_ok=0
    fi
done
finish_case 'case5 --app containing game bundle refused, no writes' "$case_ok"

# ---- Case 6: --app INSIDE GameData keeps refusing (pre-existing guard). ----
INSIDE_GAMEDATA="$SYNTH_GAMEDATA/inside-app.app"
mkdir -p "$INSIDE_GAMEDATA"
case_ok=1
if bash "$INSTALL_SH" --install --app "$INSIDE_GAMEDATA" \
        --runner "$RUNNER" --gamedata "$SYNTH_GAMEDATA" \
        > "$FIXTURE_ROOT/c6-install.out" 2> "$FIXTURE_ROOT/c6-install.err"; then
    printf '  detail: --app inside GameData was accepted\n'; case_ok=0
fi
if grep -F -e 'must not be inside GameData' "$FIXTURE_ROOT/c6-install.err" >/dev/null; then :; else
    printf '  detail: error lacks the inside-GameData guard message\n'; case_ok=0
fi
if [ -e "$INSIDE_GAMEDATA/Contents" ]; then
    printf '  detail: installer wrote into the app inside GameData\n'; case_ok=0
fi
finish_case 'case6 --app inside GameData is refused' "$case_ok"

# ---- Case 7: --uninstall of an unmarked arbitrary .app must not delete it. ----
ARBITRARY_APP="$FIXTURE_ROOT/NotOurs.app"
mkdir -p "$ARBITRARY_APP/Contents/MacOS"
printf 'not ours\n' > "$ARBITRARY_APP/Contents/Info.plist"
case_ok=1
if bash "$INSTALL_SH" --uninstall --app "$ARBITRARY_APP" \
        > "$FIXTURE_ROOT/c7-uninstall.out" 2> "$FIXTURE_ROOT/c7-uninstall.err"; then
    printf '  detail: --uninstall removed an arbitrary unmarked .app\n'; case_ok=0
fi
if grep -F -e 'refusing to remove' -e 'not an app created by this installer' \
        "$FIXTURE_ROOT/c7-uninstall.err" >/dev/null; then :; else
    printf '  detail: uninstall error lacks the marker-refusal message\n'; case_ok=0
fi
if [ -d "$ARBITRARY_APP" ] && [ "$(cat "$ARBITRARY_APP/Contents/Info.plist")" = 'not ours' ]; then :; else
    printf '  detail: arbitrary .app was modified or deleted\n'; case_ok=0
fi
finish_case 'case7 --uninstall refuses an unmarked .app' "$case_ok"

# ---- Case 8: install then uninstall a normal temp app (happy path). ----
HAPPY_APP="$FIXTURE_ROOT/app-install-uninstall.app"
case_ok=1
if bash "$INSTALL_SH" --install --app "$HAPPY_APP" \
        --runner "$RUNNER" --gamedata "$SYNTH_GAMEDATA" \
        > "$FIXTURE_ROOT/c8-install.out" 2> "$FIXTURE_ROOT/c8-install.err"; then :; else
    printf '  detail: --install into a normal temp app failed\n'; case_ok=0
fi
if bash "$INSTALL_SH" --uninstall --app "$HAPPY_APP" \
        > "$FIXTURE_ROOT/c8-uninstall.out" 2> "$FIXTURE_ROOT/c8-uninstall.err"; then :; else
    printf '  detail: --uninstall of our installed app failed\n'
    cat "$FIXTURE_ROOT/c8-uninstall.err" >&2
    case_ok=0
fi
if [ ! -e "$HAPPY_APP" ]; then :; else
    printf '  detail: app directory still exists after uninstall\n'; case_ok=0
fi
finish_case 'case8 install then uninstall happy path' "$case_ok"

# ---- Case 9: --app with a CASE-VARIANT spelling of the fake game bundle. ----
# The fixture bundle is deliberately mixed case (BioShock3.app); the variant
# below differs only in letter case. On a case-insensitive volume (default APFS)
# it names the very same inode, so install must refuse. On a case-sensitive
# volume the variant is a different path and the bypass is trivially impossible;
# the real bundle content snapshot is checked either way.
CASE_VARIANT_APP="$FIXTURE_ROOT/bIOSHOCK3.APP"
same_inode=0
if [ -d "$CASE_VARIANT_APP" ] && [ "$FAKE_BUNDLE" -ef "$CASE_VARIANT_APP" ]; then
    same_inode=1
fi
BEFORE_LIST="$FIXTURE_ROOT/c9-before.snap"
AFTER_LIST="$FIXTURE_ROOT/c9-after.snap"
snapshot_tree "$FAKE_BUNDLE" "$BEFORE_LIST"
case_ok=1
if bash "$INSTALL_SH" --install --app "$CASE_VARIANT_APP" \
        --runner "$RUNNER" --gamedata "$SYNTH_GAMEDATA" \
        > "$FIXTURE_ROOT/c9-install.out" 2> "$FIXTURE_ROOT/c9-install.err"; then
    if [ "$same_inode" -eq 1 ]; then
        printf '  detail: case-variant --app was accepted for the same inode\n'; case_ok=0
    else
        printf '  note: case-sensitive volume; variant is a distinct path, bypass trivially satisfied\n'
    fi
fi
if [ "$same_inode" -eq 1 ]; then
    if grep -F -e 'never writes into the game install' "$FIXTURE_ROOT/c9-install.err" >/dev/null; then :; else
        printf '  detail: case-variant refusal lacks the never-writes guarantee\n'; case_ok=0
    fi
fi
# Sub-assertion: the extra component does not exist, so '-e' fails and -ef
# cannot fire; the case-variant spelling must still be refused by case_fold.
CASE_FOLD_MISSING_APP="$FIXTURE_ROOT/biOSHOCK3.APP/Contents/GameData/NoSuchCaseVariant.app"
if [ -e "$CASE_FOLD_MISSING_APP" ]; then
    printf '  detail: sub-assertion path unexpectedly exists\n'; case_ok=0
else
    if bash "$INSTALL_SH" --install --app "$CASE_FOLD_MISSING_APP" \
            --runner "$RUNNER" --gamedata "$SYNTH_GAMEDATA" \
            > "$FIXTURE_ROOT/c9-casefold.out" 2> "$FIXTURE_ROOT/c9-casefold.err"; then
        printf '  detail: nonexistent case-variant --app was accepted\n'; case_ok=0
    fi
    if grep -F -e 'must not be inside GameData' -e 'overlaps the game install' \
            "$FIXTURE_ROOT/c9-casefold.err" >/dev/null; then :; else
        printf '  detail: nonexistent case-variant refusal lacks a containment error\n'; case_ok=0
    fi
    if [ -e "$CASE_FOLD_MISSING_APP/Contents" ]; then
        printf '  detail: installer wrote into the case-variant path\n'; case_ok=0
    fi
fi
snapshot_tree "$FAKE_BUNDLE" "$AFTER_LIST"
if cmp -s "$BEFORE_LIST" "$AFTER_LIST"; then :; else
    printf '  detail: fake game bundle content snapshot changed:\n'
    diff "$BEFORE_LIST" "$AFTER_LIST" || true
    case_ok=0
fi
finish_case 'case9 case-variant --app refused (incl. nonexistent variant, no -ef), bundle unchanged' "$case_ok"

# ---- Case 10: --app with a '..' component that lexically escapes the guard. ----
# The parent does not exist, so a dirname-based lexical check misses the target;
# os.path.realpath collapses '..' onto the game bundle.
DOTDOT_APP="$FIXTURE_ROOT/missing-parent.app/../BioShock3.app"
BEFORE_LIST="$FIXTURE_ROOT/c10-before.snap"
AFTER_LIST="$FIXTURE_ROOT/c10-after.snap"
snapshot_tree "$FAKE_BUNDLE" "$BEFORE_LIST"
case_ok=1
if bash "$INSTALL_SH" --install --app "$DOTDOT_APP" \
        --runner "$RUNNER" --gamedata "$SYNTH_GAMEDATA" \
        > "$FIXTURE_ROOT/c10-install.out" 2> "$FIXTURE_ROOT/c10-install.err"; then
    printf '  detail: --app with .. component was accepted\n'; case_ok=0
fi
if grep -F -e 'never writes into the game install' "$FIXTURE_ROOT/c10-install.err" >/dev/null; then :; else
    printf '  detail: .. refusal lacks the never-writes guarantee\n'; case_ok=0
fi
snapshot_tree "$FAKE_BUNDLE" "$AFTER_LIST"
if cmp -s "$BEFORE_LIST" "$AFTER_LIST"; then :; else
    printf '  detail: fake game bundle content snapshot changed:\n'
    diff "$BEFORE_LIST" "$AFTER_LIST" || true
    case_ok=0
fi
finish_case 'case10 --app with .. refused, game bundle unchanged' "$case_ok"

# ---- Case 11: a MARKED fake GAME bundle with empty records must survive uninstall. ----
# Reproduces the reviewer bypass: four markers PLUS Contents/GameData, empty
# gamedata.path, and read-only discovery pointing at a different fake install
# under a fake HOME. No real Steam path is consulted.
FAKE_HOME="$FIXTURE_ROOT/fake-home"
DISCOVERY_APP="$FAKE_HOME/Library/Application Support/Steam/steamapps/common/BioShock Infinite/BioShock3.app"
DISCOVERY_GAMEDATA="$DISCOVERY_APP/Contents/GameData"
mkdir -p "$DISCOVERY_GAMEDATA/XGame/CookedPCConsole" "$DISCOVERY_APP/Contents/MacOS"
: > "$DISCOVERY_GAMEDATA/package1.xxx"
: > "$DISCOVERY_GAMEDATA/XGame/CookedPCConsole/stream1.xxx"
printf '#!/bin/sh\nexit 0\n' > "$DISCOVERY_APP/Contents/MacOS/BioShock3"
chmod 755 "$DISCOVERY_APP/Contents/MacOS/BioShock3"
MARKED_GAME_APP="$FIXTURE_ROOT/MarkedGame.app"
case_ok=1
if bash "$INSTALL_SH" --install --app "$MARKED_GAME_APP" --no-record \
        --runner "$RUNNER" --gamedata "$SYNTH_GAMEDATA" \
        > "$FIXTURE_ROOT/c11-install.out" 2> "$FIXTURE_ROOT/c11-install.err"; then :; else
    printf '  detail: could not stage the marked fake game bundle\n'; case_ok=0
fi
mkdir -p "$MARKED_GAME_APP/Contents/GameData"
for marker_rel in Contents/Info.plist Contents/MacOS/BioShockInfinite \
                  Contents/Resources/runner Contents/Resources/manifest.sha256; do
    if [ -f "$MARKED_GAME_APP/$marker_rel" ]; then :; else
        printf '  detail: missing marker %s\n' "$marker_rel"; case_ok=0
    fi
done
if [ -s "$MARKED_GAME_APP/Contents/Resources/gamedata.path" ]; then
    printf '  detail: gamedata.path is not empty\n'; case_ok=0
fi
DISCOVERED=$(HOME="$FAKE_HOME" bash "$DISCOVER_SH" 2>/dev/null || true)
if [ "$DISCOVERED" = "$DISCOVERY_GAMEDATA" ]; then :; else
    printf '  detail: fake discovery returned %s, expected %s\n' "$DISCOVERED" "$DISCOVERY_GAMEDATA"; case_ok=0
fi
BEFORE_LIST="$FIXTURE_ROOT/c11-before.snap"
AFTER_LIST="$FIXTURE_ROOT/c11-after.snap"
snapshot_tree "$MARKED_GAME_APP" "$BEFORE_LIST"
if HOME="$FAKE_HOME" bash "$INSTALL_SH" --uninstall --app "$MARKED_GAME_APP" \
        > "$FIXTURE_ROOT/c11-uninstall.out" 2> "$FIXTURE_ROOT/c11-uninstall.err"; then
    printf '  detail: --uninstall deleted the marked game bundle\n'; case_ok=0
fi
if grep -F -e 'looks like the game bundle' "$FIXTURE_ROOT/c11-uninstall.err" >/dev/null; then :; else
    printf '  detail: uninstall error lacks the game-bundle refusal\n'; case_ok=0
fi
snapshot_tree "$MARKED_GAME_APP" "$AFTER_LIST"
if cmp -s "$BEFORE_LIST" "$AFTER_LIST"; then :; else
    printf '  detail: marked game bundle content snapshot changed:\n'
    diff "$BEFORE_LIST" "$AFTER_LIST" || true
    case_ok=0
fi
finish_case 'case11 --uninstall refuses marked game bundle, bundle intact' "$case_ok"

# ---- Case 12: --app whose Contents/GameData is a SYMLINK to synthetic GameData. ----
# realpath of the target has no *.app ancestor; both the raw symlink spelling
# and the resolved target must be refused before any write into the bundle.
SYMLINK_TARGET_ROOT="$FIXTURE_ROOT/symlink-gamedata"
SYMLINK_GAMEDATA="$SYMLINK_TARGET_ROOT/GameData"
SYMLINK_APP="$FIXTURE_ROOT/LinkedGame.app"
mkdir -p "$SYMLINK_GAMEDATA/XGame/CookedPCConsole" \
         "$SYMLINK_APP/Contents/MacOS" "$SYMLINK_TARGET_ROOT/MacOS"
: > "$SYMLINK_GAMEDATA/package1.xxx"
: > "$SYMLINK_GAMEDATA/XGame/CookedPCConsole/stream1.xxx"
printf '#!/bin/sh\nexit 0\n' > "$SYMLINK_APP/Contents/MacOS/BioShock3"
cp "$SYMLINK_APP/Contents/MacOS/BioShock3" "$SYMLINK_TARGET_ROOT/MacOS/BioShock3"
chmod 755 "$SYMLINK_APP/Contents/MacOS/BioShock3" "$SYMLINK_TARGET_ROOT/MacOS/BioShock3"
ln -s "$SYMLINK_GAMEDATA" "$SYMLINK_APP/Contents/GameData"
BEFORE_LIST="$FIXTURE_ROOT/c12-before.snap"
AFTER_LIST="$FIXTURE_ROOT/c12-after.snap"
snapshot_tree "$SYMLINK_APP" "$BEFORE_LIST"
case_ok=1
for variant in raw resolved; do
    if [ "$variant" = raw ]; then
        case_gamedata="$SYMLINK_APP/Contents/GameData"
    else
        case_gamedata="$SYMLINK_GAMEDATA"
    fi
    if bash "$INSTALL_SH" --install --app "$SYMLINK_APP" \
            --runner "$RUNNER" --gamedata "$case_gamedata" \
            > "$FIXTURE_ROOT/c12-$variant.out" 2> "$FIXTURE_ROOT/c12-$variant.err"; then
        printf '  detail: symlinked GameData bundle (%s) was accepted\n' "$variant"; case_ok=0
    fi
    if grep -F -e "$SYMLINK_APP" "$FIXTURE_ROOT/c12-$variant.err" >/dev/null; then :; else
        printf '  detail: %s refusal does not name the bundle\n' "$variant"; case_ok=0
    fi
    if grep -F -e 'never writes into the game install' "$FIXTURE_ROOT/c12-$variant.err" >/dev/null; then :; else
        printf '  detail: %s refusal lacks the never-writes guarantee\n' "$variant"; case_ok=0
    fi
done
snapshot_tree "$SYMLINK_APP" "$AFTER_LIST"
if cmp -s "$BEFORE_LIST" "$AFTER_LIST"; then :; else
    printf '  detail: symlinked game bundle content snapshot changed:\n'
    diff "$BEFORE_LIST" "$AFTER_LIST" || true
    case_ok=0
fi
if [ "$(readlink "$SYMLINK_APP/Contents/GameData" 2>/dev/null || true)" = "$SYMLINK_GAMEDATA" ]; then :; else
    printf '  detail: Contents/GameData symlink was replaced\n'; case_ok=0
fi
for marker_path in "$SYMLINK_APP/Contents/Info.plist" \
                   "$SYMLINK_APP/Contents/MacOS/BioShockInfinite" \
                   "$SYMLINK_APP/Contents/Resources"; do
    if [ -e "$marker_path" ]; then
        printf '  detail: installer wrote %s into the fake bundle\n' "$marker_path"; case_ok=0
    fi
done
finish_case 'case12 symlinked GameData bundle refused, bundle byte-identical' "$case_ok"

# ---- Case 13: --install must refuse somebody else's .app and change nothing. ----
UNRELATED_APP="$FIXTURE_ROOT/SomeoneElses.app"
mkdir -p "$UNRELATED_APP/Contents/MacOS" "$UNRELATED_APP/Contents/Resources"
printf 'com.example.someone-else\n' > "$UNRELATED_APP/Contents/Info.plist"
printf '#!/bin/sh\nexit 0\n' > "$UNRELATED_APP/Contents/MacOS/SomeoneElses"
printf 'keep me\n' > "$UNRELATED_APP/Contents/Resources/user-data.txt"
BEFORE_LIST="$FIXTURE_ROOT/c13-before.snap"
AFTER_INSTALL_LIST="$FIXTURE_ROOT/c13-after-install.snap"
AFTER_UNINSTALL_LIST="$FIXTURE_ROOT/c13-after-uninstall.snap"
snapshot_tree "$UNRELATED_APP" "$BEFORE_LIST"
case_ok=1
if bash "$INSTALL_SH" --install --app "$UNRELATED_APP" \
        --runner "$RUNNER" --gamedata "$SYNTH_GAMEDATA" \
        > "$FIXTURE_ROOT/c13-install.out" 2> "$FIXTURE_ROOT/c13-install.err"; then
    printf '  detail: --install accepted an unrelated .app\n'; case_ok=0
fi
if grep -F -e "$UNRELATED_APP" "$FIXTURE_ROOT/c13-install.err" >/dev/null; then :; else
    printf '  detail: install refusal does not name the target path\n'; case_ok=0
fi
if grep -F -e 'will not modify an app it did not create' "$FIXTURE_ROOT/c13-install.err" >/dev/null; then :; else
    printf '  detail: install refusal lacks the ownership message\n'; case_ok=0
fi
if grep -F -e 'different --app' "$FIXTURE_ROOT/c13-install.err" >/dev/null; then :; else
    printf '  detail: install refusal does not suggest a different --app\n'; case_ok=0
fi
snapshot_tree "$UNRELATED_APP" "$AFTER_INSTALL_LIST"
if cmp -s "$BEFORE_LIST" "$AFTER_INSTALL_LIST"; then :; else
    printf '  detail: unrelated .app changed during --install:\n'
    diff "$BEFORE_LIST" "$AFTER_INSTALL_LIST" || true
    case_ok=0
fi
if bash "$INSTALL_SH" --uninstall --app "$UNRELATED_APP" \
        > "$FIXTURE_ROOT/c13-uninstall.out" 2> "$FIXTURE_ROOT/c13-uninstall.err"; then
    printf '  detail: --uninstall accepted the unrelated .app\n'; case_ok=0
fi
if grep -F -e 'not an app created by this installer' "$FIXTURE_ROOT/c13-uninstall.err" >/dev/null; then :; else
    printf '  detail: uninstall refusal lacks the ownership message\n'; case_ok=0
fi
snapshot_tree "$UNRELATED_APP" "$AFTER_UNINSTALL_LIST"
if cmp -s "$BEFORE_LIST" "$AFTER_UNINSTALL_LIST"; then :; else
    printf '  detail: unrelated .app changed during --uninstall:\n'
    diff "$BEFORE_LIST" "$AFTER_UNINSTALL_LIST" || true
    case_ok=0
fi
finish_case 'case13 --install refuses unrelated .app, byte-identical tree, uninstall still refuses' "$case_ok"

# ---- Case 14: fresh nonexistent path -> install/uninstall OK; an existing EMPTY dir is also allowed. ----
FRESH_APP="$FIXTURE_ROOT/app-fresh.app"
EMPTY_APP="$FIXTURE_ROOT/app-empty-dir.app"
case_ok=1
if bash "$INSTALL_SH" --install --app "$FRESH_APP" \
        --runner "$RUNNER" --gamedata "$SYNTH_GAMEDATA" \
        > "$FIXTURE_ROOT/c14-install.out" 2> "$FIXTURE_ROOT/c14-install.err"; then :; else
    printf '  detail: --install into a fresh nonexistent path failed\n'; case_ok=0
fi
if bash "$INSTALL_SH" --uninstall --app "$FRESH_APP" \
        > "$FIXTURE_ROOT/c14-uninstall.out" 2> "$FIXTURE_ROOT/c14-uninstall.err"; then :; else
    printf '  detail: --uninstall of the fresh app failed\n'; case_ok=0
fi
if [ ! -e "$FRESH_APP" ]; then :; else
    printf '  detail: fresh app still exists after uninstall\n'; case_ok=0
fi
mkdir -p "$EMPTY_APP"
if bash "$INSTALL_SH" --install --app "$EMPTY_APP" \
        --runner "$RUNNER" --gamedata "$SYNTH_GAMEDATA" \
        > "$FIXTURE_ROOT/c14-empty-install.out" 2> "$FIXTURE_ROOT/c14-empty-install.err"; then :; else
    printf '  detail: --install into an existing empty directory failed\n'; case_ok=0
fi
if bash "$INSTALL_SH" --uninstall --app "$EMPTY_APP" \
        > "$FIXTURE_ROOT/c14-empty-uninstall.out" 2> "$FIXTURE_ROOT/c14-empty-uninstall.err"; then :; else
    printf '  detail: --uninstall of the empty-directory install failed\n'; case_ok=0
fi
finish_case 'case14 fresh nonexistent path and existing empty directory: install/uninstall OK' "$case_ok"

# ---- Case 15: re-install over our OWN app (upgrade) is allowed. ----
UPGRADE_APP="$FIXTURE_ROOT/app-upgrade.app"
case_ok=1
if bash "$INSTALL_SH" --install --app "$UPGRADE_APP" \
        --runner "$RUNNER" --gamedata "$SYNTH_GAMEDATA" \
        > "$FIXTURE_ROOT/c15-first.out" 2> "$FIXTURE_ROOT/c15-first.err"; then :; else
    printf '  detail: initial --install for the upgrade case failed\n'; case_ok=0
fi
if bash "$INSTALL_SH" --install --app "$UPGRADE_APP" \
        --runner "$RUNNER" --gamedata "$SYNTH_GAMEDATA" \
        > "$FIXTURE_ROOT/c15-reinstall.out" 2> "$FIXTURE_ROOT/c15-reinstall.err"; then :; else
    printf '  detail: re-install over our own app was refused\n'; case_ok=0
    cat "$FIXTURE_ROOT/c15-reinstall.err" >&2
fi
if grep -F -e "INSTALLED app=$UPGRADE_APP" "$FIXTURE_ROOT/c15-reinstall.out" >/dev/null; then :; else
    printf '  detail: re-install did not report INSTALLED\n'; case_ok=0
fi
for marker_rel in Contents/Info.plist Contents/MacOS/BioShockInfinite \
                  Contents/Resources/runner Contents/Resources/manifest.sha256; do
    if [ -f "$UPGRADE_APP/$marker_rel" ]; then :; else
        printf '  detail: marker missing after re-install: %s\n' "$marker_rel"; case_ok=0
    fi
done
if bash "$INSTALL_SH" --verify --app "$UPGRADE_APP" \
        > "$FIXTURE_ROOT/c15-verify.out" 2> "$FIXTURE_ROOT/c15-verify.err"; then :; else
    printf '  detail: --verify failed after re-install\n'; case_ok=0
fi
if bash "$INSTALL_SH" --uninstall --app "$UPGRADE_APP" \
        > "$FIXTURE_ROOT/c15-uninstall.out" 2> "$FIXTURE_ROOT/c15-uninstall.err"; then :; else
    printf '  detail: --uninstall of the re-installed app failed\n'; case_ok=0
fi
finish_case 'case15 re-install over our own app allowed (upgrade)' "$case_ok"

# ---- Case 16: a FOREIGN .app carrying our bundle id and the four marker
# files, but WRONG content (empty launcher, bogus runner), must be refused by
# both --install and --uninstall. Its manifest is self-consistent on purpose:
# only a content-signature check (not names or hash agreement) can reject it. ----
FORGED_APP="$FIXTURE_ROOT/ForgedOurs.app"
mkdir -p "$FORGED_APP/Contents/MacOS" "$FORGED_APP/Contents/Resources"
cat > "$FORGED_APP/Contents/Info.plist" <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>CFBundleIdentifier</key>
  <string>local.bioshockinfinite.arm64</string>
</dict>
</plist>
PLIST
: > "$FORGED_APP/Contents/MacOS/BioShockInfinite"
printf 'bogus runner, not ours\n' > "$FORGED_APP/Contents/Resources/runner"
{
    printf '%s  %s\n' "$(hash_file "$FORGED_APP/Contents/Info.plist")" 'Contents/Info.plist'
    printf '%s  %s\n' "$(hash_file "$FORGED_APP/Contents/MacOS/BioShockInfinite")" 'Contents/MacOS/BioShockInfinite'
    printf '%s  %s\n' "$(hash_file "$FORGED_APP/Contents/Resources/runner")" 'Contents/Resources/runner'
} > "$FORGED_APP/Contents/Resources/manifest.sha256"
case_ok=1
# Sub-assertion: the forgery passes a plain manifest hash check, so hash
# agreement by itself cannot be the ownership test.
if (cd "$FORGED_APP" && shasum -a 256 -c Contents/Resources/manifest.sha256) \
        > "$FIXTURE_ROOT/c16-manifest.out" 2> "$FIXTURE_ROOT/c16-manifest.err"; then :; else
    printf '  detail: forged manifest unexpectedly failed the plain hash check\n'; case_ok=0
fi
BEFORE_LIST="$FIXTURE_ROOT/c16-before.snap"
AFTER_INSTALL_LIST="$FIXTURE_ROOT/c16-after-install.snap"
AFTER_UNINSTALL_LIST="$FIXTURE_ROOT/c16-after-uninstall.snap"
snapshot_tree "$FORGED_APP" "$BEFORE_LIST"
if bash "$INSTALL_SH" --install --app "$FORGED_APP" \
        --runner "$RUNNER" --gamedata "$SYNTH_GAMEDATA" \
        > "$FIXTURE_ROOT/c16-install.out" 2> "$FIXTURE_ROOT/c16-install.err"; then
    printf '  detail: --install accepted the forged app\n'; case_ok=0
fi
if grep -F -e "$FORGED_APP" "$FIXTURE_ROOT/c16-install.err" >/dev/null; then :; else
    printf '  detail: install refusal does not name the forged app\n'; case_ok=0
fi
if grep -F -e 'will not modify an app it did not create' "$FIXTURE_ROOT/c16-install.err" >/dev/null; then :; else
    printf '  detail: install refusal lacks the ownership message\n'; case_ok=0
fi
snapshot_tree "$FORGED_APP" "$AFTER_INSTALL_LIST"
if cmp -s "$BEFORE_LIST" "$AFTER_INSTALL_LIST"; then :; else
    printf '  detail: forged app changed during --install:\n'
    diff "$BEFORE_LIST" "$AFTER_INSTALL_LIST" || true
    case_ok=0
fi
if bash "$INSTALL_SH" --uninstall --app "$FORGED_APP" \
        > "$FIXTURE_ROOT/c16-uninstall.out" 2> "$FIXTURE_ROOT/c16-uninstall.err"; then
    printf '  detail: --uninstall deleted the forged app\n'; case_ok=0
fi
if grep -F -e 'not an app created by this installer' "$FIXTURE_ROOT/c16-uninstall.err" >/dev/null; then :; else
    printf '  detail: uninstall refusal lacks the ownership message\n'; case_ok=0
fi
if [ -d "$FORGED_APP" ]; then :; else
    printf '  detail: forged app no longer exists after --uninstall\n'; case_ok=0
fi
snapshot_tree "$FORGED_APP" "$AFTER_UNINSTALL_LIST"
if cmp -s "$BEFORE_LIST" "$AFTER_UNINSTALL_LIST"; then :; else
    printf '  detail: forged app changed during --uninstall:\n'
    diff "$BEFORE_LIST" "$AFTER_UNINSTALL_LIST" || true
    case_ok=0
fi
finish_case 'case16 forged app with our id and markers but wrong content: install/uninstall refuse, byte-identical' "$case_ok"

# ---- Case 17: a genuine COPY of our installed app (different path) is
# accepted by the same content test: install, copy, re-install the copy
# (upgrade path), then uninstall the copy. ----
COPY_SOURCE_APP="$FIXTURE_ROOT/app-copy-source.app"
COPY_TARGET_APP="$FIXTURE_ROOT/app-copy-target.app"
case_ok=1
if bash "$INSTALL_SH" --install --app "$COPY_SOURCE_APP" \
        --runner "$RUNNER" --gamedata "$SYNTH_GAMEDATA" \
        > "$FIXTURE_ROOT/c17-source.out" 2> "$FIXTURE_ROOT/c17-source.err"; then :; else
    printf '  detail: initial install for the copy case failed\n'; case_ok=0
fi
if cp -R "$COPY_SOURCE_APP" "$COPY_TARGET_APP" \
        > "$FIXTURE_ROOT/c17-copy.out" 2> "$FIXTURE_ROOT/c17-copy.err"; then :; else
    printf '  detail: could not copy our installed app\n'; case_ok=0
fi
if bash "$INSTALL_SH" --install --app "$COPY_TARGET_APP" \
        --runner "$RUNNER" --gamedata "$SYNTH_GAMEDATA" \
        > "$FIXTURE_ROOT/c17-reinstall.out" 2> "$FIXTURE_ROOT/c17-reinstall.err"; then :; else
    printf '  detail: --install refused a genuine copy (upgrade path)\n'
    cat "$FIXTURE_ROOT/c17-reinstall.err" >&2
    case_ok=0
fi
if grep -F -e "INSTALLED app=$COPY_TARGET_APP" "$FIXTURE_ROOT/c17-reinstall.out" >/dev/null; then :; else
    printf '  detail: --install on the copy did not report INSTALLED\n'; case_ok=0
fi
if bash "$INSTALL_SH" --uninstall --app "$COPY_TARGET_APP" \
        > "$FIXTURE_ROOT/c17-uninstall.out" 2> "$FIXTURE_ROOT/c17-uninstall.err"; then :; else
    printf '  detail: --uninstall refused a genuine copy\n'
    cat "$FIXTURE_ROOT/c17-uninstall.err" >&2
    case_ok=0
fi
if [ ! -e "$COPY_TARGET_APP" ]; then :; else
    printf '  detail: copied app still exists after uninstall\n'; case_ok=0
fi
finish_case 'case17 genuine copy of our app accepted by content test (install + uninstall)' "$case_ok"

# ---- Case 18: launcher defaults X86_ALARM=0 (watchdog off) without clobbering
# a caller-provided value. A FAKE runner echoes the variable: no game is started. ----
ALARM_APP="$FIXTURE_ROOT/app-alarm.app"
case_ok=1
if bash "$INSTALL_SH" --install --app "$ALARM_APP" \
        --runner "$RUNNER" --gamedata "$SYNTH_GAMEDATA" \
        > "$FIXTURE_ROOT/c18-install.out" 2> "$FIXTURE_ROOT/c18-install.err"; then :; else
    printf '  detail: --install for the X86_ALARM case failed\n'; case_ok=0
fi
ALARM_LAUNCHER="$ALARM_APP/Contents/MacOS/BioShockInfinite"
if [ -f "$ALARM_LAUNCHER" ]; then :; else
    printf '  detail: launcher missing: %s\n' "$ALARM_LAUNCHER"; case_ok=0
fi
if grep -F -e 'X86_ALARM' "$ALARM_LAUNCHER" >/dev/null 2>&1; then :; else
    printf '  detail: launcher does not mention X86_ALARM\n'; case_ok=0
fi
# Replace only the synthetic runner with a tiny echo script; no game is launched.
cat > "$ALARM_APP/Contents/Resources/runner" <<'FAKE_RUNNER'
#!/bin/sh
printf 'ALARM=%s\n' "$X86_ALARM"
FAKE_RUNNER
chmod 755 "$ALARM_APP/Contents/Resources/runner"
if env -u X86_ALARM "$ALARM_LAUNCHER" \
        > "$FIXTURE_ROOT/c18-default.out" 2> "$FIXTURE_ROOT/c18-default.err"; then :; else
    printf '  detail: launcher with X86_ALARM unset exited non-zero\n'; case_ok=0
fi
ALARM_DEFAULT=$(cat "$FIXTURE_ROOT/c18-default.out" 2>/dev/null || true)
if [ "$ALARM_DEFAULT" = "ALARM=0" ]; then :; else
    printf '  detail: unset X86_ALARM -> %s, expected ALARM=0\n' "$ALARM_DEFAULT"; case_ok=0
fi
if X86_ALARM=45 "$ALARM_LAUNCHER" \
        > "$FIXTURE_ROOT/c18-override.out" 2> "$FIXTURE_ROOT/c18-override.err"; then :; else
    printf '  detail: launcher with X86_ALARM=45 exited non-zero\n'; case_ok=0
fi
ALARM_OVERRIDE=$(cat "$FIXTURE_ROOT/c18-override.out" 2>/dev/null || true)
if [ "$ALARM_OVERRIDE" = "ALARM=45" ]; then :; else
    printf '  detail: X86_ALARM=45 -> %s, expected ALARM=45\n' "$ALARM_OVERRIDE"; case_ok=0
fi
finish_case 'case18 launcher defaults X86_ALARM=0 and preserves caller override (fake runner)' "$case_ok"

# ---- Cases 19-21: Steam-linked runner must fail loud without its dylib. ----
# Fixture linkage is controlled by an otool PATH shim: steam mode prints
# @loader_path/libsteam_api.dylib for the fixture runner, stub mode prints
# only libSystem. Fixtures live under $FIXTURE_ROOT only; no real runner is
# executed and no real Steam install is read.
make_otool_shim() {
    shim_dir="$1"
    shim_mode="$2"
    mkdir -p "$shim_dir"
    if [ "$shim_mode" = steam ]; then
        cat > "$shim_dir/otool" <<'STEAM_SHIM'
#!/bin/sh
target=""
for a in "$@"; do target="$a"; done
if [ "$#" -gt 0 ] && [ "$1" = "-L" ]; then
    case "$target" in
        *Contents/Resources/runner|*fake_runner*)
            printf '%s:\n' "$target"
            printf '\t@loader_path/libsteam_api.dylib (compatibility version 1.0.0, current version 1.0.0)\n'
            # Emit >64KB of trailing dylibs so any `| grep -q` under pipefail
            # deterministically triggers SIGPIPE (141) instead of racing.
            i=0
            while [ "$i" -lt 1500 ]; do
                printf '\t/usr/lib/libSystem.B.dylib (compatibility version 1.0.0, current version 1.0.0)\n'
                i=$((i + 1))
            done
            ;;
    esac
fi
exit 0
STEAM_SHIM
    else
        cat > "$shim_dir/otool" <<'STUB_SHIM'
#!/bin/sh
target=""
for a in "$@"; do target="$a"; done
if [ "$#" -gt 0 ] && [ "$1" = "-L" ]; then
    case "$target" in
        *Contents/Resources/runner|*fake_runner*)
            printf '%s:\n' "$target"
            printf '\t/usr/lib/libSystem.B.dylib (compatibility version 1.0.0, current version 1.0.0)\n'
            ;;
    esac
fi
exit 0
STUB_SHIM
    fi
    chmod 755 "$shim_dir/otool"
}

# ---- Case 19: Steam-linked runner, no --steam-dylib: refuse (exit 1, exact
# stderr, no success bundle / no INSTALLED report). ----
STEAM_SHIM_BIN="$FIXTURE_ROOT/c19-bin"
make_otool_shim "$STEAM_SHIM_BIN" steam
REFUSED_APP="$FIXTURE_ROOT/app-steam-refused.app"
case_ok=1
steam_status=0
PATH="$STEAM_SHIM_BIN:$PATH" bash "$INSTALL_SH" --install --app "$REFUSED_APP" \
        --runner "$RUNNER" --gamedata "$SYNTH_GAMEDATA" \
        > "$FIXTURE_ROOT/c19-install.out" 2> "$FIXTURE_ROOT/c19-install.err" || steam_status=$?
if [ "$steam_status" -eq 1 ]; then :; else
    printf '  detail: Steam-linked install without --steam-dylib exited %s, expected 1\n' "$steam_status"; case_ok=0
fi
if grep -F -e 'error: runner is linked against libsteam_api.dylib but the bundle does not ship it; refusing to create a .app that would die at dyld load. Rebuild without the Steam dylib (stub mode) or pass --steam-dylib <path>.' "$FIXTURE_ROOT/c19-install.err" >/dev/null; then :; else
    printf '  detail: refusal stderr lacks the exact refusal line:\n'
    cat "$FIXTURE_ROOT/c19-install.err" >&2
    case_ok=0
fi
if grep -F -e "INSTALLED app=$REFUSED_APP" "$FIXTURE_ROOT/c19-install.out" >/dev/null; then
    printf '  detail: refused install still reported INSTALLED\n'; case_ok=0
fi
if [ -e "$REFUSED_APP/Contents/Info.plist" ] || [ -e "$REFUSED_APP/Contents/Resources/manifest.sha256" ]; then
    printf '  detail: a complete .app bundle remains after refusal\n'; case_ok=0
fi
finish_case 'case19 Steam-linked runner without --steam-dylib refused (exit 1, exact stderr, no success bundle)' "$case_ok"

# ---- Case 20: stub-mode runner (no libsteam_api link) installs exactly as
# before: neither libsteam_api.dylib nor steam_appid.txt staged. ----
STUB_SHIM_BIN="$FIXTURE_ROOT/c20-bin"
make_otool_shim "$STUB_SHIM_BIN" stub
STUB_APP="$FIXTURE_ROOT/app-stub-mode.app"
case_ok=1
if PATH="$STUB_SHIM_BIN:$PATH" bash "$INSTALL_SH" --install --app "$STUB_APP" \
        --runner "$RUNNER" --gamedata "$SYNTH_GAMEDATA" \
        > "$FIXTURE_ROOT/c20-install.out" 2> "$FIXTURE_ROOT/c20-install.err"; then :; else
    printf '  detail: stub-mode install failed\n'
    cat "$FIXTURE_ROOT/c20-install.err" >&2
    case_ok=0
fi
if [ -d "$STUB_APP" ]; then
    snapshot_tree "$STUB_APP" "$FIXTURE_ROOT/c20-after.snap"
    if grep -F -e 'libsteam_api.dylib' -e 'steam_appid.txt' "$FIXTURE_ROOT/c20-after.snap" >/dev/null; then
        printf '  detail: stub-mode bundle snapshot names a Steam file:\n'
        grep -F -e 'libsteam_api.dylib' -e 'steam_appid.txt' "$FIXTURE_ROOT/c20-after.snap" || true
        case_ok=0
    fi
else
    printf '  detail: stub-mode bundle missing after install\n'; case_ok=0
fi
if [ -e "$STUB_APP/Contents/Resources/libsteam_api.dylib" ] || [ -e "$STUB_APP/Contents/Resources/steam_appid.txt" ]; then
    printf '  detail: stub-mode bundle contains a staged Steam file\n'; case_ok=0
fi
finish_case 'case20 stub-mode runner installs clean, no dylib or appid staged' "$case_ok"

# ---- Case 21: --steam-dylib <fixture> stages the dylib byte-identical and
# steam_appid.txt containing exactly 8870 plus newline. The fixture is a
# synthetic text file, never a shipped Valve binary. ----
STAGED_SHIM_BIN="$FIXTURE_ROOT/c21-bin"
make_otool_shim "$STAGED_SHIM_BIN" steam
FAKE_STEAM_LIB="$FIXTURE_ROOT/fake-libsteam_api.dylib"
printf 'fake libsteam_api.dylib fixture (not a Valve binary)\n' > "$FAKE_STEAM_LIB"
STAGED_APP="$FIXTURE_ROOT/app-steam-staged.app"
case_ok=1
if PATH="$STAGED_SHIM_BIN:$PATH" bash "$INSTALL_SH" --install --app "$STAGED_APP" \
        --runner "$RUNNER" --gamedata "$SYNTH_GAMEDATA" \
        --steam-dylib "$FAKE_STEAM_LIB" \
        > "$FIXTURE_ROOT/c21-install.out" 2> "$FIXTURE_ROOT/c21-install.err"; then :; else
    printf '  detail: staged install with --steam-dylib failed\n'
    cat "$FIXTURE_ROOT/c21-install.err" >&2
    case_ok=0
fi
if cmp -s "$FAKE_STEAM_LIB" "$STAGED_APP/Contents/Resources/libsteam_api.dylib"; then :; else
    printf '  detail: staged libsteam_api.dylib missing or not byte-identical\n'; case_ok=0
fi
printf '8870\n' > "$FIXTURE_ROOT/c21-expected-appid.txt"
if cmp -s "$FIXTURE_ROOT/c21-expected-appid.txt" "$STAGED_APP/Contents/Resources/steam_appid.txt"; then :; else
    printf '  detail: steam_appid.txt is [%s], expected exactly 8870 plus newline\n' "$(cat "$STAGED_APP/Contents/Resources/steam_appid.txt" 2>/dev/null || true)"; case_ok=0
fi
finish_case 'case21 --steam-dylib stages dylib byte-identical and steam_appid.txt exactly 8870' "$case_ok"

printf 'SUMMARY: %s cases, %s passed, %s failed, %s skipped\n' \
    "$CASES_TOTAL" "$((CASES_TOTAL - CASES_FAILED - CASES_SKIPPED))" \
    "$CASES_FAILED" "$CASES_SKIPPED"
if [ "$CASES_FAILED" -ne 0 ]; then exit 1; fi
if [ "$CASES_SKIPPED" -ne 0 ]; then exit 77; fi  # ctest SKIP_RETURN_CODE
exit 0

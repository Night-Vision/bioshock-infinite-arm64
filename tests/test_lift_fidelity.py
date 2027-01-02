#!/usr/bin/env python3
"""Contract tests for tools/lift_fidelity.py (Task 1, lifter-accuracy audit).

Runs under pytest, and standalone via `python3 tests/test_lift_fidelity.py`
(this checkout has no pytest module installed).
"""
import pathlib
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
TOOL = ROOT / "tools" / "lift_fidelity.py"
TARGET = "0x007fb4e4"  # UGameEngine::Init


def run_tool(address):
    return subprocess.run(
        [sys.executable, str(TOOL), "--fn", address],
        cwd=ROOT, text=True, capture_output=True,
    )


def test_known_good_function_reports_match():
    result = run_tool(TARGET)
    output = result.stdout + result.stderr
    assert result.returncode == 0, output
    summary = next((line for line in result.stdout.splitlines()
                    if line.startswith("SUMMARY ")), "")
    assert "mismatch=0" in summary, output
    assert "truncated=0" in summary, output


def test_missing_function_reports_error():
    result = run_tool("0xdeadbeef")
    output = result.stdout + result.stderr
    assert result.returncode != 0, output
    assert "ERROR function not found" in output, output


def test_retargeted_call_is_detected():
    """A wrong immediate in the shard must not be reported as a match."""
    sys.path.insert(0, str(ROOT / "tools"))
    import lift_fidelity as fidelity  # noqa: E402

    address = int(TARGET, 16)
    original = fidelity.orig_targets(address)
    lifted_sites, truncated = fidelity.lifted_targets(address)
    assert lifted_sites, "no lifted call sites found"
    mangled = [
        fidelity.LiftedSite(site_addr,
                            "0xdeadbeef" if index == 0 else target, line)
        for index, (site_addr, target, line) in enumerate(lifted_sites)
    ]
    _rows, counts = fidelity.compare(original, mangled, truncated)
    assert counts["mismatch"] >= 1


def test_truncation_marker_fails_the_check():
    """A lift-time TRUNCATED line must make the tool exit non-zero."""
    import tempfile  # noqa: E402

    with tempfile.TemporaryDirectory() as temporary_directory:
        log = pathlib.Path(temporary_directory) / "lift.log"
        log.write_text("[lift] TRUNCATED 0x007fb4e4: no terminator in 5 "
                       "instructions (size 442)\n")
        result = subprocess.run(
            [sys.executable, str(TOOL), "--fn", TARGET, "--lift-log", str(log)],
            cwd=ROOT, text=True, capture_output=True,
        )
    output = result.stdout + result.stderr
    assert result.returncode != 0, output
    assert "truncated=1" in result.stdout, output


def run_boot_path(*extra):
    """Run the boot-path BFS mode with optional CLI overrides."""
    return subprocess.run(
        [sys.executable, str(TOOL), "--from", TARGET, "--depth", "1"] + list(extra),
        cwd=ROOT, text=True, capture_output=True,
    )


def test_boot_path_lists_root_without_synthetic_mismatch():
    """--from must BFS the original calls and report the root by name."""
    result = run_boot_path()
    output = result.stdout + result.stderr
    assert result.returncode == 0, output
    root_line = next((line for line in result.stdout.splitlines()
                      if line.startswith("fn=" + TARGET + " ")), "")
    assert "name=UGameEngine::Init" in root_line, output
    assert "sites=11 match=11 mismatch=0 truncated=0 lifted=yes" in root_line, output
    verdict = next((line for line in result.stdout.splitlines()
                    if line.startswith("BOOT-PATH ")), "")
    assert "MISMATCH=0" in verdict and "NOLIFT=0" in verdict, output
    assert "ALIASED=2" in verdict, output
    assert "NODES=11" in verdict and "CAPPED=no" in verdict, output


def test_boot_path_fails_on_synthetic_mismatch_fixture():
    """A wrong immediate in a temporary shard fixture must fail the BFS run."""
    import tempfile  # noqa: E402

    with tempfile.TemporaryDirectory() as temporary_directory:
        shard_dir = pathlib.Path(temporary_directory)
        (shard_dir / "x86_shard_000.c").write_text(
            "void x86_sub_007fb4e4(X86Cpu* cpu) {\n"
            "    MEM32(cpu->esp) = 0x007fb512u;\n"
            "    x86_call(cpu, 0xdeadbeefu);\n"
            "}\n"
        )
        result = run_boot_path("--shard-dir", str(shard_dir))
    output = result.stdout + result.stderr
    assert result.returncode != 0, output
    root_line = next((line for line in result.stdout.splitlines()
                      if line.startswith("fn=" + TARGET + " ")), "")
    assert "name=UGameEngine::Init" in root_line, output
    assert "mismatch=" in root_line and "mismatch=0 " not in root_line + " ", output
    verdict = next((line for line in result.stdout.splitlines()
                    if line.startswith("BOOT-PATH ")), "")
    assert "MISMATCH=" in verdict and "MISMATCH=0 " not in verdict + " ", output


def test_objdump_byte_parser_stops_before_mnemonic():
    """'calll' must not leak 'ca' into the parsed instruction bytes."""
    sys.path.insert(0, str(ROOT / "tools"))
    import lift_fidelity as fidelity  # noqa: E402

    # 0x00855c72 is a five-byte calll inside a depth-3 boot function; the
    # mnemonic begins with hex-looking characters that a loose regex eats.
    actual = fidelity.objdump_instruction_bytes(fidelity.L.DEFAULT_BIN,
                                                0x00855c72, 5)
    assert actual == ["e8", "d9", "a3", "b9", "00"], actual


def test_boot_path_resolves_registered_stubs_as_aliases():
    """The depth-3 boot path must not report registry aliases as NOLIFT."""
    result = subprocess.run(
        [sys.executable, str(TOOL), "--from", TARGET, "--depth", "3"],
        cwd=ROOT, text=True, capture_output=True,
    )
    output = result.stdout + result.stderr
    assert result.returncode == 0, output
    verdict = next((line for line in result.stdout.splitlines()
                    if line.startswith("BOOT-PATH ")), "")
    assert "MISMATCH=0" in verdict and "NOLIFT=0" in verdict, output
    assert "ALIASED=47" in verdict, output
    alias_line = next((line for line in result.stdout.splitlines()
                       if line.startswith("fn=0x013f488c ")), "")
    assert "lifted=yes alias=x86_sub_00892798" in alias_line, output


def test_unregistered_address_reports_lifted_no():
    """Only an address absent from both bodies and registries is NOLIFT."""
    import argparse  # noqa: E402

    sys.path.insert(0, str(ROOT / "tools"))
    import lift_fidelity as fidelity  # noqa: E402

    args = argparse.Namespace(bin=None, size_map=None, shard_dir=None,
                              lift_log=None, timeout=600, max_nodes=300)
    assert fidelity.registered_alias(0xdeadbeef, args) is None
    record, _callees = fidelity.audit_function(0xdeadbeef, args)
    assert record["lifted"] is False and record["aliased"] is False, record
    assert record["alias"] is None, record

    # With the registry hidden, the same boot graph must fail the exit gate.
    import contextlib  # noqa: E402
    import io  # noqa: E402

    original_resolver = fidelity.registered_alias
    captured = io.StringIO()
    try:
        fidelity.registered_alias = lambda address, options: None
        boot_args = argparse.Namespace(
            from_address=TARGET, depth=1, max_nodes=300, timeout=600,
            bin=None, size_map=None, shard_dir=None, lift_log=None)
        with contextlib.redirect_stdout(captured):
            exit_code = fidelity.run_boot_path(boot_args)
    finally:
        fidelity.registered_alias = original_resolver
    assert exit_code == 1, exit_code
    assert "NOLIFT=2" in captured.getvalue(), captured.getvalue()


def test_boot_graph_cap_is_reported():
    """A bounded walk must say CAPPED=yes instead of silently truncating."""
    result = subprocess.run(
        [sys.executable, str(TOOL), "--from", TARGET, "--depth", "3",
         "--max-nodes", "5"],
        cwd=ROOT, text=True, capture_output=True,
    )
    output = result.stdout + result.stderr
    verdict = next((line for line in result.stdout.splitlines()
                    if line.startswith("BOOT-PATH ")), "")
    assert "CAPPED=yes" in verdict and "NODES=5" in verdict, output


def test_four_digit_shard_function_is_located():
    """Functions in x86_shard_1000.c and beyond must be visible to --fn."""
    result = subprocess.run(
        [sys.executable, str(TOOL), "--fn", "0x00da140e"],
        cwd=ROOT, text=True, capture_output=True,
    )
    output = result.stdout + result.stderr
    assert result.returncode == 0, output
    assert "ERROR function not found" not in output, output
    assert "SUMMARY sites=" in result.stdout, output
    sys.path.insert(0, str(ROOT / "tools"))
    import lift_fidelity as fidelity  # noqa: E402

    path, _body = fidelity._find_shard_body(0x00da140e)
    assert path.name == "x86_shard_1000.c", path
    assert len(path.stem.split("_")[-1]) == 4, path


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
    sys.exit(1 if failures else 0)

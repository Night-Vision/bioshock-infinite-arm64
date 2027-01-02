#!/usr/bin/env python3
"""Audit thunk registrations against the binary's indirect symbol table.

Ground truth: build/import_map.tsv (otool -Iv, see build/gen_import_map.py).

Policy:
  * a hand-written *specific* thunk (thunk_/gen_ name with real tokens) must share a distinctive
    token with the import name at that address, unless listed in INTENTIONAL_ALIASES;
  * a *generic* shim (thunk_ret0 / thunk_ret1 / ...) is allowed only for imports in SHIMMED_FAMILIES
    (documented no-op/constant answers), so a new accidental generic binding still fails.
"""
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent

INTENTIONAL_ALIASES = {
    (0x01404c90, "thunk_terminate"): "std::terminate",
    (0x01404c2a, "thunk_std_string_M_mutate"): "std::string::_M_mutate wrapper",
    (0x01404bdc, "thunk_wstring_ctor_cstr"): "std::wstring ctor",
    (0x01404be2, "thunk_wstring_ctor_copy"): "std::wstring copy ctor",
    (0x01404b8e, "thunk_wstring_compare"): "std::wstring::compare",
    (0x013f0068, "thunk_errno_ptr"): "returns the address of errno",
    (0x013f0026, "thunk_OSAtomicAdd32Barrier"): "same atomic add semantics, barrier is stricter",
    (0x013ecfb4, "thunk_AUGraphClose"): "AUGraph driven directly by audio_coreaudio.c",
    (0x013ecf7e, "thunk_AUGraphNoErr"): "AUGraph driven directly by audio_coreaudio.c",
    (0x013ecf8a, "thunk_AUGraphNoErr"): "AUGraph driven directly by audio_coreaudio.c",
    (0x013ecf96, "thunk_AUGraphNoErr"): "AUGraph driven directly by audio_coreaudio.c",
    (0x013efed6, "thunk_glRenderbufferStorageMS_3dp"): "BS_3DPROBE renderbuffer-storage census wrapper",
    (0x013efedc, "thunk_glRenderbufferStorageMSEXT_3dp"): "BS_3DPROBE EXT variant census wrapper",
    (0x013efb64, "thunk_glBindFramebuffer_fboc"): "BS_3DPROBE bind census wrapper (forwards, dc26c11)",
    (0x013efd80, "thunk_glFramebufferTexture2D_fbatt"): "BS_FBOATT attachment census wrapper",
    (0x013efd74, "thunk_glFramebufferRenderbuffer_fbatt"): "BS_FBOATT attachment census wrapper",
    (0x013efb64, "thunk_glBindFramebuffer_fbatt"): "BS_FBOATT bind wrapper, env-gated override of fboc",
    # Ticket 04 Part B: Tier 1 short-token / mangled libstdc++ thunks
    (0x013f0020, "thunk_CC_MD5"): "CommonCrypto MD5 digest wrapper",
    (0x01404b88, "thunk_wstring_find"): "std::wstring::find",
    (0x01404bb8, "thunk_wstring_M_leak_hard"): "std::wstring::_M_leak_hard",
    (0x01404bbe, "thunk_wstring_end"): "std::wstring::end",
    (0x01404bca, "thunk_wstring_resize"): "std::wstring::resize",
    (0x01404bd0, "thunk_wstring_replace"): "std::wstring::replace",
    (0x01404bd6, "thunk_wstring_M_mutate"): "std::wstring::_M_mutate",
    (0x01404be8, "thunk_wstring_dtor"): "std::wstring::~basic_string",
    (0x01404bee, "thunk_std_string_M_leak_hard"): "std::string::_M_leak_hard",
    (0x01404bfa, "thunk_std_string_erase"): "std::string::erase",
    (0x01404c1e, "thunk_std_string_replace_char"): "std::string::replace(pos,n1,n2,c)",
    (0x01404c7e, "thunk_std_throw_length_error"): "std::__throw_length_error",
}

# Documented no-op shims: (regex on the import name, reason)
SHIMMED_FAMILIES = [
    (r"^_SetWindow[A-Za-z]*$", "window setters are host-managed"),
    (r"^_ShowWindow$", "window visibility is host-managed"),
    (r"^_SelectWindow$|^_GetNextWindow$|^_IsWindowVisible$", "single host window"),
    (r"^_Steam[A-Za-z_]*$", "Steam interfaces return inert pointers"),
    (r"^_AudioDevice[A-Za-z]*$|^_AudioObject[A-Za-z]*$|^_AudioUnit[A-Za-z]*$",
     "CoreAudio property writes are host-managed"),
    (r"^_pthread_(attr|mutexattr)_[A-Za-z]*(?:\$UNIX2003)?$",
     "thread/attr attributes are accepted and ignored"),
    (r"^_pthread_cond_(init|destroy)", "cond objects are opaque host handles"),
    (r"^_pthread_mutex_trylock$", "trylock handled by the real mutex thunk"),
    (r"^_IO[A-Za-z]*$|^_CGDisplay[A-Za-z]*$", "IOKit/display enumeration not modelled"),
    (r"^_gl(Hint|ActiveStencilFaceEXT|AlphaFunc|Begin|End|BindProgramARB|BufferParameteriAPPLE|"
     r"ClampColorARB|ClipPlane|ColorMaterial|DeleteFencesAPPLE|DeleteProgramsARB|"
     r"FinishObjectAPPLE|Fogf|GenFencesAPPLE|GenProgramsARB|GetCompressedTexImageARB|"
     r"GetUniformBufferSizeEXT|Light[A-Za-z]*|LoadIdentity|LoadMatrixf|Material[A-Za-z]*|"
     r"MatrixMode|PopMatrix|PushMatrix|ProgramStringARB|SetFenceAPPLE|ShadeModel|"
     r"TestFenceAPPLE|TexCoord2f|TexEnvf|UniformBufferEXT|Vertex2f)$",
     "legacy fixed-function / APPLE fence / ARB asm program GL no-op on GL 4.1 Core"),
    (r"^_CGL(Destroy|IsEnabled|SetOption)[A-Za-z]*$", "inert CGL handles/options"),
    (r"^___cxa_(atexit|begin_catch|call_unexpected|end_catch|rethrow)$",
     "C++ exception/atexit runtime shim"),
    (r"^__ZNSt8ios_base4InitC1Ev$", "iostream init is a no-op"),
    (r"^_fprintf$", "guest stream output is dropped"),
    (r"^_FS[A-Za-z]*$|^_PB(Read|Write)ForkAsync$", "legacy Carbon File Manager APIs"),
    (r"^_Bink[A-Za-z]*$", "Bink video is not used for the boot path"),
    (r"^_AutoSizeDialog$|^_GetDialogWindow$|^_GetStandardAlertDefaultParams$|^_RunStandardAlert$",
     "modal dialogs are not modelled"),
    (r"^___error$", "errno is provided directly"),
    (r"^_GetWindowEventTarget$", "single host window event target"),
    (r"^_CG(Rect|Context|Image|AffineTransform|AcquireDisplayFadeReservation|"
     r"ReleaseDisplayFadeReservation|GetOnlineDisplayList)[A-Za-z]*$",
     "CoreGraphics 2D/display shim (SDL2 manages window & presentation)"),
    (r"^_CF[A-Za-z]*$|^_SCDynamicStore[A-Za-z]*$",
     "CoreFoundation/CFNetwork/SystemConfiguration auxiliary shim"),
    (r"^_(HI|TXN|LMGetKey)[A-Za-z]*$|^_(CopyWindowTitleAsCFString|CreateNibReferenceWithCFBundle|"
     r"CreateWindowFromNib|DisposeNibReference|GetControl[A-Za-z]*|GetCurrentEventLoop|"
     r"GetEventRetainCount|InstallEventLoopTimer|InvalWindowRect|IsMenuBarVisible|"
     r"ProcessHICommand|QuitAppModalLoopForWindow|RemoveEventLoopTimer|"
     r"RunAppModalLoopForWindow|SetControl[A-Za-z]*|GetCurrentProcess|GetFrontProcess|"
     r"GetProcessInformation|GetProcessPID|SameProcess|CSCopyUserName|DisposeHandle|"
     r"DurationToNanoseconds|FindNextComponent|GetIntlResource|HLock|HUnlock|"
     r"LSOpenCFURLRef|ReleaseResource|UTType[A-Za-z]*|UpdateSystemActivity)$",
     "legacy Carbon/HIToolbox/CoreServices UI & resource shim"),
    (r"^_(CallMeWhen|CancelCallBack|DisposeMovie|GetMovie[A-Za-z]*|GoToBeginningOfMovie|"
     r"GoToEndOfMovie|IsMovieDone|MoviesTask|NewCallBack|PrerollMovie|SetMovie[A-Za-z]*|StopMovie)$",
     "legacy 32-bit QuickTime movie shim"),
    (r"^_(NSLog|NSSearchPathForDirectoriesInDomains|NSTemporaryDirectory|NSApplicationLoad|"
     r"NSApplicationMain|objc_[A-Za-z_]*|_Block_object_(assign|dispose)|_Unwind_Resume|_setjmp)$",
     "Cocoa/ObjC/Blocks/unwind auxiliary shim"),
    (r"^__ZNSbIw.*_Rep10_M_destroy.*$", "std::wstring storage destroy"),
]

GENERIC = {"thunk_ret0", "thunk_ret1", "thunk_ret", "thunk_nop", "thunk_noop", "thunk_zero"}


def load_import_map():
    mapping = {}
    for line in (ROOT / "build/import_map.tsv").read_text().splitlines():
        addr, name = line.split("\t")
        mapping[int(addr, 16)] = name
    return mapping


def load_registrations():
    regs = []
    for fname in ("src/recomp/thunk_bridge.c", "src/recomp/thunk_table_gen.c", "src/recomp/thunk_coverage.c"):
        path = ROOT / fname
        if not path.exists():
            continue
        for m in re.finditer(r"recomp_register\(0x([0-9a-f]+)u,\s*\(void\*\)(\w+)\)", path.read_text()):
            fn = m.group(2)
            if fn.startswith("stub_"):
                continue
            regs.append((int(m.group(1), 16), fn, fname))
    return regs


def load_all_wired_addresses():
    wired = set()
    for fname in ("src/recomp/thunk_bridge.c", "src/recomp/thunk_table_gen.c", "src/recomp/thunk_coverage.c"):
        path = ROOT / fname
        if not path.exists():
            continue
        for m in re.finditer(r"recomp_register\s*\(\s*0x([0-9a-fA-F]+)u?\s*,\s*([^;]+)\)", path.read_text()):
            rhs = m.group(2).strip()
            if re.match(r"\(void\s*\*\)\s*stub_\d+", rhs):
                continue
            wired.add(int(m.group(1), 16))
    abi_path = ROOT / "src/recomp/x86_thunk_abi.c"
    if abi_path.exists():
        for m in re.finditer(r"case\s+0x([0-9a-fA-F]+)u?\s*:", abi_path.read_text()):
            wired.add(int(m.group(1), 16))
    return wired


def tokens(name):
    parts = re.split(r"[^A-Za-z0-9]+", name.lower())
    stop = {"thunk", "recomp", "cond", "barrier", "pixel", "format", "description", "info", "param"}
    return {p for p in parts if len(p) > 3 and p not in stop}


def shim_family_reason(import_name):
    for pattern, reason in SHIMMED_FAMILIES:
        if re.search(pattern, import_name):
            return reason
    return None


def audit():
    imports = load_import_map()
    problems = []
    for addr, fn, fname in load_registrations():
        import_name = imports.get(addr)
        if import_name is None or addr >= 0x01a00000:
            continue
        if (addr, fn) in INTENTIONAL_ALIASES:
            continue
        if fn in GENERIC:
            if shim_family_reason(import_name) is None:
                problems.append((addr, import_name, fn, "undocumented generic shim"))
            continue
        if not (tokens(fn) & tokens(import_name)):
            problems.append((addr, import_name, fn, "name mismatch"))
    return problems


def audit_coverage():
    gen_txt = (ROOT / "src/recomp/thunk_table_gen.c").read_text()
    entries = re.findall(r'\{\s*0x([0-9a-fA-F]+)u?,\s*"([^"]+)"', gen_txt)
    callable_stubs = [(int(a, 16), n) for a, n in entries if int(a, 16) < 0x01a00000]
    wired = load_all_wired_addresses()
    unwired = [(a, n) for a, n in callable_stubs if a not in wired]
    return len(callable_stubs), unwired


def main():
    problems = audit()
    total, unwired = audit_coverage()
    covered = total - len(unwired)
    pct = (100.0 * covered / total) if total else 100.0
    print("audited hand-written registrations; problems: %d" % len(problems))
    print("callable import coverage: %d/%d (%.1f%%, %d unwired)" % (covered, total, pct, len(unwired)))
    for addr, import_name, fn, why in problems:
        print("  0x%08x  import=%-42s thunk=%-34s %s" % (addr, import_name, fn, why))
    for addr, import_name in unwired[:20]:
        print("  0x%08x  UNWIRED import=%s" % (addr, import_name))
    return 1 if (problems or unwired) else 0


if __name__ == "__main__":
    sys.exit(main())

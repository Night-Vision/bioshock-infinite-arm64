#!/usr/bin/env python3
"""Contract test for display resolution enumeration and graphics settings linkage."""
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
BRIDGE = (ROOT / "src/recomp/thunk_bridge.c").read_text(encoding="utf-8")
GL_SDL = (ROOT / "src/platform/gl_context_sdl2.c").read_text(encoding="utf-8")

REQUIRED_REGISTRATIONS = {
    "0x013ef750u": "thunk_CGDisplayAvailableModes",
    "0x013ef756u": "thunk_CGDisplayBestModeForParametersAndRefreshRate",
    "0x013ef762u": "thunk_CGDisplayCopyAllDisplayModes",
    "0x013ef768u": "thunk_CGDisplayCurrentMode",
    "0x013ef78cu": "thunk_CGDisplayModeCopyPixelEncoding",
    "0x013ef792u": "thunk_CGDisplayModeGetHeight",
    "0x013ef798u": "thunk_CGDisplayModeGetIOFlags",
    "0x013ef79eu": "thunk_CGDisplayModeGetRefreshRate",
    "0x013ef7a4u": "thunk_CGDisplayModeGetWidth",
    "0x013ef7b6u": "thunk_CGDisplaySwitchToMode",
    "0x013ef828u": "thunk_CGReleaseAllDisplays",
    "0x013ef7c2u": "thunk_CGGetDisplayTransferByTable",
    "0x013ef834u": "thunk_CGSetDisplayTransferByTable",
    "0x01404e64u": "thunk_CFNumberGetValue",
    "0x013efdf2u": "thunk_glGetFloatv",
    "0x013efdc8u": "thunk_glGenSamplers",
    "0x013efb7cu": "thunk_glBindSampler",
    "0x013efef4u": "thunk_glSamplerParameteri",
    "0x013efee8u": "thunk_glSamplerParameterf",
    "0x013efeeeu": "thunk_glSamplerParameterfv",
    "0x013eff6cu": "thunk_glTexParameterfv",
    "0x013eff78u": "thunk_glTexParameteriv",
    "0x013efed0u": "thunk_glRenderbufferStorageEXT",
    "0x013efed6u": "thunk_glRenderbufferStorageMultisample",
    "0x013efedcu": "thunk_glRenderbufferStorageMultisampleEXT",
    "0x013eff5au": "thunk_glTexImage2DMultisample",
    "0x013efbbeu": "thunk_glBlitFramebufferEXT",
}


def main() -> int:
    errors = []

    for vma, fn in REQUIRED_REGISTRATIONS.items():
        pat = rf"recomp_register\(\s*{re.escape(vma)}\s*,\s*\(void\*\){re.escape(fn)}\s*\)"
        if not re.search(pat, BRIDGE):
            errors.append(f"missing registration: {vma} -> {fn}")

    if re.search(r"recomp_register\(\s*0x013ef762u\s*,\s*\(void\*\)thunk_ret0\s*\)", BRIDGE):
        errors.append("CGDisplayCopyAllDisplayModes (0x013ef762u) is still registered to thunk_ret0")

    # Verify CGDisplayModeGetRefreshRate pushes x87 st(0)
    m = re.search(r"thunk_CGDisplayModeGetRefreshRate\([^)]*\)\s*\{(.*?)\n\}", BRIDGE, re.S)
    if not m or "x86_push_st0_result" not in m.group(1):
        errors.append("thunk_CGDisplayModeGetRefreshRate must push double result via x86_push_st0_result")

    # Verify CGLSetParameter handles VSync (0xde) and backing size (0x130)
    m = re.search(r"thunk_CGLSetParameter\([^)]*\)\s*\{(.*?)\n\}", BRIDGE, re.S)
    if not m or "0xdeu" not in m.group(1) or (
        "bs_gfx_set_swap_interval" not in m.group(1)
        and "bs_gl_set_swap_interval" not in m.group(1)
    ):
        errors.append("thunk_CGLSetParameter must wire kCGLCPSwapInterval (0xdeu) to bs_gfx_set_swap_interval")
    if not m or "0x130u" not in m.group(1) or "bs_request_window_resize" not in m.group(1):
        errors.append("thunk_CGLSetParameter must wire kCGLCPSurfaceBackingSize (0x130u) to bs_request_window_resize")

    # Verify SetWindowBounds preserves fullscreen when CGDisplaySwitchToMode entered fullscreen
    m = re.search(r"thunk_SetWindowBounds\([^)]*\)\s*\{(.*?)\n\}", BRIDGE, re.S)
    if not m or "bs_request_window_resize" not in m.group(1):
        errors.append("thunk_SetWindowBounds must call bs_request_window_resize")
    if not m or "g_disp_fullscreen_mode" not in m.group(1):
        errors.append("thunk_SetWindowBounds must preserve fullscreen when g_disp_fullscreen_mode is active")
    if "bs_apply_pending_window();" not in BRIDGE:
        errors.append("thunk_ReceiveNextEvent must call bs_apply_pending_window()")

    # Verify CreateNewWindow applies initial window bounds instead of staying at 1280x720
    m = re.search(r"thunk_CreateNewWindow\([^)]*\)\s*\{(.*?)\n\}", BRIDGE, re.S)
    if not m or "bs_request_window_resize" not in m.group(1):
        errors.append("thunk_CreateNewWindow must apply initial bounds via bs_request_window_resize")

    # Verify CGDisplayCurrentMode caches real desktop mode and does not overwrite with windowed size
    m = re.search(r"thunk_CGDisplayCurrentMode\([^)]*\)\s*\{(.*?)\n\}", BRIDGE, re.S)
    if not m or "SDL_GetDesktopDisplayMode" not in m.group(1) or "g_disp_desktop_mode_h" not in m.group(1):
        errors.append("thunk_CGDisplayCurrentMode must query SDL_GetDesktopDisplayMode and cache g_disp_desktop_mode_h")
    if m and "SDL_GetWindowSize" in m.group(1):
        errors.append("thunk_CGDisplayCurrentMode must not overwrite desktop mode with windowed SDL_GetWindowSize")

    # Verify CGDisplaySwitchToMode exits fullscreen when restoring saved desktop mode
    m = re.search(r"thunk_CGDisplaySwitchToMode\([^)]*\)\s*\{(.*?)\n\}", BRIDGE, re.S)
    if not m or "g_disp_desktop_mode_h" not in m.group(1) or "bs_request_window_resize(0, 0, 0)" not in m.group(1):
        errors.append("thunk_CGDisplaySwitchToMode must exit fullscreen when restoring g_disp_desktop_mode_h")

    # Verify XGame/Config INI writes never alias into GameData and create missing config dir
    m = re.search(r"thunk_FSOpenFork\([^)]*\)\s*\{(.*?)\n\}", BRIDGE, re.S)
    if not m or "bs_is_user_config_path" not in m.group(1) or "bs_ensure_user_config_dir" not in m.group(1):
        errors.append("thunk_FSOpenFork must protect user config writes from GameData aliasing and ensure config dir")
    m = re.search(r"thunk_FSPathMakeRef\([^)]*\)\s*\{(.*?)\n\}", BRIDGE, re.S)
    if not m or "bs_is_user_config_path" not in m.group(1):
        errors.append("thunk_FSPathMakeRef must exclude user config paths from negative caching")

    # Verify CFDictionaryGetValue resolves guest __CFConstantString keys
    m = re.search(r"thunk_CFDictionaryGetValue\([^)]*\)\s*\{(.*?)\n\}", BRIDGE, re.S)
    if not m or "bs_cfstring_resolve" not in m.group(1):
        errors.append("thunk_CFDictionaryGetValue must resolve guest CFString keys via bs_cfstring_resolve")

    # Verify CFNumberGetValue maps 32-bit Darwin Long/CFIndex/CGFloat to 4 bytes
    m = re.search(r"thunk_CFNumberGetValue\([^)]*\)\s*\{(.*?)\n\}", BRIDGE, re.S)
    if not m or "case 10:" not in m.group(1) or "kCFNumberSInt32Type" not in m.group(1):
        errors.append("thunk_CFNumberGetValue must map 32-bit Darwin kCFNumberLongType (10) to 4-byte SInt32")

    # Verify BS_GFX_PROBE is env-gated and default OFF
    if 'getenv("BS_GFX_PROBE")' not in BRIDGE:
        errors.append("BS_GFX_PROBE must be env-gated")

    # Verify gl_context_sdl2.c disables software spin limiter when VSync is active (unless BS_TARGET_FPS set)
    if 'getenv("BS_TARGET_FPS")' not in GL_SDL or "g_target_fps = want ? 0 : 60;" not in GL_SDL:
        errors.append("bs_gl_set_swap_interval must coordinate g_target_fps with VSync state")

    if errors:
        for e in errors:
            print(f"FAIL: {e}", file=sys.stderr)
        return 1
    print(f"PASS: all {len(REQUIRED_REGISTRATIONS)} display/graphics registrations and linkage contracts verified")
    return 0


if __name__ == "__main__":
    sys.exit(main())

#!/usr/bin/env python3
"""Contract test for mouse click crash fix and Carbon/CoreGraphics mouse linking thunks."""
import pathlib

ROOT = pathlib.Path(__file__).resolve().parent.parent
SHARD = ROOT / "src" / "recomp" / "x86_shards" / "x86_shard_1197.c"
BRIDGE = ROOT / "src" / "recomp" / "thunk_bridge.c"

bridge_txt = BRIDGE.read_text()

fails = []

if SHARD.exists():
    shard_txt = SHARD.read_text()
    if "goto L_0101955a;" in shard_txt:
        fails.append("x86_shard_1197.c still contains truncated 'goto L_0101955a;'")

    if ("x86_sub_0101955a(cpu);\n    return;" not in shard_txt
            and "x86_call(cpu, 0x0101955au);\n    return;" not in shard_txt):
        fails.append("x86_shard_1197.c missing tail call to 0x0101955a")

for sym, vma in [
    ("thunk_HIViewGetFrame", "0x013ef570u"),
    ("thunk_HIViewGetBounds", "0x013ef56au"),
    ("thunk_CGRectContainsPoint", "0x013ef7f2u"),
    ("thunk_CGSetLocalEventsSuppressionInterval", "0x013ef83au"),
    ("thunk_RemoveEventHandler", "0x013ef62au"),
    ("thunk_CallNextEventHandler", "0x013ef450u"),
    ("thunk_CGDisplayBounds", "0x013ef75cu"),
    ("thunk_SetWindowProperty", "0x013ef684u"),
    ("thunk_GetWindowProperty", "0x013ef522u"),
    ("thunk_FrontNonFloatingWindow", "0x013ef48cu"),
    ("thunk_GetCurrentEventTime", "0x013ef4c2u"),
]:
    if sym not in bridge_txt:
        fails.append(f"thunk_bridge.c missing {sym}")
    if f"recomp_register({vma}, (void*){sym})" not in bridge_txt:
        fails.append(f"thunk_bridge.c missing registration for {vma} -> {sym}")

for token, desc in [
    ("case 0x6d77646cu:", "GetEventParameter 'mwdl' mouse wheel delta"),
    ("case 0x6d776178u:", "GetEventParameter 'mwax' mouse wheel axis"),
    ("SDL_BUTTON_X1", "ReceiveNextEvent X1 side mouse button"),
    ("SDL_BUTTON_X2", "ReceiveNextEvent X2 side mouse button"),
    ("SDL_BUTTON_X1MASK", "GetCurrentButtonState X1 mask"),
    ("SDL_BUTTON_X2MASK", "GetCurrentButtonState X2 mask"),
    ("MEM32(0x01a3b06cu)", "_kHIViewWindowContentID __nl_symbol_ptr binding"),
    ("MEM32(0x01a3b178u)", "_CGRectZero __nl_symbol_ptr binding"),
    ("SDL_GetDisplayBounds", "CGDisplayBounds live display bounds query"),
    ("thunk_FrontNonFloatingWindow(void) { return BS_WINDOW_REF; }", "FrontNonFloatingWindow returns BS_WINDOW_REF"),
    ("g_win_props", "SetWindowProperty/GetWindowProperty backing store"),
    ("thunk_HIWindowCreate(uint32_t wclass, uint32_t attr, uint32_t behind,", "HIWindowCreate 6-arg signature (outWindow at arg 6)"),
    ("bs_carbon_event_matches", "ReceiveNextEvent EventTypeSpec filtering"),
    ("bs_carbon_queue_upsert_win32_motion", "DirectInput filtered ReceiveNextEvent preserves Win32 WM_MOUSEMOVE shadow"),
    ("bs_carbon_clone_win32_shadow_locked", "DirectInput filtered ReceiveNextEvent preserves Win32 click/wheel shadow"),
    ("sh->dx = src->dx; sh->dy = src->dy;", "Win32 shadow motion event preserves real mdta deltas for virtual cursor 0x01c8bda0"),
    ("if (e->win32_only)", "SendEventToEventTarget bypasses DirectInput handlers on win32_only shadow motion"),
    ("if (pull_ev != 0u)", "ReceiveNextEvent honors pull_ev==0 peek mode without removing events"),
    ("g_carbon_ev_mtx", "Carbon event pool/queue mutex protection"),
    ("if (!pthread_main_np()) return;", "main-thread guard for SDL/Cocoa event pump and cursor calls"),
    ("bs_carbon_slot_in_queue_locked", "leak-proof Carbon event pool slot recycling"),
    ("strcmp(sel, \"hide\") == 0", "NSCursor hide selector in thunk_objc_msgSend"),
    ("strcmp(sel, \"unhide\") == 0", "NSCursor unhide selector in thunk_objc_msgSend"),
    ("bs_gl_set_cursor_visible", "main-thread SDL cursor visibility application"),
    ("5u /* kEventWindowActivated */", "Carbon kEventWindowActivated (kind=5) synthesis"),
    ("200u /* kEventWindowFocusAcquired */", "Carbon kEventWindowFocusAcquired (kind=200) synthesis"),
    ("6u /* kEventWindowDeactivated */", "Carbon kEventWindowDeactivated (kind=6) on focus loss"),
    ("201u /* kEventWindowFocusRelinquish */", "Carbon kEventWindowFocusRelinquish (kind=201) on focus loss"),
    ("case SDL_SCANCODE_LSHIFT:   return 0x38u;", "full ANSI Mac VK mapping for Left Shift modifier"),
    ("case SDL_SCANCODE_LCTRL:    return 0x3Bu;", "full ANSI Mac VK mapping for Left Ctrl modifier"),
    ("case SDL_SCANCODE_LALT:     return 0x3Au;", "full ANSI Mac VK mapping for Left Alt modifier"),
    ("default: return 0xFFFFFFFFu;", "unmapped SDL scancodes return sentinel instead of colliding with WASD"),
    ("case 0x0D: ch = upper ? 'W' : 'w'; break;", "UCKeyTranslate maps Mac VK 0x0D (W) for Win32 VK table"),
    ("MEM32(0x01c8baccu) = (SDL_SCANCODE_LSHIFT", "SDL sync into guest IOHID LSHIFT state for GetKeyState(VK_LSHIFT)"),
    ("MEM32(0x01c8baecu) = (SDL_SCANCODE_RSHIFT", "SDL sync into guest IOHID RSHIFT state for GetKeyState(VK_RSHIFT)"),
    ("MEM32(0x01a3b0b0u) = km_vma;", "fallback __nl_symbol_ptr binding for 16-byte Carbon keymap (prevents A/S aliasing at addr 0)"),
    ("0x01a3b0b8u, NULL }, /* kTISPropertyUnicodeKeyLayoutData */", "_kTISPropertyUnicodeKeyLayoutData __nl_symbol_ptr binding"),
    ("bs_cfstring_resolve(uint32_t h, int* out_owned)", "CFStringCompare guest __CFConstantString resolver for GetKeyboardLayout"),
    ("CFStringCreateWithBytes(", "guest __CFConstantString materialization into host CFStringRef"),
    ("{ 0x38u, 0x10u, 0x2au }, /* LShift -> VK_SHIFT */", "one-shot modifier Win32 VK/scan patch in 0x01a56b0c/0x01a56b8c"),
    ("s_kbd_trace_per_vk[mac_vk] < 4u", "per-mac_vk rate-limited BS_INPUT=1 keyboard trace"),
    ("[input#] kbd_tbl km=0x%08x", "one-shot BS_INPUT=1 keyboard translation table dump"),
]:
    if token not in bridge_txt:
        fails.append(f"thunk_bridge.c missing {desc} ({token})")

GL_CTX = ROOT / "src" / "platform" / "gl_context_sdl2.c"
gl_txt = GL_CTX.read_text()
for token, desc in [
    ("SDL_ShowCursor(SDL_DISABLE);", "OS cursor hidden on window launch"),
    ("void bs_gl_set_cursor_visible(bool visible)", "bs_gl_set_cursor_visible implementation"),
    ("SDL_ShowCursor(SDL_QUERY) != target", "no-op guard avoiding redundant Cocoa SDL_ShowCursor calls"),
    ("CGWarpMouseCursorPosition(", "re-centering OS cursor before CoreGraphics dissociation in bs_gl_set_relative_mouse"),
    ("CGAssociateMouseAndMouseCursorPosition(enabled ? false : true);", "direct CoreGraphics cursor dissociation in bs_gl_set_relative_mouse"),
]:
    if token not in gl_txt:
        fails.append(f"gl_context_sdl2.c missing {desc} ({token})")

for token, desc in [
    ("sev.type == SDL_MOUSEBUTTONUP &&", "re-enforce relative mouse dissociation after mouse-up clears focus-click flag"),
    ("s_rel_pos_valid && (acc_dx != 0 || acc_dy != 0)", "self-healing cursor drift detector re-enforcing CoreGraphics dissociation"),
]:
    if token not in bridge_txt:
        fails.append(f"thunk_bridge.c missing {desc} ({token})")

if "SDL_SetWindowGrab(" in gl_txt:
    fails.append("gl_context_sdl2.c must not call SDL_SetWindowGrab (clips cursor to window rect -> 180 deg clamp)")

if fails:
    for f in fails:
        print("FAIL:", f)
    raise SystemExit(1)

print("PASS mouse_controls")

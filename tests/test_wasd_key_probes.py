#!/usr/bin/env python3
"""Contract test for R194 WASD boundary probes and scripted key harness (default-off)."""
import pathlib

ROOT = pathlib.Path(__file__).resolve().parent.parent
BRIDGE = ROOT / "src" / "recomp" / "thunk_bridge.c"
bridge = BRIDGE.read_text()
fails = []

def require(token, desc):
    if token not in bridge:
        fails.append(f"thunk_bridge.c missing {desc} ({token})")

for token, desc in [
    ("bs_apply_scripted_keys(void)", "scripted key harness definition"),
    ('getenv("BS_TEST_KEYS")', "scripted key env gate"),
    ("[kbd-script] swap=", "scripted key event log"),
    ("bs_apply_scripted_keys();", "harness hooked into event pump"),
    ("bs_apply_scripted_mouse(void)", "scripted mouse harness definition"),
    ('getenv("BS_TEST_MOUSE")', "scripted mouse env gate"),
    ("[mouse-script] swap=", "scripted mouse event log"),
    ("bs_apply_scripted_mouse();", "mouse harness hooked into event pump"),
    ("ev.type = SDL_MOUSEMOTION", "scripted motion event"),
    ("ev.type = m->down ? SDL_MOUSEBUTTONDOWN : SDL_MOUSEBUTTONUP", "scripted button event"),
    ("bs_kbd_probe_on(void)", "probe gate helper"),
    ('getenv("BS_KBD_TRACE")', "BS_KBD_TRACE probe gate"),
    ("[kbd-keymap#] snap=", "GetKeys WASD snapshot log"),
    ("bs_sdl_scancode_to_mac_vk((SDL_Scancode)sc)", "host scan to Mac VK"),
    ("x86_lookup(0x00013bc4u)", "DirectInput state wrapper lookup"),
    ("x86_register(0x00013bc4u, bs_kbd_dik_wrap)", "DirectInput state wrapper registration"),
    ("[kbd-diik#] state=", "DIK state log"),
    ("MEM8(state + 0x11u)", "W DIK byte"),
    ("MEM8(state + 0x1eu)", "A DIK byte"),
    ("MEM8(state + 0x1fu)", "S DIK byte"),
    ("MEM8(state + 0x20u)", "D DIK byte"),
    ("x86_register(0x0000fed6u, bs_kbd_msg_wrap)", "MSG translator wrapper registration"),
    ("[kbd-msg#] delivered msg=", "delivered Win32 MSG log"),
    ("x86_register(cb, bs_kbd_callback_wrap)", "dynamic callback wrapper registration"),
    ("MEM32(cpu->esp + 4u)", "callback arg1 MSG pointer"),
    ("MEM32(0x01c8fc1cu)", "key callback pointer probe"),
    ("0x100u || message == 0x101u || message == 0x104u || message == 0x105u", "key message filter"),
    ("x86_register(0x00056c3du, bs_kbd_getkeystate_wrap)", "GetKeyState-like wrapper registration"),
   ("[kbd-gks#] arg=", "GetKeyState-like probe log"),
    ("arg == 0x57u || arg == 0x41u || arg == 0x53u || arg == 0x44u", "Win32 WASD VK filter for GetKeyState"),
    ("caller=0x%08x swap=%u", "GetKeyState caller and swap"),
    ("s_last_ret[6], s_first_after_1000[6]", "GetKeyState transition state"),
    ("first-after-1000", "first GetKeyState call proof after swap 1000"),
    ("km0=0x%02x km1=0x%02x", "guest keymap bytes on key events"),
    ("s_lines++ < 256u", "translator log cap raised for gameplay events"),
    ("swap=%u n=%u", "translator log includes swap and count"),
    ("x86_register(0x0090f1b6u, bs_kbd_inputkey_1b6_wrap)", "InputKey entry wrapper registration"),
    ("x86_register(0x0090f206u, bs_kbd_inputkey_206_wrap)", "second input entry wrapper registration"),
   ("[kbd-input#] fn=0x%08x caller=0x%08x", "input entry probe log"),
    ("x86_register(0x0062f08cu, bs_kbd_axis_add_wrap)", "axis record-add wrapper registration"),
    ("[kbd-axis-add#] caller=", "axis record-add value log"),
    ("x86_register(0x0062f1dau, bs_kbd_axis_helper_wrap)", "axis helper wrapper registration"),
    ("[kbd-axis-helper#] caller=", "axis helper value log"),
    ("x86_register(0x006301d8u, bs_kbd_cmd_wrap)", "input command dispatcher wrapper registration"),
    ("[kbd-cmd#] caller=", "input command dispatcher value log"),
   ("g_bs_swap_count < 1000u", "gameplay-only logging gate for value probes"),
    ("x86_register(0x0062d390u, bs_kbd_keypoll_discover_wrap)", "key-poller discovery wrapper registration"),
    ("[kbd-target#] first arg1=", "first-call vtable target log"),
    ("x86_register(target, bs_kbd_dynamic_input_wrap)", "dynamic InputKey target registration"),
    ("this=0x%08x viewport=0x%08x ctrl=0x%08x", "InputKey argument log"),
    ("x86_register(0x00fba0beu, bs_kbd_gvp_inputkey_wrap)", "GameViewportClient InputKey wrapper registration"),
    ("x86_register(0x0085be58u, bs_kbd_fparse_wrap)", "FParse/appAtof wrapper registration"),
    ("[sp2#] caller=", "FParse string and float probe log"),
   ("pre=%.6f post=%.6f", "FParse pre/post out-float values"),
    ("x86_register(0x008c7ef8u, bs_kbd_in2_8c_wrap)", "first downstream wrapper registration"),
    ("x86_register(0x008dd944u, bs_kbd_in2_dd_wrap)", "second downstream wrapper registration"),
    ("x86_register(0x008e431au, bs_kbd_e431_wrap)", "input object wrapper registration"),
    ("[kbd-in2-vtbl#]", "downstream vtable+0x84 target log"),
    ("[kbd-in2#]", "downstream InputKey argument log"),
    ("[kbd-down#", "dynamic vtable target argument log"),
    ("[kbd-inputobj#]", "input object layout log"),
    ("[kbd-negscan#]", "negative Speed float scan log"),
   ("[kbd-inputscan#]", "input object scan summary"),
    ("x86_register(0x00c07934u, bs_kbd_c07934_wrap)", "main InputKey wrapper registration"),
    ("[kbd-c079-first#]", "first-call branch target discovery log"),
    ("[kbd-c079#] caller=", "pre-call branch fields log"),
    ("[kbd-c079-ret#]", "post-call branch targets log"),
    ("x86_register(0x00c077f2u, bs_kbd_shallow_c077_wrap)", "c077f2 shallow wrapper registration"),
    ("x86_register(0x008c7a72u, bs_kbd_shallow_8c7a_wrap)", "8c7a72 shallow wrapper registration"),
    ("x86_register(0x007e7f56u, bs_kbd_shallow_7e7f_wrap)", "7e7f56 shallow wrapper registration"),
    ("x86_register(0x007ea9f2u, bs_kbd_shallow_7ea9_wrap)", "7ea9f2 shallow wrapper registration"),
    ("[kbd-shallow#", "shallow chain argument log"),
   ("name0=0x%08x name1=0x%08x amount=%.3f", "corrected gvp ABI log fields"),
    ("[kbd-axisdiff#] name0=", "input object diff log"),
    ("[kbd-axisdump#] name0=", "per-name input object dump"),
    ("x86_register(0x0090f280u, bs_kbd_axis_wrap)", "input axis entry wrapper registration"),
    ("[kbd-axis#] fn=0x0090f280", "input axis entry log"),
    ("if (bs_kbd_probe_on()) {", "probes registered only when armed"),
]:
    require(token, desc)

if fails:
    for f in fails:
        print("FAIL:", f)
    raise SystemExit(1)

print("PASS wasd_key_probes")

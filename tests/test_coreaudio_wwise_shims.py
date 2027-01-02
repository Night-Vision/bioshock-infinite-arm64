"""Pins Task 4 CoreAudio/AUGraph shims in thunk_bridge.c.

CFStringRef HAL marshaling, AudioObjectSetPropertyData forwarding, real
AUGraphAddNode/AUGraphNodeInfo handles, AudioUnitSetProperty capturing
StreamFormat + SetRenderCallback into the SAME g_wwise_cb_vma/g_wwise_ud_vma
fields as thunk_AUGraphSetNodeInputCallback, and AudioTimeStamp population
in wwise_on_buffer_consumed.
"""
import pathlib, sys

ROOT = pathlib.Path(__file__).resolve().parents[1]
SRC = ROOT / "src" / "recomp" / "thunk_bridge.c"
text = SRC.read_text()

fails = []

def need(cond, msg):
    if not cond: fails.append(msg)

need("bs_audio_selector_is_cfstring" in text, "selector helper missing")
need("thunk_AudioObjectSetPropertyData" in text, "AudioObjectSetPropertyData missing")
need("thunk_AUGraphAddNode" in text, "AUGraphAddNode missing")
need("thunk_AUGraphNodeInfo" in text, "AUGraphNodeInfo missing")
need("thunk_AudioUnitSetProperty" in text, "AudioUnitSetProperty missing")

for vma, fn in [("0x013ecf78u", "thunk_AudioObjectSetPropertyData"),
                ("0x013ecfccu", "thunk_AudioUnitSetProperty"),
                ("0x013ecf7eu", "thunk_AUGraphAddNode"),
                ("0x013ecf96u", "thunk_AUGraphNodeInfo")]:
    need(f"recomp_register({vma}, (void*){fn})" in text, f"{fn} not registered at {vma}")

# SetRenderCallback (prop 23) must reuse the SetNodeInputCallback fields.
need("g_wwise_cb_vma = MEM32(data_vma)" in text, "SetRenderCallback does not set g_wwise_cb_vma")
need("g_wwise_ud_vma = MEM32(data_vma + 4u)" in text, "SetRenderCallback does not set g_wwise_ud_vma")
# StreamFormat capture at brief ASBD offsets.
need("data_vma + 28u" in text, "StreamFormat channels offset missing")
need("data_vma + 32u" in text, "StreamFormat bits offset missing")
# AudioTimeStamp population in wwise_on_buffer_consumed.
need("mach_absolute_time()" in text, "mHostTime mach_absolute_time() missing")
need("0x03u" in text and "g_wwise_sample_time" in text, "AudioTimeStamp mFlags/sample-time missing")

# R183 pin: probe strings exactly once each.
for needle in ("BS_WWISE_BANK_LOG", "[wwise-bank]"):
    n = text.count(needle)
    if n != 1:
        fails.append(f"{needle!r} occurs {n}x (R183 pin requires exactly 1)")

if fails:
    print("FAIL coreaudio_wwise_shims: " + "; ".join(fails))
    sys.exit(1)
print("PASS coreaudio_wwise_shims")

#!/usr/bin/env python3
"""
dump_kismet_graph.py — Offline UE3 (ver 727/75) Kismet link-graph extractor.

Reads cooked .xxx packages directly (zero runtime probes needed) and prints:
  1. All Kismet nodes (Sequence / SeqEvent / SeqAct / SeqCond / XSeq*) with full outer chains
     and key scalar properties (FadeOpacity, FadeTime, bPersistFade, InputLabel, Duration, etc.).
  2. The full directed OutputLinks -> Links -> (LinkedOp, InputLinkIdx) graph.
  3. Focused summaries:
     - Outgoing edges from LoadingScreenClosed / LevelLoaded / LevelStartup / SequenceActivated / MultiLevelStreaming
     - Incoming edges into every SeqAct_CameraFade and XSeqAct_PlayScreenFlow.

Usage:
  python3 tools/dump_kismet_graph.py [pkg1.xxx pkg2.xxx ...]
  (Defaults to XEntry_p.xxx and S_UI_MenuTest.xxx in $BSI_GAMEDATA.)
"""
import collections
import os
import struct
import sys

SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, SCRIPT_DIR)
import dump_xxx_names as dx  # noqa: E402


def s32(buf: bytes, off: int) -> int:
    return struct.unpack_from("<i", buf, off)[0]


def u32(buf: bytes, off: int) -> int:
    return struct.unpack_from("<I", buf, off)[0]


def f32(buf: bytes, off: int) -> float:
    return struct.unpack_from("<f", buf, off)[0]


def nm(nt, idx: int) -> str:
    return nt[idx] if 0 <= idx < len(nt) else f"?{idx}"


def read_fstring(buf: bytes, off: int, limit: int) -> str:
    if off + 4 > limit:
        return ""
    ln = s32(buf, off)
    if ln == 0:
        return ""
    if ln > 0:
        end = min(off + 4 + ln, limit)
        raw = buf[off + 4 : end]
        return raw.rstrip(b"\x00").decode("ascii", "replace")
    # UTF-16LE
    nchars = -ln
    end = min(off + 4 + nchars * 2, limit)
    raw = buf[off + 4 : end]
    return raw.decode("utf-16-le", "replace").rstrip("\x00")


def walk_tags(buf: bytes, off: int, nt, limit: int = 400):
    """Walk one UE3 727 FPropertyTag stream from `off`.

    Handles:
      - 24-byte header: Name(FName 8), Type(FName 8), Size(i32), ArrayIdx(i32)
      - BoolProperty: Size==0, 1-byte bool value follows header (or inside extra byte)
      - StructProperty: 8-byte StructName FName follows header before Size payload
      - ByteProperty: 8-byte EnumName FName may follow in newer UE3; in BSI 727 ByteProperty
        has Size=1 (or 8 for enum FName) directly after the 24-byte header (no extra FName).
    Returns ({prop_name: (type_name, size, val_off, raw_tag_off)}, end_off).
    """
    out = {}
    none_idx = nt.index("None") if "None" in nt else 0
    n = len(buf)
    while off + 8 <= n and len(out) < limit:
        nidx = u32(buf, off)
        if nidx == none_idx:
            return out, off + 8
        if off + 24 > n:
            return out, off
        tidx = u32(buf, off + 8)
        size = s32(buf, off + 16)
        arr_idx = s32(buf, off + 20)
        ty = nm(nt, tidx)
        prop_name = nm(nt, nidx)
        key = prop_name if arr_idx == 0 else f"{prop_name}[{arr_idx}]"

        if ty == "BoolProperty":
            # In UE3 727/75, BoolProperty has size == 0 and 1 byte (or 4 bytes? verified 1 byte in dump_xxx_names)
            val_off = off + 24
            step = 1 if size == 0 else size
            if val_off + step > n:
                return out, off
            out[key] = (ty, step, val_off)
            off = val_off + step
            continue

        extra = 8 if ty == "StructProperty" else 0
        val_off = off + 24 + extra
        if size < 0 or val_off + size > n:
            return out, off
        out[key] = (ty, size, val_off)
        off = val_off + size
    return out, off


def full_outer_path(exp_idx_1based: int, imports, exports, nt) -> str:
    parts = []
    cur = exp_idx_1based
    seen = set()
    while cur != 0 and cur not in seen and len(parts) < 12:
        seen.add(cur)
        if cur > 0:
            if cur > len(exports):
                parts.append(f"<exp:{cur}>")
                break
            e = exports[cur - 1]
            parts.append(nm(nt, e[1]))
            cur = e[4]
        else:
            imp_i = -cur - 1
            if imp_i >= len(imports):
                parts.append(f"<imp:{imp_i}>")
                break
            rec = imports[imp_i]
            parts.append(nm(nt, rec[5]))
            cur = struct.unpack("<i", struct.pack("<I", rec[4]))[0]
    parts.reverse()
    return ".".join(parts)


def is_kismet_class(cls: str) -> bool:
    return (
        cls == "Sequence"
        or cls.startswith("Seq")
        or cls.startswith("XSeq")
        or "Sequence" in cls
    )


def decode_interesting_props(body: bytes, props: dict, nt) -> str:
    interesting = (
        "ObjName",
        "InputLabel",
        "FadeOpacity",
        "FadeTime",
        "bPersistFade",
        "bFadeAudio",
        "bFadeIn",
        "Duration",
        "bClientSideOnly",
        "MaxTriggerCount",
        "ScreenFlowClass",
        "MovieName",
        "LevelName",
    )
    bits = []
    for k in interesting:
        if k not in props:
            continue
        ty, sz, vo = props[k]
        if ty == "FloatProperty" and sz == 4:
            bits.append(f"{k}={f32(body, vo):g}")
        elif ty == "IntProperty" and sz == 4:
            bits.append(f"{k}={s32(body, vo)}")
        elif ty == "BoolProperty" and sz >= 1:
            bits.append(f"{k}={bool(body[vo])}")
        elif ty == "StrProperty":
            bits.append(f'{k}="{read_fstring(body, vo, vo + sz)}"')
        elif ty == "NameProperty" and sz >= 4:
            bits.append(f"{k}={nm(nt, u32(body, vo))}")
        elif ty in ("ObjectProperty", "ClassProperty") and sz == 4:
            bits.append(f"{k}=ref({s32(body, vo)})")
    return " ".join(bits)


def dump_package(path: str) -> None:
    print("=" * 78)
    print(f"PACKAGE: {os.path.basename(path)}  ({path})")
    print("=" * 78)
    data = dx.read_package(path)
    img = dx.reassemble(data)
    nt = dx.names(data)
    imports, exports = dx.export_tables(data, nt)

    def exp_desc(idx1: int) -> str:
        if idx1 <= 0 or idx1 > len(exports):
            return f"ref({idx1})"
        e = exports[idx1 - 1]
        cls = dx.class_name(e[0], imports, exports, nt)
        pth = full_outer_path(idx1, imports, exports, nt)
        return f"exp[{idx1}] {pth} [{cls}]"

    edges = []  # (src1, out_idx, out_desc, tgt1, inp_idx)
    node_meta = {}  # idx1 -> (cls, path, props_summary)

    for i, e in enumerate(exports):
        idx1 = i + 1
        cls = dx.class_name(e[0], imports, exports, nt)
        if not is_kismet_class(cls):
            continue
        pth = full_outer_path(idx1, imports, exports, nt)
        body = img[e[3] : e[3] + e[2]]
        props, _ = walk_tags(body, 4, nt)
        ps = decode_interesting_props(body, props, nt)
        node_meta[idx1] = (cls, pth, ps)

        if "OutputLinks" not in props:
            continue
        _ty, ol_sz, vo = props["OutputLinks"]
        ol_end = vo + ol_sz
        if vo + 4 > len(body):
            continue
        count = s32(body, vo)
        if count <= 0 or count > 64:
            continue
        o = vo + 4
        for k in range(count):
            if o >= ol_end:
                break
            ep, o = walk_tags(body, o, nt, 60)
            out_desc = ""
            if "LinkDesc" in ep:
                _dty, dsz, dvo = ep["LinkDesc"]
                out_desc = read_fstring(body, dvo, dvo + dsz)
            if "Links" not in ep:
                continue
            _lty, lsz, lvo = ep["Links"]
            if lvo + 4 > len(body):
                continue
            ln = s32(body, lvo)
            if ln <= 0 or ln > 64:
                continue
            lo = lvo + 4
            l_end = lvo + lsz
            for _j in range(ln):
                if lo >= l_end:
                    break
                lp, lo = walk_tags(body, lo, nt, 60)
                if "LinkedOp" not in lp:
                    continue
                _pty, _psz, pvo = lp["LinkedOp"]
                tgt = s32(body, pvo)
                inp = 0
                if "InputLinkIdx" in lp:
                    _ity, _isz, ivo = lp["InputLinkIdx"]
                    inp = s32(body, ivo)
                edges.append((idx1, k, out_desc, tgt, inp))

    print(f"Kismet nodes: {len(node_meta)}, directed edges: {len(edges)}")

    # Print key nodes (events, fades, screen flows, loading screens, level streaming, sequences)
    key_classes = (
        "Sequence",
        "SeqEvent_LevelLoaded",
        "SeqEvent_LevelStartup",
        "SeqEvent_SequenceActivated",
        "XSeqEvent_LoadingScreenClosed",
        "SeqAct_CameraFade",
        "XSeqAct_ShowLoadingScreen",
        "XSeqAct_PlayScreenFlow",
        "XSeqAct_SetupInWorldRenderingForFlashMovie",
        "XSeqAct_MultiLevelStreaming",
    )
    print("\n--- Key Kismet Nodes ---")
    for idx1, (cls, pth, ps) in sorted(node_meta.items()):
        if cls in key_classes or "Fade" in cls or "Loading" in cls or "ScreenFlow" in cls or "Menu" in pth:
            extra = f"  ({ps})" if ps else ""
            print(f"  exp[{idx1:5d}] {pth} [{cls}]{extra}")

    # Index outgoing & incoming edges
    out_map = collections.defaultdict(list)
    in_map = collections.defaultdict(list)
    for src, k, odesc, tgt, inp in edges:
        out_map[src].append((k, odesc, tgt, inp))
        in_map[tgt].append((src, k, odesc, inp))

    print("\n--- Outgoing Links from Events & Level Streaming ---")
    for idx1, (cls, pth, ps) in sorted(node_meta.items()):
        if (
            "Event" in cls
            or "LevelStreaming" in cls
            or "ShowLoadingScreen" in cls
            or "PlayScreenFlow" in cls
        ):
            outs = out_map.get(idx1, [])
            if not outs and cls not in (
                "XSeqEvent_LoadingScreenClosed",
                "SeqEvent_LevelLoaded",
                "SeqEvent_LevelStartup",
                "SeqEvent_SequenceActivated",
            ):
                continue
            extra = f" ({ps})" if ps else ""
            print(f"  SRC exp[{idx1}] {pth} [{cls}]{extra}")
            if not outs:
                print("      (no OutputLinks)")
            for k, odesc, tgt, inp in outs:
                lbl = f'"{odesc}"' if odesc else f"out[{k}]"
                print(f"      --({k}:{lbl})--> {exp_desc(tgt)} (in[{inp}])")

    print("\n--- Incoming Links into SeqAct_CameraFade & XSeqAct_PlayScreenFlow ---")
    for idx1, (cls, pth, ps) in sorted(node_meta.items()):
        if "CameraFade" in cls or "PlayScreenFlow" in cls:
            extra = f" ({ps})" if ps else ""
            print(f"  TGT exp[{idx1}] {pth} [{cls}]{extra}")
            ins = in_map.get(idx1, [])
            if not ins:
                print("      (no incoming links)")
            for src, k, odesc, inp in ins:
                lbl = f'"{odesc}"' if odesc else f"out[{k}]"
                print(f"      <--({k}:{lbl} -> in[{inp}])-- {exp_desc(src)}")


def main(args) -> int:
    if args:
        paths = args
    else:
        paths = [
            os.path.join(dx.GD, "XEntry_p.xxx"),
            os.path.join(dx.GD, "S_UI_MenuTest.xxx"),
        ]
    for p in paths:
        if not os.path.exists(p):
            print(f"ERROR: file not found: {p}", file=sys.stderr)
            return 2
        dump_package(p)
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))

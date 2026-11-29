#!/usr/bin/env python3
"""
Offline INS2 -> SDK2013 v1 sound script flattener for Left 4 Insurgency 2 (L4I2).

Reads Insurgency 2 sound scripts (soundentry_version 2 with CS:GO/INS2 operator_stacks)
from insurgency_misc_dir.vpk and emits:
  1. Clean SDK2013 v1 sound scripts under game/left4insurgency2/scripts/:
       - ins_sounds_weapons.txt
       - ins_sounds_weapons_generic.txt
       - ins_sounds_world.txt
       - ins_sounds_cues.txt
       - ins_sounds_vfx.txt
       - ins_sounds_player.txt (INS2-only non-colliding entries from game_sounds_player.txt)
  2. Companion operator metadata file (KeyValues v1) consumed by src/game/client/ins2/ins_sound.cpp:
       - ins_sounds_ops.txt
     Preserves exact INS2 stack parameters from scripts/sound_operator_stacks.txt:
       - INS_update_weapon: xfade_start (1500), xfade_end (2500), xfade_exp (1.2), xfade_near (0/1),
         plus per-entry overrides (e.g., suppressed 100..1200) and volume_accumulate.input3 scale.
       - INS_distance_weapon_start / INS_mid_distance_weapon_start: distant_entry name.
       - INS_DistantVoiceSwap (1000u) / INS_DistantVoiceSwap2 (500u): swap_entry + swap_distance.
       - INS_speed_of_sound: speed_of_sound flag (divisor 9002.62 u/s).
       - INS_limit_start (2), INS_limit_start2 (2), INS_limit_start3 (3),
         INS_limit_bullet_impact (5), INS_limit_distant_bullet_impact (3),
         INS_limit_footsteps_start (1): max_per_entity cap.
  3. Merged game_sounds_manifest.txt preserving all stock L4D2 manifest entries verbatim
     and appending the flattened INS2 scripts.
"""

import argparse
import os
import re
import struct
import sys

DEFAULT_INS2_VPK = r"F:\Steam\steamapps\common\insurgency2\insurgency\insurgency_misc_dir.vpk"
DEFAULT_L4D2_VPK = r"I:\SteamLibrary\steamapps\common\Left 4 Dead 2\left4dead2\pak01_dir.vpk"
DEFAULT_OUT_DIR = os.path.join("game", "left4insurgency2", "scripts")

# Source scripts to flatten from INS2 VPK: (vpk_path, output_filename, skip_l4d2_collisions)
INS2_SOUND_SCRIPTS = [
    ("scripts/ins_sounds_weapons.txt", "ins_sounds_weapons.txt", False),
    ("scripts/ins_sounds_weapons_generic.txt", "ins_sounds_weapons_generic.txt", False),
    ("scripts/ins_sounds_world.txt", "ins_sounds_world.txt", False),
    ("scripts/ins_sounds_cues.txt", "ins_sounds_cues.txt", False),
    ("scripts/game_sounds_vfx.txt", "ins_sounds_vfx.txt", True),
    ("scripts/game_sounds_player.txt", "ins_sounds_player.txt", True),
]

# Stack defaults verified from vpk:scripts/sound_operator_stacks.txt
LIMIT_STACK_MAX = {
    "ins_limit_footsteps_start": 1,       # input_max_entries 0 -> stop all prior on same entity
    "ins_limit_start": 2,                 # input_max_entries 2.0
    "ins_limit_start2": 2,                # input_max_entries 2.0
    "ins_limit_start3": 3,                # input_max_entries 3.0
    "ins_limit_distant_bullet_impact": 3, # input_max_entries 3.0
    "ins_limit_bullet_impact": 5,         # input_max_entries 5.0
}


def read_vpk_dir(vpk_path):
    entries = {}
    with open(vpk_path, "rb") as f:
        sig, ver, tree_size = struct.unpack("<III", f.read(12))
        if sig != 0x55AA1234:
            raise ValueError(f"Invalid VPK signature in {vpk_path}: {hex(sig)}")
        if ver == 2:
            f.read(16)

        def read_cstr():
            buf = bytearray()
            while True:
                b = f.read(1)
                if not b or b == b"\x00":
                    return buf.decode("utf-8", errors="replace")
                buf.extend(b)

        while True:
            ext = read_cstr()
            if not ext:
                break
            while True:
                path = read_cstr()
                if not path:
                    break
                while True:
                    name = read_cstr()
                    if not name:
                        break
                    crc, preload_bytes, archive_idx, entry_off, entry_len, term = struct.unpack(
                        "<IHHIIH", f.read(18)
                    )
                    preload = f.read(preload_bytes) if preload_bytes else b""
                    full = f"{path}/{name}.{ext}" if path != " " else f"{name}.{ext}"
                    entries[full.lower()] = (full, archive_idx, entry_off, entry_len, preload)
    return entries


def extract_vpk_text(vpk_dir_path, entries, rel_path):
    entry = entries.get(rel_path.lower())
    if not entry:
        return None
    full, archive_idx, entry_off, entry_len, preload = entry
    data = bytearray(preload)
    if entry_len > 0:
        if archive_idx == 0x7FFF:
            with open(vpk_dir_path, "rb") as f:
                sig, ver, tree_size = struct.unpack("<III", f.read(12))
                hdr = 12 + (16 if ver == 2 else 0)
                f.seek(hdr + tree_size + entry_off)
                data.extend(f.read(entry_len))
        else:
            arch_path = vpk_dir_path.replace("_dir.vpk", f"_{archive_idx:03d}.vpk")
            with open(arch_path, "rb") as f:
                f.seek(entry_off)
                data.extend(f.read(entry_len))
    raw = bytes(data)
    if raw[:2] in (b"\xff\xfe", b"\xfe\xff"):
        return raw.decode("utf-16", errors="replace")
    if raw[:3] == b"\xef\xbb\xbf":
        return raw[3:].decode("utf-8", errors="replace")
    return raw.decode("utf-8", errors="replace")


def parse_kv(text):
    tokens = []
    i = 0
    n = len(text)
    while i < n:
        c = text[i]
        if c in " \t\r\n":
            i += 1
        elif c == "/" and i + 1 < n and text[i + 1] == "/":
            while i < n and text[i] != "\n":
                i += 1
        elif c in "{}":
            tokens.append(c)
            i += 1
        elif c == '"':
            j = i + 1
            buf = []
            while j < n and text[j] != '"':
                if text[j] == "\\" and j + 1 < n and text[j + 1] == '"':
                    buf.append('"')
                    j += 2
                else:
                    buf.append(text[j])
                    j += 1
            tokens.append("".join(buf))
            i = j + 1
        else:
            j = i
            while j < n and text[j] not in ' \t\r\n{}"':
                if text[j] == "/" and j + 1 < n and text[j + 1] == "/":
                    break
                j += 1
            tokens.append(text[i:j])
            i = j

    pos = [0]

    def parse_obj():
        items = []
        while pos[0] < len(tokens):
            t = tokens[pos[0]]
            if t == "}":
                pos[0] += 1
                break
            key = t
            pos[0] += 1
            if pos[0] >= len(tokens):
                break
            if tokens[pos[0]] == "{":
                pos[0] += 1
                items.append((key, parse_obj()))
            else:
                val = tokens[pos[0]]
                pos[0] += 1
                items.append((key, val))
        return items

    return parse_obj()


def escape_kv(s):
    return s.replace('"', '\\"')


def format_kv_v1_entry(name, body):
    lines = [f'"{escape_kv(name)}"', "{"]
    for k, v in body:
        kl = k.lower()
        if kl in ("soundentry_version", "operator_stacks"):
            continue
        if isinstance(v, list):
            lines.append(f'\t"{escape_kv(k)}"')
            lines.append("\t{")
            for sk, sv in v:
                if isinstance(sv, str):
                    lines.append(f'\t\t"{escape_kv(sk)}"\t\t"{escape_kv(sv.strip())}"')
            lines.append("\t}")
        else:
            val = v.strip()
            if kl == "soundlevel":
                val = val.strip()
            lines.append(f'\t"{escape_kv(k)}"\t\t"{escape_kv(val)}"')
    lines.append("}")
    return "\n".join(lines)


def try_float(val, default=None):
    try:
        return float(val)
    except (TypeError, ValueError):
        return default


def extract_operator_metadata(body):
    op_block = None
    for k, v in body:
        if k.lower() == "operator_stacks" and isinstance(v, list):
            op_block = v
            break
    if not op_block:
        return None

    meta = {}
    max_per_entity = 0
    has_update_weapon = False
    xfade_start = 1500.0
    xfade_end = 2500.0
    xfade_exp = 1.2
    xfade_near = 0  # Default INS_update_weapon: map_min=1.0, map_max=0.0 -> 1 - pow(xfade, 1.2) = distant fade-in
    volume_scale = None

    for stack_key, stack_val in op_block:
        if not isinstance(stack_val, list):
            continue
        sk = stack_key.lower()
        if sk == "start_stack":
            for ok, ov in stack_val:
                okl = ok.lower()
                if okl == "import_stack" and isinstance(ov, str):
                    imp = ov.strip().lower()
                    if imp == "ins_speed_of_sound":
                        meta["speed_of_sound"] = "1"
                    elif imp in LIMIT_STACK_MAX:
                        lim = LIMIT_STACK_MAX[imp]
                        if max_per_entity == 0 or lim < max_per_entity:
                            max_per_entity = lim
                    elif imp == "ins_distantvoiceswap":
                        meta.setdefault("swap_distance", "1000.0")
                    elif imp == "ins_distantvoiceswap2":
                        meta.setdefault("swap_distance", "500.0")
                elif isinstance(ov, list):
                    kv = {pk.lower(): pv for pk, pv in ov if isinstance(pv, str)}
                    if okl in ("play_distant_version_1", "play_mid_distant_version_1"):
                        if "entry_name" in kv and kv["entry_name"].lower() != "default.null":
                            meta["distant_entry"] = kv["entry_name"]
                    elif okl in ("voice_play_entry", "voice_play_entry2"):
                        if "entry_name" in kv and kv["entry_name"].lower() != "foo":
                            meta["swap_entry"] = kv["entry_name"]
                    elif okl in ("swap_trigger", "swap_trigger2"):
                        f = try_float(kv.get("input2"))
                        if f is not None:
                            meta["swap_distance"] = f"{f:g}"
                    elif okl in ("limit_entry", "limit_entry2", "limit_entry3"):
                        f = try_float(kv.get("input_max_entries"))
                        if f is not None:
                            lim = max(1, int(round(f)))
                            if max_per_entity == 0 or lim < max_per_entity:
                                max_per_entity = lim
        elif sk == "update_stack":
            for ok, ov in stack_val:
                okl = ok.lower()
                if okl == "import_stack" and isinstance(ov, str):
                    imp = ov.strip().lower()
                    if imp == "ins_update_weapon":
                        has_update_weapon = True
                elif isinstance(ov, list):
                    kv = {pk.lower(): pv for pk, pv in ov if isinstance(pv, str)}
                    if okl == "volume_xfade_start_dist":
                        f = try_float(kv.get("input2"))
                        if f is not None:
                            xfade_start = f
                    elif okl == "volume_xfade_end_dist":
                        f = try_float(kv.get("input2"))
                        if f is not None:
                            xfade_end = f
                    elif okl == "volume_xfade_exponent":
                        f = try_float(kv.get("input2"))
                        if f is not None:
                            xfade_exp = f
                    elif okl == "volume_distance_xfade":
                        mmin = try_float(kv.get("input_map_min"))
                        mmax = try_float(kv.get("input_map_max"))
                        if mmin is not None and mmax is not None and mmin < mmax:
                            xfade_near = 1
                    elif okl == "volume_accumulate":
                        f = try_float(kv.get("input3"))
                        if f is not None and f > 0.0:
                            volume_scale = f

    if has_update_weapon:
        meta["xfade_start"] = f"{xfade_start:g}"
        meta["xfade_end"] = f"{xfade_end:g}"
        meta["xfade_exp"] = f"{xfade_exp:g}"
        meta["xfade_near"] = str(xfade_near)
    if max_per_entity > 0:
        meta["max_per_entity"] = str(max_per_entity)
    if volume_scale is not None:
        meta["volume_scale"] = f"{volume_scale:g}"

    return meta if meta else None


def collect_l4d2_sound_names(l4d2_vpk, l4d2_entries):
    manifest_text = extract_vpk_text(l4d2_vpk, l4d2_entries, "scripts/game_sounds_manifest.txt")
    if not manifest_text:
        return set(), ""
    files = re.findall(r'"(?:precache_file|preload_file)"\s+"([^"]+)"', manifest_text, re.I)
    names = set()
    for sf in files:
        txt = extract_vpk_text(l4d2_vpk, l4d2_entries, sf)
        if not txt:
            continue
        for entry_name, _ in parse_kv(txt):
            names.add(entry_name.lower())
    return names, manifest_text


def main():
    parser = argparse.ArgumentParser(description="Flatten INS2 v2 sound scripts to SDK2013 v1.")
    parser.add_argument("--ins2-vpk", default=DEFAULT_INS2_VPK, help="Path to insurgency_misc_dir.vpk")
    parser.add_argument("--l4d2-vpk", default=DEFAULT_L4D2_VPK, help="Path to L4D2 pak01_dir.vpk")
    parser.add_argument("--out-dir", default=DEFAULT_OUT_DIR, help="Output scripts directory")
    args = parser.parse_args()

    os.makedirs(args.out_dir, exist_ok=True)
    ins2_entries = read_vpk_dir(args.ins2_vpk)
    l4d2_entries = read_vpk_dir(args.l4d2_vpk)
    l4d2_names, l4d2_manifest_text = collect_l4d2_sound_names(args.l4d2_vpk, l4d2_entries)

    all_ops = {}
    generated_files = []
    total_entries = 0
    total_v2 = 0

    for vpk_path, out_name, skip_collisions in INS2_SOUND_SCRIPTS:
        txt = extract_vpk_text(args.ins2_vpk, ins2_entries, vpk_path)
        if not txt:
            print(f"WARNING: missing {vpk_path} in {args.ins2_vpk}", file=sys.stderr)
            continue

        parsed = parse_kv(txt)
        out_blocks = [
            f"// Auto-generated by src/utils/ins2_flatten_sounds.py from vpk:{vpk_path}",
            "// Flattened from INS2 soundentry_version 2 -> SDK2013 v1 (operator_stacks extracted to ins_sounds_ops.txt).",
            "",
        ]
        written = 0
        v2_here = 0
        skipped = 0
        for name, body in parsed:
            if not isinstance(body, list):
                continue
            if skip_collisions and name.lower() in l4d2_names:
                skipped += 1
                continue
            meta = extract_operator_metadata(body)
            if meta:
                all_ops[name] = meta
                v2_here += 1
            out_blocks.append(format_kv_v1_entry(name, body))
            out_blocks.append("")
            written += 1

        out_path = os.path.join(args.out_dir, out_name)
        with open(out_path, "w", encoding="utf-8", newline="\n") as f:
            f.write("\n".join(out_blocks))
        generated_files.append(f"scripts/{out_name}")
        total_entries += written
        total_v2 += v2_here
        print(f"  {out_name}: {written} entries ({v2_here} with ops, {skipped} L4D2 collisions skipped)")

    # Write companion ins_sounds_ops.txt
    ops_lines = [
        "// Auto-generated by src/utils/ins2_flatten_sounds.py",
        "// Extracted INS2 operator_stacks metadata for client playback (ins_sound.cpp).",
        '"ins_sounds_ops"',
        "{",
    ]
    for entry_name in sorted(all_ops.keys()):
        meta = all_ops[entry_name]
        ops_lines.append(f'\t"{escape_kv(entry_name)}"')
        ops_lines.append("\t{")
        for mk, mv in sorted(meta.items()):
            ops_lines.append(f'\t\t"{escape_kv(mk)}"\t\t"{escape_kv(mv)}"')
        ops_lines.append("\t}")
    ops_lines.append("}")
    ops_lines.append("")
    ops_path = os.path.join(args.out_dir, "ins_sounds_ops.txt")
    with open(ops_path, "w", encoding="utf-8", newline="\n") as f:
        f.write("\n".join(ops_lines))

    # Write merged game_sounds_manifest.txt preserving L4D2 manifest verbatim + appending INS2 files
    if l4d2_manifest_text:
        close_idx = l4d2_manifest_text.rfind("}")
        if close_idx != -1:
            append_block = ["\n\t// INS2 flattened sound scripts (L4I2)"]
            for gf in generated_files:
                append_block.append(f'\t"precache_file"\t\t"{gf}"')
            append_block.append("}\n")
            merged = l4d2_manifest_text[:close_idx] + "\n".join(append_block)
            manifest_path = os.path.join(args.out_dir, "game_sounds_manifest.txt")
            with open(manifest_path, "w", encoding="utf-8", newline="\n") as f:
                f.write(merged)

    print(
        f"Done: {len(generated_files)} flattened sound scripts, {total_entries} total entries, "
        f"{total_v2} operator-stack entries written to ins_sounds_ops.txt."
    )


if __name__ == "__main__":
    main()

"""MSVC x64 RTTI and vtable extractor for INS2 server.dll / client.dll (IDA Python).

Usage inside IDA Python (or via `dsm` `db.exec(open(...).read())`):
    Runs `main()` automatically when executed as a script and prints structured
    RTTI hierarchy and vtable slot diffs (slot index, EA, size, status vs base,
    and string/callee hints) for all L4I2 §2.1 target classes.

Read-only: never modifies, renames, or comments the IDA database.
"""

import re
import struct
import idaapi
import ida_bytes
import ida_funcs
import ida_name
import ida_segment
import ida_xref
import idautils


# Target classes from L4I2_PORT_PLAN.md §2.1: (class_name, [base_names_to_diff])
SERVER_TARGETS = [
    ("CINSPlayer", ["CBaseMultiplayerPlayer", "CBasePlayer"]),
    ("CINSNextBot", ["NextBotPlayer<CINSPlayer>", "CINSPlayer"]),
    ("CINSBotLocomotion", ["PlayerLocomotion"]),
    ("CINSBotBody", ["PlayerBody"]),
    ("CINSGameMovement", ["CGameMovement"]),
    ("CINSPlayerShared", []),
    ("CINSPlayerAnimState", ["CMultiPlayerAnimState"]),
    ("CINSWeapon", ["CBaseCombatWeapon"]),
    ("CINSWeaponBallistic", ["CINSWeapon"]),
    ("CINSWeaponMeleeBase", ["CINSWeapon"]),
    ("CINSWeaponRocketBase", ["CINSWeapon"]),
    ("CINSGrenadeBase", ["CINSWeapon"]),
    ("CINSViewModel", ["CBaseViewModel"]),
]

CLIENT_TARGETS = [
    ("C_INSPlayer", ["C_BasePlayer"]),
    ("CINSPlayerAnimState", ["CMultiPlayerAnimState"]),
    ("C_INSWeapon", ["C_BaseCombatWeapon"]),
    ("C_INSWeaponBallistic", ["C_INSWeapon"]),
    ("C_INSViewModel", ["C_BaseViewModel"]),
    ("CINSInput", ["CInput"]),
    ("CINSPrediction", ["CPrediction"]),
    ("CINSViewRender", ["CViewRender"]),
    ("ClientModeINSNormal", ["ClientModeShared"]),
    ("CHudWeaponInfo_ClipCount", ["CHudElement"]),
    ("CHudWeaponInfo_FireMode", ["CHudElement"]),
    ("CHudWeaponSelection", ["CHudElement"]),
    ("CHudDamageIndicator", ["CHudElement"]),
]


def _get_segment_range(name):
    for i in range(ida_segment.get_segm_qty()):
        seg = ida_segment.getnseg(i)
        if seg and ida_segment.get_segm_name(seg) == name:
            return (seg.start_ea, seg.end_ea)
    return None


def _read_cstr(ea, max_len=256):
    raw = ida_bytes.get_bytes(ea, max_len)
    if not raw:
        return ""
    nul = raw.find(b"\x00")
    if nul != -1:
        raw = raw[:nul]
    try:
        return raw.decode("ascii", errors="replace")
    except Exception:
        return ""

def _demangle_rtti_name(raw_name):
    """Turn MSVC TypeDescriptor name like `.?AVCINSPlayer@@` into `CINSPlayer`."""
    if not raw_name.startswith(".?AV") and not raw_name.startswith(".?AU"):
        return raw_name
    body = raw_name[4:]
    if body.endswith("@@"):
        body = body[:-2]
    # Handle template instantiations like ?$NextBotPlayer@VCINSPlayer@@
    m = re.match(r"^\?\$([^@]+)@V([^@]+)@+$", body)
    if m:
        return f"{m.group(1)}<{m.group(2)}>"
    # Nested classes appear reversed separated by '@'
    if "@" in body and not body.startswith("?$"):
        parts = [p for p in body.split("@") if p]
        return "::".join(reversed(parts))
    return body


def scan_rtti_vtables():
    """Scan `.rdata` for MSVC x64 CompleteObjectLocators and their vtables.

    Returns dict: class_name -> list of vtable info dicts:
        {
            "name": str,
            "raw_name": str,
            "vtable": int,
            "col": int,
            "offset": int,
            "bases": [str, ...],
            "slots": [int, ...],
        }
    """
    base = idaapi.get_imagebase()
    text_rng = _get_segment_range(".text")
    rdata_rng = _get_segment_range(".rdata")
    if not text_rng or not rdata_rng:
        raise RuntimeError("Missing .text or .rdata segment")
    t_start, t_end = text_rng
    r_start, r_end = rdata_rng

    rdata_bytes = ida_bytes.get_bytes(r_start, r_end - r_start)
    rdata_len = len(rdata_bytes)

    # Pass 1: find valid x64 CompleteObjectLocators in .rdata
    # Layout: uint32 sig(1), uint32 offset, uint32 cdOffset, int32 pTypeDesc, int32 pClassDesc, int32 pSelf
    cols = {}
    for off in range(0, rdata_len - 24, 4):
        sig, v_off, cd_off, p_td, p_cd, p_self = struct.unpack_from("<IIIiii", rdata_bytes, off)
        if sig != 1:
            continue
        col_ea = r_start + off
        if base + p_self != col_ea:
            continue
        td_ea = base + p_td
        cd_ea = base + p_cd
        if not (r_start <= cd_ea < r_end):
            continue
        # TypeDescriptor lives in .data (usually) and its name starts with ".?A"
        td_name_raw = _read_cstr(td_ea + 16, 256)
        if not (td_name_raw.startswith(".?AV") or td_name_raw.startswith(".?AU")):
            continue
        cols[col_ea] = (v_off, cd_off, td_ea, cd_ea, td_name_raw)

    # Pass 2: scan qword-aligned slots in .rdata for pointers to known COLs.
    # Each vtable starts at col_ptr_ea + 8.
    vtable_starts = []
    for off in range(0, rdata_len - 16, 8):
        val = struct.unpack_from("<Q", rdata_bytes, off)[0]
        if val in cols:
            first_slot = struct.unpack_from("<Q", rdata_bytes, off + 8)[0]
            if t_start <= first_slot < t_end:
                vtable_starts.append((r_start + off + 8, val))

    vtable_col_ptr_eas = set(vt_ea - 8 for vt_ea, _ in vtable_starts)

    # Helper to parse ClassHierarchyDescriptor -> ordered base class names
    chd_cache = {}

    def get_bases(cd_ea):
        if cd_ea in chd_cache:
            return chd_cache[cd_ea]
        hdr = ida_bytes.get_bytes(cd_ea, 16)
        if not hdr or len(hdr) < 16:
            chd_cache[cd_ea] = []
            return []
        _sig, _attr, num_bases, p_arr = struct.unpack("<IIIi", hdr)
        if num_bases > 128:
            chd_cache[cd_ea] = []
            return []
        arr_ea = base + p_arr
        arr_bytes = ida_bytes.get_bytes(arr_ea, num_bases * 4)
        if not arr_bytes:
            chd_cache[cd_ea] = []
            return []
        bases = []
        for i in range(num_bases):
            bcd_rva = struct.unpack_from("<i", arr_bytes, i * 4)[0]
            bcd_ea = base + bcd_rva
            td_rva_bytes = ida_bytes.get_bytes(bcd_ea, 4)
            if not td_rva_bytes:
                continue
            td_rva = struct.unpack("<i", td_rva_bytes)[0]
            bname = _demangle_rtti_name(_read_cstr(base + td_rva + 16, 256))
            bases.append(bname)
        chd_cache[cd_ea] = bases
        return bases

    # Pass 3: extract slot pointers for each vtable
    by_class = {}
    for vt_ea, col_ea in vtable_starts:
        v_off, _cd_off, _td_ea, cd_ea, raw_name = cols[col_ea]
        cls_name = _demangle_rtti_name(raw_name)
        slots = []
        cur = vt_ea
        while cur + 8 <= r_end:
            if cur in vtable_col_ptr_eas:
                break
            if cur in cols:
                break
            off = cur - r_start
            ptr = struct.unpack_from("<Q", rdata_bytes, off)[0]
            if not (t_start <= ptr < t_end):
                break
            slots.append(ptr)
            cur += 8

        entry = {
            "name": cls_name,
            "raw_name": raw_name,
            "vtable": vt_ea,
            "col": col_ea,
            "offset": v_off,
            "bases": get_bases(cd_ea),
            "slots": slots,
        }
        by_class.setdefault(cls_name, []).append(entry)

    return by_class


def get_primary_vtable(by_class, cls_name):
    entries = by_class.get(cls_name, [])
    for e in entries:
        if e["offset"] == 0:
            return e
    return entries[0] if entries else None


def analyze_function_hints(ea, rdata_rng, max_strings=4):
    """Return (func_size, strings_list, callee_count, named_callees) for a function EA."""
    f = ida_funcs.get_func(ea)
    if not f:
        return (0, [], 0, [])
    f_size = f.end_ea - f.start_ea
    r_start, r_end = rdata_rng
    strings = []
    seen_str = set()
    callees = set()
    named_callees = []

    for head in idautils.Heads(f.start_ea, f.end_ea):
        for xref in idautils.XrefsFrom(head, 0):
            to = xref.to
            if xref.type in (ida_xref.fl_CN, ida_xref.fl_CF):
                if to != ea:
                    callees.add(to)
                    nm = ida_name.get_name(to)
                    if nm and not nm.startswith(("sub_", "loc_", "j_sub_", "nullsub_")):
                        if nm not in named_callees and len(named_callees) < 4:
                            named_callees.append(nm)
            elif xref.type in (ida_xref.dr_O, ida_xref.dr_R):
                if r_start <= to < r_end and to not in seen_str:
                    s = _read_cstr(to, 96)
                    if len(s) >= 3 and all(32 <= ord(c) < 127 for c in s):
                        seen_str.add(to)
                        strings.append(s)
                        if len(strings) >= max_strings:
                            break
    return (f_size, strings, len(callees), named_callees)


def diff_vtable(cls_entry, base_entry, rdata_rng):
    """Compare cls_entry slots against base_entry (or None)."""
    cls_slots = cls_entry["slots"]
    base_slots = base_entry["slots"] if base_entry else []
    n_base = len(base_slots)
    rows = []
    n_override = 0
    n_new = 0
    n_inherited = 0

    for idx, ea in enumerate(cls_slots):
        if base_entry is None:
            kind = "slot"
            base_ea = None
        elif idx >= n_base:
            kind = "new"
            base_ea = None
            n_new += 1
        elif ea == base_slots[idx]:
            kind = "inherited"
            base_ea = base_slots[idx]
            n_inherited += 1
        else:
            kind = "override"
            base_ea = base_slots[idx]
            n_override += 1

        if kind in ("override", "new", "slot"):
            f_size, strs, n_callees, named = analyze_function_hints(ea, rdata_rng)
            rows.append({
                "slot": idx,
                "ea": ea,
                "base_ea": base_ea,
                "kind": kind,
                "size": f_size,
                "strings": strs,
                "callees": n_callees,
                "named_callees": named,
            })

    return {
        "total": len(cls_slots),
        "base_total": n_base,
        "overrides": n_override,
        "new": n_new,
        "inherited": n_inherited,
        "rows": rows,
    }


def detect_binary_kind(by_class):
    if "CINSGameMovement" in by_class and "CINSPlayer" in by_class:
        return "server"
    if "C_INSPlayer" in by_class and "CINSInput" in by_class:
        return "client"
    root = (idaapi.get_root_filename() or "").lower()
    return "client" if "client" in root else "server"


def main(verbose_classes=None):
    by_class = scan_rtti_vtables()
    rdata_rng = _get_segment_range(".rdata")
    kind = detect_binary_kind(by_class)
    prefix = "S" if kind == "server" else "C"
    targets = SERVER_TARGETS if kind == "server" else CLIENT_TARGETS

    print(f"=== INS2 {kind}.dll RTTI Vtable Dump ({len(by_class)} RTTI classes found) ===")
    print()

    for cls_name, base_names in targets:
        entry = get_primary_vtable(by_class, cls_name)
        if not entry:
            print(f"[MISSING] {cls_name}")
            continue
        bases_str = " -> ".join(entry["bases"][:6])
        print(f"## {cls_name}  vtable={prefix}:{hex(entry['vtable'])}  slots={len(entry['slots'])}  RTTI=[{bases_str}]")

        if not base_names:
            diff = diff_vtable(entry, None, rdata_rng)
            for r in diff["rows"]:
                hint = ", ".join(repr(s) for s in r["strings"])
                print(f"  slot {r['slot']:3d}  {prefix}:{hex(r['ea'])}  size={r['size']:4d}  callees={r['callees']:2d}  {hint}")
            print()
            continue

        for b_idx, bname in enumerate(base_names):
            base_entry = get_primary_vtable(by_class, bname)
            if not base_entry:
                print(f"  vs {bname}: [BASE NOT FOUND]")
                continue
            diff = diff_vtable(entry, base_entry, rdata_rng)
            print(
                f"  vs {bname} ({prefix}:{hex(base_entry['vtable'])}, {diff['base_total']} slots): "
                f"{diff['overrides']} overrides, {diff['new']} new, {diff['inherited']} inherited"
            )
            # Only print full per-slot table against the primary (first) base
            if b_idx == 0 and (verbose_classes is None or cls_name in verbose_classes):
                for r in diff["rows"]:
                    tag = "OVR" if r["kind"] == "override" else "NEW"
                    base_str = f"base={prefix}:{hex(r['base_ea'])}" if r["base_ea"] else "base=None"
                    hint_parts = []
                    if r["strings"]:
                        hint_parts.append("str=" + "; ".join(repr(s) for s in r["strings"]))
                    if r["named_callees"]:
                        hint_parts.append("call=" + ",".join(r["named_callees"]))
                    hint = "  " + " | ".join(hint_parts) if hint_parts else ""
                    print(
                        f"    [{tag}] slot {r['slot']:3d}  {prefix}:{hex(r['ea'])}  "
                        f"size={r['size']:4d}  {base_str}{hint}"
                    )
        print()

    return by_class


if __name__ == "__main__" or True:
    main()

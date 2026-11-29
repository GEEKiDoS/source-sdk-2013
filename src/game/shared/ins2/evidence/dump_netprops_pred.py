"""INS2 SendTable / RecvTable & Prediction DataMap extractor (IDA Python).

Usage inside IDA Python (or via `dsm` `db.exec(open(...).read())`):
    Runs `main()` automatically when executed as a script.
    Auto-detects `server.dll` vs `client.dll`:
      - On `server.dll`: scans all `SendTable::Construct` calls to index every
        SendTable, then decodes all `SendProp*` calls (name, prop type, offset,
        size, nBits, flags, low/high, proxy, subtable, array element prop) for
        all target §2.3 / §2.6 SendTables and their INS2 subtables.
      - On `client.dll`: scans all `RecvTable::Construct` calls to index every
        RecvTable, decodes all `RecvProp*` calls for all matching RecvTables,
        AND decodes `BEGIN_PREDICTION_DATA` / `typedescription_t` arrays for
        C_INSPlayer, CINSPlayerShared, C_INSWeapon, C_INSWeaponBallistic,
        C_INSWeaponMeleeBase, C_INSWeaponRocketBase, C_INSGrenadeBase, and
        C_INSViewModel.

Read-only: never modifies, renames, or comments the IDA database.
"""

import math
import struct
import ida_bytes
import ida_funcs
import ida_nalt
import ida_name
import ida_ua
import idautils
import idc


# ---------------------------------------------------------------------------
# Binary-specific helper addresses (verified in INS2 x64 server.dll/client.dll)
# ---------------------------------------------------------------------------

SRV_HELPERS = {
    "SendTable_Construct": 0x1800DEA20,
    "SendPropAngle":       0x1800DEAB0,
    "SendPropArray3":      0x1800DEBC0,
    "SendPropDataTable":   0x1800DF2F0,
    "SendPropExclude":     0x1800DF390,
    "SendPropFloat":       0x1800DF3F0,
    "SendPropInt":         0x1800DF5D0,
    "SendPropVector":      0x1800DF8C0,
    "SendPropUtlVector":   0x1800DFC10,
    "SendPropBool":        0x180201660,
    "SendPropEHandle":     0x1802016A0,
    "SendPropIntMinusOne": 0x1802016E0,
    "SendPropTime":        0x180201760,
    "Q_log2":              0x18043F700,
}

SRV_HELPER_BY_EA = {ea: name for name, ea in SRV_HELPERS.items()}

SRV_PROXIES = {
    0x180090DB0: "SendProxy_SendLocalWeaponDataTable",
    0x1800A5890: "SendProxy_Origin",
    0x1800DF9B0: "SendProxy_AngleToFloat",
    0x1800DF9E0: "SendProxy_Int32/Float32",
    0x1800DF9F0: "SendProxy_DataTablePtrToDataTable",
    0x1800DFA00: "SendProxy_DataTableToDataTable",
    0x1800DFA10: "SendProxy_Int16ToInt32",
    0x1800DFA20: "SendProxy_Int8ToInt32",
    0x1800DFAD0: "SendProxy_Int64ToInt64",
    0x1800DFAF0: "SendProxy_VectorToVector",
    0x1801B5630: "SendProxy_SendLocalDataTable",
    0x1801B5650: "SendProxy_SendNonLocalDataTable",
    0x1802017B0: "SendProxy_EHandleToInt",
    0x180201800: "SendProxy_IntAddOne",
    0x180348660: "SendProxy_AllowHT",
    0x180348690: "SendProxy_SendInEyeObserverDataTable",
    0x180380160: "SendProxy_PlayerInventoryLocal",
}

CLI_HELPERS = {
    "RecvTable_Construct": 0x18014DD60,
    "RecvPropArray3":      0x18014DDD0,
    "RecvPropDataTable":   0x18014DF80,
    "RecvPropFloat":       0x18014DFD0,
    "RecvPropInt":         0x18014E020,
    "RecvPropVector":      0x18014E120,
    "RecvPropUtlVector":   0x18014E350,
    "RecvPropBoolOrInt":   0x1801F5060,
    "RecvPropIntProxy":    0x1801F5090,
    "RecvPropTime":        0x1801F50C0,
}

CLI_HELPER_BY_EA = {ea: name for name, ea in CLI_HELPERS.items()}

CLI_PROXIES = {
    0x18014DD80: "RecvProxy_DataTableToDataTable",
    0x18014E170: "RecvProxy_Int32/Float32",
    0x18014E180: "RecvProxy_Int32ToInt16",
    0x18014E190: "RecvProxy_Int32ToInt8",
    0x18014E1A0: "RecvProxy_Int64ToInt64",
    0x18014E200: "RecvProxy_VectorToVector",
    0x1801F50F0: "RecvProxy_IntSubOne",
    0x1801F5100: "RecvProxy_IntToEHandle",
    0x1802C5C50: "RecvProxy_AllowHT",
    0x1802C5C60: "RecvProxy_FlashDuration",
    0x18039D550: "RecvProxy_WeaponDefinitionHandle",
}

# Target tables in display order (core §2.3 & §2.6 + directly referenced INS2 subtables)
TARGET_TABLES = [
    "DT_INSPlayerShared",
    "DT_INSSharedLocalPlayerExclusive",
    "DT_INSPlayer",
    "DT_INSLocalPlayerExclusive",
    "DT_INSNonLocalPlayerExclusive",
    "DT_INSInEyeObserverExclusive",
    "DT_PlayerInventory",
    "DT_PlayerInventoryLocal",
    "DT_WeaponPurchases",
    "DT_INSWeapon",
    "DT_LocalActiveINSWeaponBase",
    "DT_INSWeaponBallistic",
    "DT_LocalActiveINSWeaponBallistic",
    "DT_INSGrenadeBase",
    "DT_INSWeaponMeleeBase",
    "DT_INSWeaponRocketBase",
    "DT_INSViewModel",
]

# Target prediction classes on client.dll
# Tuple: (display_name, vtable_symbol_or_None, fallback_datamap_name)
PRED_TARGETS = [
    ("C_INSPlayer",           "??_7C_INSPlayer@@6B@",           "C_INSPlayer"),
    ("CINSPlayerShared",      None,                             "CINSPlayerShared"),
    ("C_INSWeapon",           "??_7C_INSWeapon@@6B@",           "CINSWeapon"),
    ("C_INSWeaponBallistic",  "??_7C_INSWeaponBallistic@@6B@",  "CINSWeaponBallistic"),
    ("C_INSWeaponMeleeBase",  "??_7C_INSWeaponMeleeBase@@6B@",  "CINSWeaponMeleeBase"),
    ("C_INSWeaponRocketBase", "??_7C_INSWeaponRocketBase@@6B@", "CINSWeaponRocketBase"),
    ("C_INSGrenadeBase",      "??_7C_INSGrenadeBase@@6B@",      "CINSGrenadeBase"),
    ("C_INSViewModel",        "??_7C_INSViewModel@@6B@",        "CINSViewModel"),
]

GET_PRED_DESC_MAP_VSLOT = 17  # Verified on C_INSPlayer & C_INSWeapon vtables (+0x88)


# ---------------------------------------------------------------------------
# Source Engine constants (dt_common.h & datamap.h)
# ---------------------------------------------------------------------------

SPROP_BITS = [
    (1 << 0,  "UNSIGNED"),
    (1 << 1,  "COORD"),
    (1 << 2,  "NOSCALE"),
    (1 << 3,  "ROUNDDOWN"),
    (1 << 4,  "ROUNDUP"),
    (1 << 5,  "NORMAL"),
    (1 << 6,  "EXCLUDE"),
    (1 << 7,  "XYZE"),
    (1 << 8,  "INSIDEARRAY"),
    (1 << 9,  "PROXY_ALWAYS_YES"),
    (1 << 10, "IS_A_VECTOR_ELEM"),
    (1 << 11, "COLLAPSIBLE"),
    (1 << 12, "COORD_MP"),
    (1 << 13, "COORD_MP_LP"),
    (1 << 14, "COORD_MP_INT"),
    (1 << 15, "CELL_COORD"),
    (1 << 16, "CELL_COORD_LP"),
    (1 << 17, "CELL_COORD_INT"),
    (1 << 18, "CHANGES_OFTEN"),
    (1 << 19, "VARINT"),
    (1 << 20, "ENCODED_AGAINST_TICKCOUNT"),
]

FIELD_TYPES = {
    0: "FIELD_VOID",
    1: "FIELD_FLOAT",
    2: "FIELD_STRING",
    3: "FIELD_VECTOR",
    4: "FIELD_QUATERNION",
    5: "FIELD_INTEGER",
    6: "FIELD_BOOLEAN",
    7: "FIELD_SHORT",
    8: "FIELD_CHARACTER",
    9: "FIELD_COLOR32",
    10: "FIELD_EMBEDDED",
    11: "FIELD_CUSTOM",
    12: "FIELD_CLASSPTR",
    13: "FIELD_EHANDLE",
    14: "FIELD_EDICT",
    15: "FIELD_POSITION_VECTOR",
    16: "FIELD_TIME",
    17: "FIELD_TICK",
    18: "FIELD_MODELNAME",
    19: "FIELD_SOUNDNAME",
    20: "FIELD_INPUT",
    21: "FIELD_FUNCTION",
    22: "FIELD_VMATRIX",
    23: "FIELD_VMATRIX_WORLDSPACE",
    24: "FIELD_MATRIX3X4_WORLDSPACE",
    25: "FIELD_INTERVAL",
    26: "FIELD_MODELINDEX",
    27: "FIELD_MATERIALINDEX",
    28: "FIELD_VECTOR2D",
    29: "FIELD_INTEGER64",
    30: "FIELD_VECTOR4D",
}

FTYPEDESC_BITS = [
    (0x0001, "GLOBAL"),
    (0x0002, "SAVE"),
    (0x0004, "KEY"),
    (0x0008, "INPUT"),
    (0x0010, "OUTPUT"),
    (0x0020, "FUNCTIONTABLE"),
    (0x0040, "PTR"),
    (0x0080, "OVERRIDE"),
    (0x0100, "INSENDTABLE"),
    (0x0200, "PRIVATE"),
    (0x0400, "NOERRORCHECK"),
    (0x0800, "MODELINDEX"),
    (0x1000, "INDEX"),
    (0x2000, "VIEW_OTHER_PLAYER"),
    (0x4000, "VIEW_OWN_TEAM"),
    (0x8000, "VIEW_NEVER"),
]

HIGH_DEFAULT = -121121.121121


def fmt_flags(val, bit_table):
    if val is None:
        return "?"
    if val == 0:
        return "0"
    names = []
    rem = val
    for bit, name in bit_table:
        if rem & bit:
            names.append(name)
            rem &= ~bit
    if rem:
        names.append(f"0x{rem:X}")
    return f"0x{val:X} ({'|'.join(names)})"


def s32(val):
    if not isinstance(val, int):
        return None
    val &= 0xFFFFFFFF
    return val - 0x100000000 if (val & 0x80000000) else val


def u32_to_f32(val):
    if isinstance(val, float):
        return val
    if not isinstance(val, int):
        return None
    return struct.unpack("<f", struct.pack("<I", val & 0xFFFFFFFF))[0]


def fmt_float(val):
    if val is None:
        return "-"
    f = u32_to_f32(val)
    if math.isnan(f):
        return "NaN"
    if abs(f - HIGH_DEFAULT) < 0.05:
        return "HIGH_DEFAULT"
    return f"{f:g}"


def read_cstr(ea):
    if not isinstance(ea, int) or ea == 0:
        return None
    if not ida_bytes.is_mapped(ea):
        return None
    raw = ida_bytes.get_strlit_contents(ea, -1, 0)
    if raw is not None:
        return raw.decode("utf-8", errors="replace")
    # Fallback manual scan up to 256 bytes
    out = bytearray()
    for i in range(256):
        b = ida_bytes.get_byte(ea + i)
        if b == 0:
            break
        if b < 0x20 or b >= 0x7F:
            return None
        out.append(b)
    return out.decode("ascii") if out else None


# ---------------------------------------------------------------------------
# x64 register & stack-slot forward symbolic tracker
# ---------------------------------------------------------------------------

_REG_MAP = {
    "al": "rax", "ah": "rax", "ax": "rax", "eax": "rax", "rax": "rax",
    "bl": "rbx", "bh": "rbx", "bx": "rbx", "ebx": "rbx", "rbx": "rbx",
    "cl": "rcx", "ch": "rcx", "cx": "rcx", "ecx": "rcx", "rcx": "rcx",
    "dl": "rdx", "dh": "rdx", "dx": "rdx", "edx": "rdx", "rdx": "rdx",
    "sil": "rsi", "si": "rsi", "esi": "rsi", "rsi": "rsi",
    "dil": "rdi", "di": "rdi", "edi": "rdi", "rdi": "rdi",
    "bpl": "rbp", "bp": "rbp", "ebp": "rbp", "rbp": "rbp",
    "spl": "rsp", "sp": "rsp", "esp": "rsp", "rsp": "rsp",
}
for _i in range(8, 16):
    for _sfx in ("", "d", "w", "b"):
        _REG_MAP[f"r{_i}{_sfx}"] = f"r{_i}"
for _i in range(16):
    _REG_MAP[f"xmm{_i}"] = f"xmm{_i}"

_VOLATILE = (
    "rax", "rcx", "rdx", "r8", "r9", "r10", "r11",
    "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5",
)


_X64_REG_NAMES = [
    "rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi",
    "r8",  "r9",  "r10", "r11", "r12", "r13", "r14", "r15",
]


def _canon_reg(op_str):
    return _REG_MAP.get(op_str.strip().lower())


def _signed64(v):
    v &= 0xFFFFFFFFFFFFFFFF
    return v - (1 << 64) if (v & (1 << 63)) else v


def _decode_displ(op):
    """For o_displ / o_phrase, return (base_reg_name_or_None, index_reg_name_or_None, scale, disp)."""
    disp = _signed64(op.addr) if op.type == ida_ua.o_displ else 0
    if op.specflag1 == 0:
        base = _X64_REG_NAMES[op.reg] if 0 <= op.reg < 16 else None
        return base, None, 1, disp
    sib = op.specflag2 & 0xFF
    base_id = (sib & 7) | ((op.specflag3 & 1) << 3)
    idx_id = ((sib >> 3) & 7) | (((op.specflag3 >> 1) & 1) << 3)
    scale = 1 << ((sib >> 6) & 3)
    base = _X64_REG_NAMES[base_id] if 0 <= base_id < 16 else None
    idx = None if idx_id == 4 else (_X64_REG_NAMES[idx_id] if 0 <= idx_id < 16 else None)
    return base, idx, scale, disp


def _resolve_addr(op, regs):
    """Resolve effective address of an o_displ / o_phrase operand using symbolic regs."""
    base, idx, scale, disp = _decode_displ(op)
    if not base or idx is not None:
        return None
    bval = regs.get(base)
    if isinstance(bval, int):
        return (bval + disp) & 0xFFFFFFFFFFFFFFFF
    if isinstance(bval, tuple) and bval[0] == "sp":
        return ("sp", bval[1] + disp)
    return None


def _eval_src(ea, insn, op_idx, regs, stack):
    op = insn.ops[op_idx]
    t = op.type
    mnem = insn.get_canon_mnem()
    if t == ida_ua.o_imm:
        return op.value & 0xFFFFFFFFFFFFFFFF
    if t == ida_ua.o_reg:
        r = _canon_reg(idc.print_operand(ea, op_idx))
        return regs.get(r)
    if t == ida_ua.o_mem:
        addr = op.addr
        if mnem == "lea":
            return addr
        if ida_bytes.is_mapped(addr):
            if mnem == "movss" or op.dtype == ida_ua.dt_dword:
                return ida_bytes.get_dword(addr)
            return ida_bytes.get_qword(addr)
        return addr
    if t in (ida_ua.o_displ, ida_ua.o_phrase):
        eff = _resolve_addr(op, regs)
        if mnem == "lea":
            return eff
        if isinstance(eff, tuple) and eff[0] == "sp":
            return stack.get(eff[1])
    return None


def _trace_function_calls(func_ea, helper_by_ea):
    """Forward-trace a SendTable/RecvTable constructor and return list of
    (call_ea, helper_name, args_dict) for every call to helper_by_ea."""
    f = ida_funcs.get_func(func_ea)
    if not f:
        return []

    regs = {"rsp": ("sp", 0)}
    stack = {}
    calls = []

    ea = f.start_ea
    while ea < f.end_ea and ea != idc.BADADDR:
        insn = ida_ua.insn_t()
        size = ida_ua.decode_insn(insn, ea)
        if size <= 0:
            ea = idc.next_head(ea, f.end_ea)
            continue

        mnem = insn.get_canon_mnem()
        op0_t = insn.ops[0].type

        if mnem == "call":
            tgt = idc.get_operand_value(ea, 0)
            hname = helper_by_ea.get(tgt)
            if hname == "Q_log2":
                arg0 = regs.get("rcx")
                ret = int(math.log2(arg0)) if isinstance(arg0, int) and arg0 > 0 else None
                for vr in _VOLATILE:
                    regs.pop(vr, None)
                if ret is not None:
                    regs["rax"] = ret
            elif hname is not None:
                sp_cur = regs.get("rsp")
                sp_off = sp_cur[1] if isinstance(sp_cur, tuple) and sp_cur[0] == "sp" else 0
                args = {
                    "rcx": regs.get("rcx"),
                    "rdx": regs.get("rdx"),
                    "r8":  regs.get("r8"),
                    "r9":  regs.get("r9"),
                    "xmm0": regs.get("xmm0"),
                    "xmm1": regs.get("xmm1"),
                    "xmm2": regs.get("xmm2"),
                    "xmm3": regs.get("xmm3"),
                }
                for slot in range(0x20, 0x60, 8):
                    args[f"stk_{slot:x}"] = stack.get(sp_off + slot)
                calls.append((ea, hname, args))
                ret_a1 = regs.get("rcx")
                for vr in _VOLATILE:
                    regs.pop(vr, None)
                if ret_a1 is not None:
                    regs["rax"] = ret_a1
            else:
                for vr in _VOLATILE:
                    regs.pop(vr, None)
        elif mnem == "push":
            sp_cur = regs.get("rsp")
            if isinstance(sp_cur, tuple) and sp_cur[0] == "sp":
                regs["rsp"] = ("sp", sp_cur[1] - 8)
        elif mnem == "pop":
            sp_cur = regs.get("rsp")
            if isinstance(sp_cur, tuple) and sp_cur[0] == "sp":
                regs["rsp"] = ("sp", sp_cur[1] + 8)
            if op0_t == ida_ua.o_reg:
                r0 = _canon_reg(idc.print_operand(ea, 0))
                if r0 and r0 != "rsp":
                    regs.pop(r0, None)
        elif mnem in ("xor", "xorps", "pxor", "xorpd"):
            if op0_t == ida_ua.o_reg and insn.ops[1].type == ida_ua.o_reg:
                r0 = _canon_reg(idc.print_operand(ea, 0))
                r1 = _canon_reg(idc.print_operand(ea, 1))
                if r0 and r0 == r1:
                    regs[r0] = 0
                elif r0:
                    regs.pop(r0, None)
        elif mnem in ("mov", "movzx", "movsx", "movsxd", "lea", "movss", "movsd", "movaps", "movups", "movdqa"):
            val = _eval_src(ea, insn, 1, regs, stack)
            if op0_t == ida_ua.o_reg:
                r0 = _canon_reg(idc.print_operand(ea, 0))
                if r0:
                    if val is not None:
                        regs[r0] = val
                    else:
                        regs.pop(r0, None)
            elif op0_t in (ida_ua.o_displ, ida_ua.o_phrase):
                eff = _resolve_addr(insn.ops[0], regs)
                if isinstance(eff, tuple) and eff[0] == "sp":
                    if val is not None:
                        stack[eff[1]] = val
                    else:
                        stack.pop(eff[1], None)
        elif mnem == "sub":
            if op0_t == ida_ua.o_reg and insn.ops[1].type == ida_ua.o_imm:
                r0 = _canon_reg(idc.print_operand(ea, 0))
                cur = regs.get(r0)
                if isinstance(cur, tuple) and cur[0] == "sp":
                    regs[r0] = ("sp", cur[1] - insn.ops[1].value)
                elif isinstance(cur, int):
                    regs[r0] = (cur - insn.ops[1].value) & 0xFFFFFFFFFFFFFFFF
                elif r0:
                    regs.pop(r0, None)
        elif mnem == "add":
            if op0_t == ida_ua.o_reg and insn.ops[1].type == ida_ua.o_imm:
                r0 = _canon_reg(idc.print_operand(ea, 0))
                cur = regs.get(r0)
                if isinstance(cur, tuple) and cur[0] == "sp":
                    regs[r0] = ("sp", cur[1] + insn.ops[1].value)
                elif isinstance(cur, int):
                    regs[r0] = (cur + insn.ops[1].value) & 0xFFFFFFFFFFFFFFFF
                elif r0:
                    regs.pop(r0, None)
        elif mnem == "inc":
            if op0_t == ida_ua.o_reg:
                r0 = _canon_reg(idc.print_operand(ea, 0))
                if r0 and isinstance(regs.get(r0), int):
                    regs[r0] = (regs[r0] + 1) & 0xFFFFFFFFFFFFFFFF
        elif mnem == "or":
            if op0_t == ida_ua.o_reg and insn.ops[1].type == ida_ua.o_imm:
                r0 = _canon_reg(idc.print_operand(ea, 0))
                imm = insn.ops[1].value & 0xFFFFFFFFFFFFFFFF
                if r0 and imm in (0xFFFFFFFF, 0xFFFFFFFFFFFFFFFF):
                    regs[r0] = 0xFFFFFFFFFFFFFFFF
                elif r0 and isinstance(regs.get(r0), int):
                    regs[r0] = (regs[r0] | imm) & 0xFFFFFFFFFFFFFFFF
                elif r0:
                    regs.pop(r0, None)
        elif mnem in ("shl", "shr", "sar", "and", "imul"):
            if op0_t == ida_ua.o_reg:
                r0 = _canon_reg(idc.print_operand(ea, 0))
                if r0:
                    regs.pop(r0, None)

        ea = idc.next_head(ea, f.end_ea)

    return calls


# ---------------------------------------------------------------------------
# Index all SendTables (server.dll) or RecvTables (client.dll)
# ---------------------------------------------------------------------------

def index_tables(construct_ea, helper_by_ea):
    """Returns (by_name: dict[str, list[dict]], by_table_ea: dict[int, dict])."""
    by_name = {}
    by_table_ea = {}
    seen_funcs = set()
    for ref in idautils.CodeRefsTo(construct_ea, 0):
        f = ida_funcs.get_func(ref)
        if not f or f.start_ea in seen_funcs:
            continue
        seen_funcs.add(f.start_ea)
        calls = _trace_function_calls(f.start_ea, {construct_ea: "Construct"})
        for call_ea, hname, args in calls:
            if hname != "Construct":
                continue
            tbl_ea = args.get("rcx")
            props_ea = args.get("rdx")
            n_props = s32(args.get("r8"))
            name_ea = args.get("r9")
            tname = read_cstr(name_ea) if isinstance(name_ea, int) else None
            if not tname or not isinstance(tbl_ea, int):
                continue
            info = {
                "name": tname,
                "table_ea": tbl_ea,
                "props_ea": props_ea,
                "n_props": n_props,
                "ctor_ea": f.start_ea,
                "call_ea": call_ea,
            }
            by_table_ea[tbl_ea] = info
            by_name.setdefault(tname, []).append(info)
    return by_name, by_table_ea


# ---------------------------------------------------------------------------
# Server SendTable decoder
# ---------------------------------------------------------------------------

def _fmt_proxy(ea, proxy_map, prefix):
    if not isinstance(ea, int) or ea == 0:
        return "-"
    nm = proxy_map.get(ea)
    if nm:
        return f"{nm} ({prefix}:0x{ea:X})"
    ida_nm = ida_name.get_name(ea)
    return f"{ida_nm} ({prefix}:0x{ea:X})" if ida_nm else f"{prefix}:0x{ea:X}"


def decode_sendtable(info, by_table_ea):
    calls = _trace_function_calls(info["ctor_ea"], SRV_HELPER_BY_EA)
    temp_props = {}  # stack_buf key -> decoded prop dict
    props = []

    for call_ea, hname, a in calls:
        if hname == "SendTable_Construct":
            continue
        dst = a.get("rcx")
        is_temp = isinstance(dst, tuple) and dst[0] == "sp"

        p = None
        if hname == "SendPropInt":
            # (out, name, offset, sizeofVar, nBits, flags, proxy, priority)
            name = read_cstr(a["rdx"])
            off = s32(a["r8"])
            sz = s32(a["r9"])
            nbits = s32(a["stk_20"])
            flags = s32(a["stk_28"])
            proxy = a["stk_30"]
            if nbits is not None and nbits <= 0 and sz is not None and sz > 0:
                eff_bits = sz * 8
            else:
                eff_bits = nbits
            ptype = "DPT_Int64" if sz == 8 else "DPT_Int"
            p = dict(name=name, type=ptype, offset=off, size=sz, nbits=eff_bits,
                     raw_nbits=nbits, flags=flags, low=None, high=None,
                     proxy=_fmt_proxy(proxy, SRV_PROXIES, "S"), subtable="-")

        elif hname == "SendPropBool":
            # (out, name, offset, sizeofVar) -> Int(nBits=1, flags=UNSIGNED)
            p = dict(name=read_cstr(a["rdx"]), type="DPT_Int(Bool)",
                     offset=s32(a["r8"]), size=s32(a["r9"]), nbits=1, raw_nbits=1,
                     flags=1, low=None, high=None, proxy="-", subtable="-")

        elif hname == "SendPropEHandle":
            # (out, name, offset, flags, sizeofVar, proxy) -> Int(sz=a5, nBits=21, flags=a4|1, proxy=a6)
            fl = s32(a["r9"])
            sz = s32(a["stk_20"])
            proxy = a["stk_28"]
            p = dict(name=read_cstr(a["rdx"]), type="DPT_Int(EHandle)",
                     offset=s32(a["r8"]), size=sz, nbits=21, raw_nbits=21,
                     flags=(fl | 1) if fl is not None else None, low=None, high=None,
                     proxy=_fmt_proxy(proxy, SRV_PROXIES, "S"), subtable="-")

        elif hname == "SendPropIntMinusOne":
            # (out, name, offset, sizeofVar, nBits, proxy) -> Int(flags=UNSIGNED, proxy=a6)
            nbits = s32(a["stk_20"])
            p = dict(name=read_cstr(a["rdx"]), type="DPT_Int(MinusOne)",
                     offset=s32(a["r8"]), size=s32(a["r9"]), nbits=nbits, raw_nbits=nbits,
                     flags=1, low=None, high=None,
                     proxy=_fmt_proxy(a["stk_28"], SRV_PROXIES, "S"), subtable="-")

        elif hname == "SendPropFloat":
            # (out, name, offset, sizeofVar, nBits, flags, fLow, fHigh, proxy, priority)
            nbits = s32(a["stk_20"])
            flags = s32(a["stk_28"])
            low = a["stk_30"]
            high = a["stk_38"]
            proxy = a["stk_40"]
            if nbits is not None and (nbits <= 0 or nbits == 32):
                flags = (flags | 4) if flags is not None else 4
            p = dict(name=read_cstr(a["rdx"]), type="DPT_Float",
                     offset=s32(a["r8"]), size=s32(a["r9"]), nbits=nbits, raw_nbits=nbits,
                     flags=flags, low=fmt_float(low), high=fmt_float(high),
                     proxy=_fmt_proxy(proxy, SRV_PROXIES, "S"), subtable="-")

        elif hname == "SendPropTime":
            # (out, name, offset, sizeofVar) -> Float(nBits=-1, flags=NOSCALE, low=0, high=HIGH_DEFAULT)
            p = dict(name=read_cstr(a["rdx"]), type="DPT_Float(Time)",
                     offset=s32(a["r8"]), size=s32(a["r9"]), nbits=-1, raw_nbits=-1,
                     flags=4, low="0", high="HIGH_DEFAULT",
                     proxy=_fmt_proxy(0x1800DF9E0, SRV_PROXIES, "S"), subtable="-")

        elif hname == "SendPropAngle":
            # (out, name, offset, sizeofVar, nBits, flags, proxy, priority)
            nbits = s32(a["stk_20"])
            flags = s32(a["stk_28"])
            if flags is not None:
                if nbits == 32:
                    flags |= 4
                flags |= 8  # SPROP_ROUNDDOWN
            p = dict(name=read_cstr(a["rdx"]), type="DPT_Float(Angle)",
                     offset=s32(a["r8"]), size=s32(a["r9"]), nbits=nbits, raw_nbits=nbits,
                     flags=flags, low="0", high="360",
                     proxy=_fmt_proxy(a["stk_30"], SRV_PROXIES, "S"), subtable="-")

        elif hname == "SendPropVector":
            # (out, name, offset, sizeofVar, nBits, flags, fLow, fHigh, proxy, priority)
            nbits = s32(a["stk_20"])
            flags = s32(a["stk_28"])
            low = a["stk_30"]
            high = a["stk_38"]
            proxy = a["stk_40"]
            if flags is not None and nbits == 32:
                flags |= 4
            p = dict(name=read_cstr(a["rdx"]), type="DPT_Vector",
                     offset=s32(a["r8"]), size=s32(a["r9"]), nbits=nbits, raw_nbits=nbits,
                     flags=flags, low=fmt_float(low), high=fmt_float(high),
                     proxy=_fmt_proxy(proxy, SRV_PROXIES, "S"), subtable="-")

        elif hname == "SendPropDataTable":
            # (out, name, offset, pTable, proxy, priority)
            sub_ea = a["r9"]
            sub_info = by_table_ea.get(sub_ea) if isinstance(sub_ea, int) else None
            sub_str = f"{sub_info['name']} (S:0x{sub_ea:X})" if sub_info else (f"S:0x{sub_ea:X}" if isinstance(sub_ea, int) else "?")
            proxy = a["stk_20"]
            flags = 0
            if proxy in (0x1800DFA00, 0x1800DF9F0):
                flags = 0x200  # SPROP_PROXY_ALWAYS_YES
            if proxy == 0x1800DFA00 and s32(a["r8"]) == 0:
                flags = 0x800  # SPROP_COLLAPSIBLE (wait: 2048 = 0x800 in INS2? binary sets 2048)
            p = dict(name=read_cstr(a["rdx"]), type="DPT_DataTable",
                     offset=s32(a["r8"]), size=0, nbits=0, raw_nbits=0,
                     flags=flags, low="-", high="-",
                     proxy=_fmt_proxy(proxy, SRV_PROXIES, "S"), subtable=sub_str)

        elif hname == "SendPropExclude":
            # (out, pDataTableName, pPropName)
            dt_name = read_cstr(a["rdx"])
            pr_name = read_cstr(a["r8"])
            p = dict(name=f"{dt_name}::{pr_name}", type="Exclude",
                     offset=0, size=0, nbits=0, raw_nbits=0,
                     flags=0x40, low="-", high="-", proxy="-", subtable=dt_name or "?")

        elif hname == "SendPropArray3":
            # (out, name, offset, sizeofVar, nElements, pArrayProp, dataTableProxy, priority)
            n_elem = s32(a["stk_20"])
            arr_prop_ref = a["stk_28"]
            elem = temp_props.get(arr_prop_ref)
            elem_desc = f"elem={elem['type']} bits={elem['nbits']} flags={fmt_flags(elem['flags'], SPROP_BITS)} proxy={elem['proxy']}" if elem else "elem=?"
            p = dict(name=read_cstr(a["rdx"]), type=f"DPT_Array3[{n_elem}]",
                     offset=s32(a["r8"]), size=s32(a["r9"]), nbits=elem["nbits"] if elem else 0,
                     raw_nbits=0, flags=elem["flags"] if elem else 0, low="-", high="-",
                     proxy=_fmt_proxy(a["stk_30"], SRV_PROXIES, "S"),
                     subtable=elem_desc)

        elif hname == "SendPropUtlVector":
            # (out, name, offset, sizeofVar, ensureCapFn, nMaxElements, pArrayProp, dataTableProxy)
            max_elem = s32(a["stk_28"])
            arr_prop_ref = a["stk_30"]
            elem = temp_props.get(arr_prop_ref)
            elem_desc = f"elem={elem['type']} bits={elem['nbits']} flags={fmt_flags(elem['flags'], SPROP_BITS)} proxy={elem['proxy']}" if elem else "elem=?"
            p = dict(name=read_cstr(a["rdx"]), type=f"DPT_UtlVector[max={max_elem}]",
                     offset=s32(a["r8"]), size=s32(a["r9"]), nbits=elem["nbits"] if elem else 0,
                     raw_nbits=0, flags=elem["flags"] if elem else 0, low="-", high="-",
                     proxy=_fmt_proxy(a["stk_38"], SRV_PROXIES, "S"),
                     subtable=elem_desc)

        if p is not None:
            if is_temp:
                temp_props[dst] = p
            else:
                if p["name"] != "should_never_see_this":
                    props.append(p)

    return props


# ---------------------------------------------------------------------------
# Client RecvTable decoder
# ---------------------------------------------------------------------------

def decode_recvtable(info, by_table_ea):
    calls = _trace_function_calls(info["ctor_ea"], CLI_HELPER_BY_EA)
    temp_props = {}
    last_temp = None
    props = []

    for call_ea, hname, a in calls:
        if hname == "RecvTable_Construct":
            continue
        dst = a.get("rcx")
        is_temp = isinstance(dst, tuple) and dst[0] == "sp"

        p = None
        if hname == "RecvPropInt":
            # (out, name, offset, sizeofVar, flags, proxy)
            sz = s32(a["r9"])
            ptype = "DPT_Int64" if sz == 8 else "DPT_Int"
            p = dict(name=read_cstr(a["rdx"]), type=ptype,
                     offset=s32(a["r8"]), size=sz, flags=s32(a["stk_20"]),
                     proxy=_fmt_proxy(a["stk_28"], CLI_PROXIES, "C"), subtable="-")

        elif hname == "RecvPropBoolOrInt":
            # (out, name, offset, sizeofVar) -> RecvPropInt(..., flags=0, proxy=default)
            sz = s32(a["r9"])
            ptype = "DPT_Int(Bool)" if sz == 1 else "DPT_Int"
            p = dict(name=read_cstr(a["rdx"]), type=ptype,
                     offset=s32(a["r8"]), size=sz, flags=0, proxy="-", subtable="-")

        elif hname == "RecvPropIntProxy":
            # (out, name, offset, sizeofVar, proxy)
            p = dict(name=read_cstr(a["rdx"]), type="DPT_Int(Proxy)",
                     offset=s32(a["r8"]), size=s32(a["r9"]), flags=0,
                     proxy=_fmt_proxy(a["stk_20"], CLI_PROXIES, "C"), subtable="-")

        elif hname == "RecvPropFloat":
            # (out, name, offset, sizeofVar, flags, proxy)
            p = dict(name=read_cstr(a["rdx"]), type="DPT_Float",
                     offset=s32(a["r8"]), size=s32(a["r9"]), flags=s32(a["stk_20"]),
                     proxy=_fmt_proxy(a["stk_28"], CLI_PROXIES, "C"), subtable="-")

        elif hname == "RecvPropTime":
            # (out, name, offset, sizeofVar) -> RecvPropFloat(..., flags=0, proxy=Int32/Float32)
            p = dict(name=read_cstr(a["rdx"]), type="DPT_Float(Time)",
                     offset=s32(a["r8"]), size=s32(a["r9"]), flags=0,
                     proxy=_fmt_proxy(0x18014E170, CLI_PROXIES, "C"), subtable="-")

        elif hname == "RecvPropVector":
            # (out, name, offset, sizeofVar, flags, proxy)
            p = dict(name=read_cstr(a["rdx"]), type="DPT_Vector",
                     offset=s32(a["r8"]), size=s32(a["r9"]), flags=s32(a["stk_20"]),
                     proxy=_fmt_proxy(a["stk_28"], CLI_PROXIES, "C"), subtable="-")

        elif hname == "RecvPropDataTable":
            # (out, name, offset, flags, pTable, proxy)
            sub_ea = a["stk_20"]
            sub_info = by_table_ea.get(sub_ea) if isinstance(sub_ea, int) else None
            sub_str = f"{sub_info['name']} (C:0x{sub_ea:X})" if sub_info else (f"C:0x{sub_ea:X}" if isinstance(sub_ea, int) else "?")
            p = dict(name=read_cstr(a["rdx"]), type="DPT_DataTable",
                     offset=s32(a["r8"]), size=0, flags=s32(a["r9"]),
                     proxy=_fmt_proxy(a["stk_28"], CLI_PROXIES, "C"), subtable=sub_str)

        elif hname == "RecvPropArray3":
            # (out, name, offset, sizeofVar, nElements, pArrayProp, dataTableProxy)
            n_elem = s32(a["stk_20"])
            elem = temp_props.get(a["stk_28"]) or last_temp
            elem_desc = f"elem={elem['type']} sz={elem['size']} proxy={elem['proxy']}" if elem else "elem=?"
            last_temp = None
            p = dict(name=read_cstr(a["rdx"]), type=f"DPT_Array3[{n_elem}]",
                     offset=s32(a["r8"]), size=s32(a["r9"]), flags=0,
                     proxy=_fmt_proxy(a["stk_30"], CLI_PROXIES, "C"), subtable=elem_desc)

        elif hname == "RecvPropUtlVector":
            # (out, name, offset, sizeofVar, resizeFn, ensureCapFn, nMaxElements, pArrayProp)
            max_elem = s32(a["stk_30"])
            elem = temp_props.get(a["stk_38"]) or last_temp
            if elem:
                if elem["type"] == "DPT_DataTable":
                    elem_desc = f"elem=DPT_DataTable({elem['subtable']}) proxy={elem['proxy']}"
                else:
                    elem_desc = f"elem={elem['type']} sz={elem['size']} proxy={elem['proxy']}"
            else:
                elem_desc = "elem=?"
            last_temp = None
            p = dict(name=read_cstr(a["rdx"]), type=f"DPT_UtlVector[max={max_elem}]",
                     offset=s32(a["r8"]), size=s32(a["r9"]), flags=0,
                     proxy="-", subtable=elem_desc)

        if p is not None:
            if is_temp:
                temp_props[dst] = p
                last_temp = p
            else:
                if p["name"] != "should_never_see_this":
                    props.append(p)

    return props


# ---------------------------------------------------------------------------
# Client Prediction DataMap decoder (typedescription_t stride 0x60)
# ---------------------------------------------------------------------------

def _find_datamap_from_getpred(fn_ea):
    """GetPredDescMap() is a 1-instruction `lea rax, datamap; ret`."""
    f = ida_funcs.get_func(fn_ea)
    if not f:
        return None
    for item in idautils.FuncItems(f.start_ea):
        if idc.print_insn_mnem(item) == "lea":
            return idc.get_operand_value(item, 1)
    return None


def _find_datamap_by_classname(cname):
    for s in idautils.Strings():
        if str(s) == cname:
            for ref in idautils.DataRefsTo(s.ea):
                # In datamap_t: +0x00 dataDesc, +0x08 dataNumFields, +0x10 dataClassName, +0x18 baseMap
                dm_ea = ref - 0x10
                # Confirm it's a datamap_t by checking if dm_ea has a PredMapInit writer
                for dref in idautils.DataRefsTo(dm_ea):
                    f = ida_funcs.get_func(dref)
                    if f and f.size() <= 0x40:
                        return dm_ea
    return None


def _find_predmap_init(dm_ea):
    """Locate the dynamic initializer that writes dataDesc & dataNumFields into dm_ea."""
    for ref in idautils.DataRefsTo(dm_ea):
        f = ida_funcs.get_func(ref)
        if not f or f.size() > 0x40:
            continue
        desc_ea = None
        num_fields = None
        for item in idautils.FuncItems(f.start_ea):
            mnem = idc.print_insn_mnem(item)
            if mnem == "lea":
                val = idc.get_operand_value(item, 1)
                if val != dm_ea:
                    desc_ea = val
            elif mnem == "mov" and idc.get_operand_type(item, 1) == ida_ua.o_imm:
                if idc.get_operand_value(item, 0) == dm_ea + 8:
                    num_fields = idc.get_operand_value(item, 1)
        if desc_ea is not None and num_fields is not None:
            return f.start_ea, desc_ea, int(num_fields)
    # Fallback: already statically initialized
    desc_ea = ida_bytes.get_qword(dm_ea)
    num_fields = ida_bytes.get_dword(dm_ea + 8)
    if desc_ea and num_fields:
        return None, desc_ea, int(num_fields)
    return None, None, 0


def decode_predmap(dm_ea):
    class_name = read_cstr(ida_bytes.get_qword(dm_ea + 0x10))
    base_ea = ida_bytes.get_qword(dm_ea + 0x18)
    base_name = read_cstr(ida_bytes.get_qword(base_ea + 0x10)) if base_ea else None
    init_ea, desc_ea, num_fields = _find_predmap_init(dm_ea)

    fields = []
    if desc_ea and num_fields > 0:
        for i in range(num_fields):
            e = desc_ea + i * 0x60
            ftype = ida_bytes.get_dword(e + 0x00)
            fname = read_cstr(ida_bytes.get_qword(e + 0x08))
            foff = s32(ida_bytes.get_dword(e + 0x10))
            fsize = ida_bytes.get_word(e + 0x14)
            flags = ida_bytes.get_word(e + 0x16)
            ext_name = read_cstr(ida_bytes.get_qword(e + 0x18))
            td_ea = ida_bytes.get_qword(e + 0x30)
            td_name = read_cstr(ida_bytes.get_qword(td_ea + 0x10)) if td_ea else None
            size_bytes = s32(ida_bytes.get_dword(e + 0x38))
            tol = struct.unpack("<f", ida_bytes.get_bytes(e + 0x4C, 4))[0]
            fields.append({
                "name": fname or "(null)",
                "type": FIELD_TYPES.get(ftype, f"FIELD_{ftype}"),
                "offset": foff,
                "count": fsize,
                "size_bytes": size_bytes,
                "flags": flags,
                "tolerance": tol,
                "ext_name": ext_name,
                "embedded_td": f"{td_name} (C:0x{td_ea:X})" if td_ea else None,
            })

    return {
        "dm_ea": dm_ea,
        "class_name": class_name,
        "base_ea": base_ea,
        "base_name": base_name,
        "init_ea": init_ea,
        "desc_ea": desc_ea,
        "num_fields": num_fields,
        "fields": fields,
    }


# ---------------------------------------------------------------------------
# Main entry point
# ---------------------------------------------------------------------------

def run_server():
    by_name, by_table_ea = index_tables(SRV_HELPERS["SendTable_Construct"], SRV_HELPER_BY_EA)
    print(f"=== INS2 server.dll SendTables (indexed {len(by_table_ea)} total) ===")
    for tname in TARGET_TABLES:
        infos = by_name.get(tname)
        if not infos:
            print(f"\n[MISSING] {tname}")
            continue
        for info in infos:
            props = decode_sendtable(info, by_table_ea)
            print(f"\n## {tname} | ctor=S:0x{info['ctor_ea']:X} | table=S:0x{info['table_ea']:X} | declared={info['n_props']} | decoded={len(props)}")
            print("  name | type | offset | size | nBits | flags | low | high | proxy | subtable")
            for p in props:
                off_s = f"0x{p['offset']:X} ({p['offset']})" if p["offset"] is not None else "?"
                print(
                    f"  {p['name']} | {p['type']} | {off_s} | {p['size']} | {p['nbits']} | "
                    f"{fmt_flags(p['flags'], SPROP_BITS)} | {p['low'] or '-'} | {p['high'] or '-'} | "
                    f"{p['proxy']} | {p['subtable']}"
                )


def run_client():
    by_name, by_table_ea = index_tables(CLI_HELPERS["RecvTable_Construct"], CLI_HELPER_BY_EA)
    print(f"=== INS2 client.dll RecvTables (indexed {len(by_table_ea)} total) ===")
    for tname in TARGET_TABLES:
        infos = by_name.get(tname)
        if not infos:
            print(f"\n[MISSING] {tname}")
            continue
        for info in infos:
            props = decode_recvtable(info, by_table_ea)
            print(f"\n## {tname} | ctor=C:0x{info['ctor_ea']:X} | table=C:0x{info['table_ea']:X} | declared={info['n_props']} | decoded={len(props)}")
            print("  name | type | offset | size | flags | proxy | subtable")
            for p in props:
                off_s = f"0x{p['offset']:X} ({p['offset']})" if p["offset"] is not None else "?"
                print(
                    f"  {p['name']} | {p['type']} | {off_s} | {p['size']} | "
                    f"{fmt_flags(p['flags'], SPROP_BITS)} | {p['proxy']} | {p['subtable']}"
                )

    print("\n=== INS2 client.dll Prediction DataMaps (BEGIN_PREDICTION_DATA) ===")
    vtable_by_name = {nm: ea for ea, nm in idautils.Names() if nm.startswith("??_7")}
    for disp_name, vt_sym, fallback_cname in PRED_TARGETS:
        dm_ea = None
        getpred_ea = None
        inherited = False
        if vt_sym and vt_sym in vtable_by_name:
            vt_ea = vtable_by_name[vt_sym]
            getpred_ea = ida_bytes.get_qword(vt_ea + GET_PRED_DESC_MAP_VSLOT * 8)
            dm_ea = _find_datamap_from_getpred(getpred_ea)
        if dm_ea is None:
            dm_ea = _find_datamap_by_classname(fallback_cname)
        if dm_ea is None:
            print(f"\n## {disp_name}: [NOT FOUND]")
            continue

        pm = decode_predmap(dm_ea)
        if pm["class_name"] and pm["class_name"].replace("_", "") != disp_name.replace("_", ""):
            inherited = True

        hdr = (
            f"\n## {disp_name} -> datamap={pm['class_name']} (C:0x{pm['dm_ea']:X})"
            f" | base={pm['base_name']} (C:0x{pm['base_ea']:X})" if pm["base_ea"]
            else f"\n## {disp_name} -> datamap={pm['class_name']} (C:0x{pm['dm_ea']:X}) | base=None"
        )
        if getpred_ea:
            hdr += f" | GetPredDescMap=C:0x{getpred_ea:X}"
        if pm["init_ea"]:
            hdr += f" | init=C:0x{pm['init_ea']:X}"
        if pm["desc_ea"]:
            hdr += f" | desc=C:0x{pm['desc_ea']:X} | count={pm['num_fields']}"
        if inherited:
            hdr += " [INHERITED — no class-local BEGIN_PREDICTION_DATA]"
        print(hdr)
        if not inherited:
            print("  fieldName | fieldType | offset | count | sizeBytes | flags | tolerance | extra")
            for f in pm["fields"]:
                off_s = f"0x{f['offset']:X} ({f['offset']})"
                extra = []
                if f["ext_name"]:
                    extra.append(f"ext={f['ext_name']}")
                if f["embedded_td"]:
                    extra.append(f"td={f['embedded_td']}")
                extra_s = ", ".join(extra) if extra else "-"
                tol_s = f"{f['tolerance']:g}" if f["tolerance"] != 0.0 else "0"
                print(
                    f"  {f['name']} | {f['type']} | {off_s} | {f['count']} | {f['size_bytes']} | "
                    f"{fmt_flags(f['flags'], FTYPEDESC_BITS)} | {tol_s} | {extra_s}"
                )


def main():
    root = (ida_nalt.get_root_filename() or "").lower()
    if "server" in root:
        run_server()
    elif "client" in root:
        run_client()
    else:
        print(f"Unsupported binary: {root!r} (expected server.dll or client.dll)")


if __name__ == "__main__" or True:
    main()

"""INS2 ConVar constructor scanner for server.dll / client.dll (IDA Python).

Usage inside IDA Python (or via `dsm` `db.exec(open(...).read())`):
    Runs `main()` automatically when executed as a script.
    Auto-detects server.dll vs client.dll, verifies all ConVar constructors via
    `??_7ConVar@@6B@` and `ConVar::Create` xrefs, and extracts every ConVar's
    object EA, name, default value, flags, help string, min/max bounds, and
    change-callback EA.

Read-only: never modifies, renames, or comments the IDA database.
"""

import struct
import ida_bytes
import ida_funcs
import ida_idp
import ida_nalt
import ida_name
import ida_ua
import idautils
import idc


# Known ConVar constructor overloads and ConVar::Create per binary.
# Verified against `??_7ConVar@@6B@` DataRefsTo and `ConVar::Create` CodeRefsTo.
KNOWN_TARGETS = {
    "server.dll": {
        "prefix": "S",
        "vftable": 0x1806E4938,
        "create": 0x180454780,
        "ctors": [
            (0x180454110, "basic",     "ConVar(name, default, flags)"),
            (0x180453E90, "help",      "ConVar(name, default, flags, help)"),
            (0x180453F20, "help_cb",   "ConVar(name, default, flags, help, cb)"),
            (0x180453FB0, "minmax",    "ConVar(name, default, flags, help, bMin, fMin, bMax, fMax)"),
            (0x180454060, "minmax_cb", "ConVar(name, default, flags, help, bMin, fMin, bMax, fMax, cb)"),
        ],
    },
    "client.dll": {
        "prefix": "C",
        "vftable": 0x18076EEC0,
        "create": 0x1804C3210,
        "ctors": [
            (0x1804C2BB0, "basic",     "ConVar(name, default, flags)"),
            (0x1804C2930, "help",      "ConVar(name, default, flags, help)"),
            (0x1804C29C0, "help_cb",   "ConVar(name, default, flags, help, cb)"),
            (0x1804C2A50, "minmax",    "ConVar(name, default, flags, help, bMin, fMin, bMax, fMax)"),
            (0x1804C2B00, "minmax_cb", "ConVar(name, default, flags, help, bMin, fMin, bMax, fMax, cb)"),
        ],
    },
}

# Standard Source Engine FCVAR_* bit definitions (tier1/icvar.h).
FCVAR_BITS = [
    (0x00000001, "UNREGISTERED"),
    (0x00000002, "DEVELOPMENTONLY"),
    (0x00000004, "GAMEDLL"),
    (0x00000008, "CLIENTDLL"),
    (0x00000010, "HIDDEN"),
    (0x00000020, "PROTECTED"),
    (0x00000040, "SPONLY"),
    (0x00000080, "ARCHIVE"),
    (0x00000100, "NOTIFY"),
    (0x00000200, "USERINFO"),
    (0x00000400, "PRINTABLEONLY"),
    (0x00000800, "UNLOGGED"),
    (0x00001000, "NEVER_AS_STRING"),
    (0x00002000, "REPLICATED"),
    (0x00004000, "CHEAT"),
    (0x00008000, "SS"),
    (0x00010000, "DEMO"),
    (0x00020000, "DONTRECORD"),
    (0x00040000, "SS_ADDED"),
    (0x00080000, "RELEASE"),
    (0x00100000, "RELOAD_MATERIALS"),
    (0x00200000, "RELOAD_TEXTURES"),
    (0x00400000, "NOT_CONNECTED"),
    (0x00800000, "MATERIAL_SYSTEM_THREAD"),
    (0x01000000, "ARCHIVE_XBOX"),
    (0x02000000, "ACCESSIBLE_FROM_THREADS"),
    (0x10000000, "SERVER_CAN_EXECUTE"),
    (0x20000000, "SERVER_CANNOT_QUERY"),
    (0x40000000, "CLIENTCMD_CAN_EXECUTE"),
]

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

_VOLATILE_REGS = (
    "rax", "rcx", "rdx", "r8", "r9", "r10", "r11",
    "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5",
)


def decode_flags(flags):
    if flags is None:
        return "?"
    if flags == 0:
        return "NONE"
    names = [name for bit, name in FCVAR_BITS if flags & bit]
    known_mask = 0
    for bit, _ in FCVAR_BITS:
        known_mask |= bit
    rem = flags & ~known_mask
    if rem:
        names.append(f"0x{rem:x}")
    return "|".join(names)


def reg_canon(reg_name):
    if not reg_name:
        return None
    r = reg_name.lower()
    return _REG_MAP.get(r, r)


def read_cstr(ea):
    if ea is None or ea == 0:
        return None
    b = ida_bytes.get_strlit_contents(ea, -1, ida_nalt.STRTYPE_C)
    if b is not None:
        return b.decode("utf-8", errors="replace")
    out = bytearray()
    for i in range(1024):
        c = ida_bytes.get_byte(ea + i)
        if c == 0:
            break
        if c < 0x09 or (c < 0x20 and c not in (9, 10, 13)) or c > 0x7E:
            return None
        out.append(c)
    return out.decode("utf-8", errors="replace")


def read_f32(ea):
    b = ida_bytes.get_bytes(ea, 4)
    if not b or len(b) != 4:
        return None
    return struct.unpack("<f", b)[0]


def format_float(v):
    if v is None:
        return ""
    # Round IEEE-754 single-precision display cleanly (e.g. 0.009999999776 -> 0.01)
    return f"{v:.7g}"


def parse_call_args(call_ea, kind):
    """Forward-simulate x64 register and stack-slot writes leading up to `call_ea`."""
    f = ida_funcs.get_func(call_ea)
    start_ea = f.start_ea if f else max(0, call_ea - 0x100)
    insns = []
    ea = start_ea
    while ea < call_ea and ea != idc.BADADDR:
        insns.append(ea)
        ea = idc.next_head(ea, call_ea)
    if len(insns) > 120:
        insns = insns[-120:]

    regs = {}
    stack = {}

    for iea in insns:
        insn = ida_ua.insn_t()
        if ida_ua.decode_insn(insn, iea) == 0:
            continue
        mnem = insn.get_canon_mnem()
        op0 = insn.ops[0]
        op1 = insn.ops[1]

        def op_reg_name(op):
            if op.type == ida_ua.o_reg:
                w = ida_ua.get_dtype_size(op.dtype)
                rn = ida_idp.get_reg_name(op.reg, w)
                return reg_canon(rn)
            return None

        def is_rsp_mem(op):
            if op.type == ida_ua.o_displ and op.reg == 4:
                return op.addr & 0xFFFFFFFFFFFFFFFF
            if op.type == ida_ua.o_phrase and op.reg == 4:
                return 0
            return None

        def eval_src(op, is_float=False):
            if op.type == ida_ua.o_imm:
                val = op.value & 0xFFFFFFFFFFFFFFFF
                if is_float:
                    return struct.unpack("<f", struct.pack("<I", val & 0xFFFFFFFF))[0]
                return val
            if op.type == ida_ua.o_mem:
                return read_f32(op.addr) if is_float else op.addr
            if op.type == ida_ua.o_reg:
                return regs.get(op_reg_name(op))
            if op.type == ida_ua.o_displ and op.reg == 4:
                return stack.get(op.addr & 0xFFFFFFFFFFFFFFFF)
            return None

        if mnem == "call":
            for vr in _VOLATILE_REGS:
                regs.pop(vr, None)
            continue

        if mnem == "lea":
            dst = op_reg_name(op0)
            if dst and op1.type == ida_ua.o_mem:
                regs[dst] = op1.addr
            elif dst:
                regs.pop(dst, None)
        elif mnem in ("xor", "pxor", "xorps", "xorpd"):
            r0 = op_reg_name(op0)
            r1 = op_reg_name(op1)
            if r0 and r0 == r1:
                regs[r0] = 0.0 if r0.startswith("xmm") else 0
            elif r0:
                regs.pop(r0, None)
        elif mnem in ("mov", "movzx", "movsx", "movsxd"):
            if op0.type == ida_ua.o_reg:
                dst = op_reg_name(op0)
                if op1.type == ida_ua.o_mem:
                    regs.pop(dst, None)
                else:
                    v = eval_src(op1, is_float=False)
                    if v is not None:
                        regs[dst] = v
                    else:
                        regs.pop(dst, None)
            else:
                off = is_rsp_mem(op0)
                if off is not None:
                    v = eval_src(op1, is_float=False)
                    if v is not None:
                        stack[off] = v
                    else:
                        stack.pop(off, None)
        elif mnem in ("movss", "movaps", "movups", "movd", "movsd"):
            if op0.type == ida_ua.o_reg:
                dst = op_reg_name(op0)
                v = eval_src(op1, is_float=True)
                if v is not None:
                    regs[dst] = v
                else:
                    regs.pop(dst, None)
            else:
                off = is_rsp_mem(op0)
                if off is not None:
                    v = eval_src(op1, is_float=True)
                    if v is not None:
                        stack[off] = v
                    else:
                        stack.pop(off, None)
        elif mnem == "or":
            r0 = op_reg_name(op0)
            if r0 and isinstance(regs.get(r0), int) and op1.type == ida_ua.o_imm:
                regs[r0] = regs[r0] | (op1.value & 0xFFFFFFFFFFFFFFFF)

    obj_ea = regs.get("rcx")
    name_ea = regs.get("rdx")
    def_ea = regs.get("r8")
    flags = regs.get("r9")

    help_ea = stack.get(0x20) if kind != "basic" else None
    cb_ea = None
    bmin = fmin = bmax = fmax = None

    if kind == "help_cb":
        cb_ea = stack.get(0x28)
    elif kind in ("minmax", "minmax_cb"):
        bmin = stack.get(0x28)
        fmin = stack.get(0x30)
        bmax = stack.get(0x38)
        fmax = stack.get(0x40)
        if kind == "minmax_cb":
            cb_ea = stack.get(0x48)
        if isinstance(fmin, int):
            fmin = struct.unpack("<f", struct.pack("<I", fmin & 0xFFFFFFFF))[0]
        if isinstance(fmax, int):
            fmax = struct.unpack("<f", struct.pack("<I", fmax & 0xFFFFFFFF))[0]

    default_str = read_cstr(def_ea) if isinstance(def_ea, int) and def_ea != 0 else ("" if def_ea == 0 else None)

    return {
        "call_ea": call_ea,
        "kind": kind,
        "obj_ea": obj_ea,
        "name": read_cstr(name_ea) if isinstance(name_ea, int) else None,
        "default": default_str,
        "flags": flags,
        "help": read_cstr(help_ea) if isinstance(help_ea, int) and help_ea != 0 else None,
        "bMin": bool(bmin) if bmin is not None else False,
        "fMin": fmin if bmin else None,
        "bMax": bool(bmax) if bmax is not None else False,
        "fMax": fmax if bmax else None,
        "cb_ea": cb_ea if (isinstance(cb_ea, int) and cb_ea != 0) else None,
    }


def detect_binary():
    fname = ida_nalt.get_root_filename().lower()
    if "server" in fname:
        return "server.dll", KNOWN_TARGETS["server.dll"]
    if "client" in fname:
        return "client.dll", KNOWN_TARGETS["client.dll"]
    raise RuntimeError(f"Unsupported binary: {fname}")


def verify_ctors(target):
    """Cross-check that ConVar::Create has no unexpected constructor callers."""
    create_ea = target["create"]
    known_eas = {ea for ea, _, _ in target["ctors"]}
    actual_callers = set()
    for ref in idautils.CodeRefsTo(create_ea, 0):
        f = ida_funcs.get_func(ref)
        if f:
            actual_callers.add(f.start_ea)
    extra = sorted(actual_callers - known_eas)
    missing = sorted(known_eas - actual_callers)
    return actual_callers, extra, missing


def collect_convars():
    bin_name, target = detect_binary()
    prefix = target["prefix"]
    actual_callers, extra, missing = verify_ctors(target)

    ctor_stats = []
    convars = []
    for ctor_ea, kind, sig in target["ctors"]:
        refs = sorted(idautils.CodeRefsTo(ctor_ea, 0))
        ctor_stats.append((ctor_ea, kind, sig, len(refs)))
        for call_ea in refs:
            c = parse_call_args(call_ea, kind)
            c["ctor_ea"] = ctor_ea
            convars.append(c)

    convars.sort(key=lambda c: ((c["name"] or "").lower(), c["obj_ea"] or 0))
    return {
        "binary": bin_name,
        "prefix": prefix,
        "create_ea": target["create"],
        "vftable_ea": target["vftable"],
        "extra_ctors": extra,
        "missing_ctors": missing,
        "ctor_stats": ctor_stats,
        "convars": convars,
    }


def main(print_all=False):
    data = collect_convars()
    p = data["prefix"]
    convars = data["convars"]

    print(f"=== ConVar Dump: {data['binary']} ===")
    print(f"ConVar::vftable = {p}:0x{data['vftable_ea']:x}")
    print(f"ConVar::Create  = {p}:0x{data['create_ea']:x}")
    print(f"Extra ConVar::Create callers: {[hex(x) for x in data['extra_ctors']]}")
    print(f"Missing expected ctors:       {[hex(x) for x in data['missing_ctors']]}")
    print("\nConstructors:")
    for cea, kind, sig, cnt in data["ctor_stats"]:
        print(f"  {p}:0x{cea:x}  [{kind:9s}]  calls={cnt:4d}  {sig}")

    unresolved_name = sum(1 for c in convars if c["name"] is None)
    empty_name = sum(1 for c in convars if c["name"] == "")
    unresolved_obj = sum(1 for c in convars if c["obj_ea"] is None)
    unresolved_flags = sum(1 for c in convars if c["flags"] is None)
    with_minmax = sum(1 for c in convars if c["bMin"] or c["bMax"])
    with_cb = sum(1 for c in convars if c["cb_ea"] is not None)

    print(f"\nTotal ConVar registrations: {len(convars)}")
    print(
        f"  unresolved_name={unresolved_name} empty_name={empty_name} "
        f"unresolved_obj={unresolved_obj} unresolved_flags={unresolved_flags}"
    )
    print(f"  with_min_or_max={with_minmax} with_callback={with_cb}")

    if print_all:
        print("\nname\tdefault\tflags_hex\tflags\tmin\tmax\tobj_ea\tcb_ea\thelp")
        for c in convars:
            fmin_s = format_float(c["fMin"]) if c["bMin"] else ""
            fmax_s = format_float(c["fMax"]) if c["bMax"] else ""
            obj_s = f"{p}:0x{c['obj_ea']:x}" if c["obj_ea"] is not None else "?"
            cb_s = f"{p}:0x{c['cb_ea']:x}" if c["cb_ea"] is not None else ""
            flg_hex = f"0x{c['flags']:x}" if isinstance(c["flags"], int) else "?"
            help_s = (c["help"] or "").replace("\t", " ").replace("\r", " ").replace("\n", "\\n")
            print(
                f"{c['name']}\t{c['default']}\t{flg_hex}\t{decode_flags(c['flags'])}\t"
                f"{fmin_s}\t{fmax_s}\t{obj_s}\t{cb_s}\t{help_s}"
            )

    return data


if globals().get("__name__") == "__main__" or not globals().get("__file__"):
    main(print_all=False)

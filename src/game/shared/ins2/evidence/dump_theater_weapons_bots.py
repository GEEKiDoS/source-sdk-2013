"""M0 evidence extractor for INS2 theater parsers, CINSNextBot input slots,
and CINSInput IN_* button bitmasks (IDA Python, read-only).

Usage inside IDA Python (or via `dsm` `db.exec(open(...).read())`):
    Auto-detects `server.dll` vs `client.dll` and prints structured findings:
    - server.dll:
        1. Weapon-definition parser (S:0x1803903b0), Reset defaults (S:0x18038f530),
           post-parse helper (S:0x180384140), and 18-slot sounds array (S:0x18082cad0).
        2. Player-settings parser (S:0x18038ad60) and Reset defaults (S:0x18038a680).
        3. CINSNextBot vtable slots 555..572 (S:0x18069ee20), INextBotPlayerInput
           secondary vtable (S:0x1806a02d0), CINSNextBot::Update (S:0x1802f6170),
           and CINSNextBot::PhysicsSimulate slot 110 (S:0x1802f3210).
    - client.dll:
        1. Weapon-definition parser (C:0x180317ae0), Reset defaults (C:0x180316df0),
           post-parse helper (C:0x18030b9f0), and 18-slot sounds array (C:0x1808771b0).
        2. Player-settings parser (C:0x180311840) key list.
        3. CINSInput +/- ConCommand registrations, kbutton_t globals, and
           CINSInput::GetButtonBits (C:0x18019fb00) IN_* bitmask table.

Read-only: never modifies, renames, or comments the IDA database.
"""

import re
import struct
import ida_bytes
import ida_funcs
import ida_nalt
import ida_ua
import idautils
import idc


def _u32_to_f32(u):
    return struct.unpack("<f", struct.pack("<I", u & 0xFFFFFFFF))[0]


def _read_u32(ea):
    b = ida_bytes.get_bytes(ea, 4)
    return struct.unpack("<I", b)[0] if b and len(b) == 4 else None


def _read_u64(ea):
    b = ida_bytes.get_bytes(ea, 8)
    return struct.unpack("<Q", b)[0] if b and len(b) == 8 else None


def _read_f32(ea):
    b = ida_bytes.get_bytes(ea, 4)
    return struct.unpack("<f", b)[0] if b and len(b) == 4 else None


def _read_cstr(ea, max_len=256):
    if not ea or ea < 0x10000:
        return None
    b = ida_bytes.get_bytes(ea, max_len)
    if not b:
        return None
    nul = b.find(b"\x00")
    if nul != -1:
        b = b[:nul]
    try:
        return b.decode("ascii")
    except Exception:
        return None


def _extract_reset_writes(func_ea):
    """Extract constant writes to `[base + offset]` inside a Reset() function.

    Returns dict: offset -> list of (ea, size_bytes, raw_int_val)
    """
    f = ida_funcs.get_func(func_ea)
    if not f:
        return {}

    base_regs = {"rcx"}
    insns = list(idautils.FuncItems(f.start_ea))
    for ea in insns[:80]:
        mn = idc.print_insn_mnem(ea)
        if mn == "call":
            break
        if mn == "mov" and idc.print_operand(ea, 1) == "rcx":
            dst = idc.print_operand(ea, 0)
            if dst in ("rbx", "rdi", "rsi", "rbp", "r12", "r13", "r14", "r15"):
                base_regs.add(dst)

    # Track simple reg -> immediate assignments (e.g. `mov eax, 3F800000h`, `xor eax, eax`, `movss xmm0, cs:dword_...`)
    reg_vals = {}
    writes = {}

    mem_re = re.compile(r"(?:(byte|word|dword|qword)\s+ptr\s+)?\[([a-z0-9]+)(?:\+([0-9A-Fa-f]+)h?)?\]")
    size_map = {"byte": 1, "word": 2, "dword": 4, "qword": 8}

    for ea in insns:
        mnem = idc.print_insn_mnem(ea)
        op0 = idc.print_operand(ea, 0)
        op1 = idc.print_operand(ea, 1)

        if mnem == "call":
            # Volatile registers clobbered
            for r in ("rax", "eax", "ax", "al", "rcx", "ecx", "rdx", "edx", "r8", "r8d", "r9", "r9d", "xmm0", "xmm1", "xmm2"):
                reg_vals.pop(r, None)
            continue

        # Track register loads
        if mnem in ("xor", "xorps", "vxorps") and op0 == op1:
            reg_vals[op0] = 0
            if op0 in ("eax", "rax"):
                reg_vals["eax"] = reg_vals["rax"] = reg_vals["al"] = reg_vals["ax"] = 0
            elif op0 in ("edx", "rdx"):
                reg_vals["edx"] = reg_vals["rdx"] = reg_vals["dl"] = 0
            continue

        if mnem in ("mov", "movss", "movd", "movaps") and "[" not in op0:
            otype = idc.get_operand_type(ea, 1)
            if otype == idc.o_imm:
                v = idc.get_operand_value(ea, 1)
                reg_vals[op0] = v
                if op0 == "eax":
                    reg_vals["rax"] = v
            elif otype == idc.o_mem:
                addr = idc.get_operand_value(ea, 1)
                v = _read_u32(addr)
                if v is not None:
                    reg_vals[op0] = v
            elif otype == idc.o_reg and op1 in reg_vals:
                reg_vals[op0] = reg_vals[op1]
            else:
                reg_vals.pop(op0, None)
            continue

        # Track memory stores to [base_reg + off]
        if mnem in ("mov", "movss", "movd", "movq") and "[" in op0:
            m = mem_re.search(op0)
            if not m:
                continue
            sz_kw, reg, off_str = m.group(1), m.group(2), m.group(3)
            if reg not in base_regs:
                continue
            off = int(off_str, 16) if off_str else 0
            otype = idc.get_operand_type(ea, 1)
            val = None
            if otype == idc.o_imm:
                val = idc.get_operand_value(ea, 1)
            elif otype == idc.o_reg and op1 in reg_vals:
                val = reg_vals[op1]
            if val is not None:
                sz = size_map.get(sz_kw, 4 if mnem == "movss" else 4)
                if sz_kw is None and op1 in ("rax", "rbx", "rcx", "rdx", "rsi", "rdi", "rbp", "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15"):
                    sz = 8
                elif sz_kw is None and op1 in ("al", "bl", "cl", "dl", "sil", "dil", "bpl", "r8b", "r9b"):
                    sz = 1
                elif sz_kw is None and op1 in ("ax", "bx", "cx", "dx"):
                    sz = 2
                writes.setdefault(off, []).append((ea, sz, val))
    return writes


def _lookup_reset_val(writes, off, kind):
    """Look up the last constant written at or covering `off` in Reset()."""
    if kind == "GetVector":
        vals = []
        for c in (0, 4, 8):
            v = _lookup_reset_val(writes, off + c, "GetFloat")
            if v is None:
                return None
            vals.append(v.split(" ")[0])
        return "(" + ", ".join(vals) + ")"
    if off in writes:
        _, sz, val = writes[off][-1]
        if kind == "GetFloat":
            return f"{_u32_to_f32(val):.6g}f (0x{val & 0xFFFFFFFF:08X})"
        if kind == "GetInt":
            if sz == 1:
                return f"{val & 0xFF}"
            v32 = val & 0xFFFFFFFF
            return f"{v32 if v32 < 0x80000000 else v32 - 0x100000000}"
        return f"0x{val:X}"
    # Check if an earlier qword/dword write covers `off`
    for w_off, entries in writes.items():
        _, sz, val = entries[-1]
        if w_off < off < w_off + sz:
            shift = (off - w_off) * 8
            sub = (val >> shift) & 0xFFFFFFFF
            if kind == "GetFloat":
                return f"{_u32_to_f32(sub):.6g}f (packed@{hex(w_off)})"
            if kind == "GetInt":
                bval = (val >> shift) & 0xFF
                return f"{bval} (packed@{hex(w_off)}, sz={sz})"
    return None


def dump_kv_parser(func_ea, reset_ea, getfloat_ea, getint_ea, getstr_ea, findkey_ea, getvec_ea=None, curve_ea=None):
    """Dump all KeyValues reads in `func_ea`, joined with Reset() defaults."""
    f = ida_funcs.get_func(func_ea)
    if not f:
        print(f"  [ERROR] Function not found at {hex(func_ea)}")
        return []
    writes = _extract_reset_writes(reset_ea) if reset_ea else {}
    insns = list(idautils.FuncItems(f.start_ea))
    targets = {
        getfloat_ea: "GetFloat",
        getint_ea: "GetInt",
        getstr_ea: "GetString",
        findkey_ea: "FindKey",
    }
    if getvec_ea:
        targets[getvec_ea] = "GetVector"
    if curve_ea:
        targets[curve_ea] = "ParseCurve"

    off_re = re.compile(r"\[(?:r14|rsi|rdi|rbx|rcx)(?:\+([0-9A-Fa-f]+)h?)?\]")
    rows = []
    for idx, ea in enumerate(insns):
        if idc.print_insn_mnem(ea) != "call":
            continue
        tgt = idc.get_operand_value(ea, 0)
        if tgt not in targets:
            continue
        kind = targets[tgt]
        key = None
        dflt = None
        field_off = None
        key_regs = ("r8", "r8d") if kind == "ParseCurve" else ("rdx", "edx")

        # Scan backward for key string and default arg
        for back in range(1, min(18, idx + 1)):
            pea = insns[idx - back]
            pm = idc.print_insn_mnem(pea)
            if pm == "call":
                break
            op0 = idc.print_operand(pea, 0)
            op1 = idc.print_operand(pea, 1)
            if key is None and op0 in key_regs:
                if pm == "lea":
                    s = _read_cstr(idc.get_operand_value(pea, 1))
                    key = s if s is not None else op1
                elif pm == "xor" and op1 in key_regs:
                    key = "NULL"
                else:
                    key = f"{pm} {op1}"
            if dflt is None:
                if kind == "GetFloat" and op0 == "xmm2":
                    if pm in ("xorps", "vxorps") and op1 == "xmm2":
                        dflt = "0.0f"
                    else:
                        m = off_re.search(op1)
                        if m:
                            field_off = int(m.group(1), 16) if m.group(1) else 0
                            dflt = f"field[+{hex(field_off)}]"
                        else:
                            val_ea = idc.get_operand_value(pea, 1)
                            if val_ea and val_ea > 0x180000000:
                                fv = _read_f32(val_ea)
                                dflt = f"{fv:.6g}f" if fv is not None else op1
                            else:
                                dflt = f"{pm} {op1}"
                elif kind in ("GetInt", "GetString") and op0 in ("r8", "r8d", "r8b"):
                    if pm == "xor" and op1 in ("r8d", "r8"):
                        dflt = "0"
                    elif pm == "lea":
                        m = off_re.search(op1)
                        if m:
                            field_off = int(m.group(1), 16) if m.group(1) else 0
                            dflt = f"field[+{hex(field_off)}]"
                        else:
                            s = _read_cstr(idc.get_operand_value(pea, 1))
                            dflt = repr(s) if s is not None else op1
                    elif idc.get_operand_type(pea, 1) == idc.o_imm:
                        dflt = str(idc.get_operand_value(pea, 1))
                    else:
                        m = off_re.search(op1)
                        if m:
                            field_off = int(m.group(1), 16) if m.group(1) else 0
                            dflt = f"field[+{hex(field_off)}]"
                        else:
                            dflt = f"{pm} {op1}"
            if field_off is None and kind in ("GetVector", "ParseCurve") and op0 in ("r8", "rcx"):
                m = off_re.search(op1)
                if m:
                    field_off = int(m.group(1), 16) if m.group(1) else 0

        # Scan forward up to 6 insns to find where the result is stored if field_off still None
        if field_off is None and kind in ("GetFloat", "GetInt"):
            for fwd in range(1, min(8, len(insns) - idx)):
                nea = insns[idx + fwd]
                nm = idc.print_insn_mnem(nea)
                if nm == "call":
                    break
                nop0 = idc.print_operand(nea, 0)
                if "[" in nop0:
                    m = off_re.search(nop0)
                    if m:
                        field_off = int(m.group(1), 16) if m.group(1) else 0
                        break

        reset_val = _lookup_reset_val(writes, field_off, kind) if field_off is not None else None
        rows.append((ea, kind, str(key), field_off, str(dflt), reset_val))

    for ea, kind, key, foff, dflt, rval in rows:
        off_s = f"+0x{foff:04X}" if foff is not None else "       "
        rv_s = f" | reset={rval}" if rval is not None else ""
        print(f"  {hex(ea)} {kind:10s} {off_s} {key:36s} arg={dflt:22s}{rv_s}")
    return rows


def dump_sound_slots(table_ea, count=18):
    print(f"=== Sound slots table @ {hex(table_ea)} ({count} entries) ===")
    for i in range(count):
        ptr = _read_u64(table_ea + i * 8)
        print(f"  [{i:2d}] {_read_cstr(ptr)}")


def dump_server():
    print("====================================================================")
    print("INS2 server.dll M0 Evidence: Theater, Weapons, PlayerSettings, Bots")
    print("====================================================================")

    print("\n--- 1. Server Weapon Definition Parser (S:0x1803903b0, Reset S:0x18038f530) ---")
    dump_kv_parser(
        func_ea=0x1803903B0,
        reset_ea=0x18038F530,
        getfloat_ea=0x180455BE0,
        getint_ea=0x180455CA0,
        getstr_ea=0x180455E20,
        findkey_ea=0x1804557A0,
        getvec_ea=0x18025A770,
        curve_ea=0x1803929D0,
    )
    print("\n--- 1b. Server Weapon Post-Parse Helper (S:0x180384140) ---")
    dump_kv_parser(
        func_ea=0x180384140,
        reset_ea=None,
        getfloat_ea=0x180455BE0,
        getint_ea=0x180455CA0,
        getstr_ea=0x180455E20,
        findkey_ea=0x1804557A0,
    )
    dump_sound_slots(0x18082CAD0, 18)

    print("\n--- 2. Player Settings Parser (S:0x18038ad60, Reset S:0x18038a680) ---")
    dump_kv_parser(
        func_ea=0x18038AD60,
        reset_ea=0x18038A680,
        getfloat_ea=0x180455BE0,
        getint_ea=0x180455CA0,
        getstr_ea=0x180455E20,
        findkey_ea=0x1804557A0,
        getvec_ea=0x18025A770,
    )

    print("\n--- 3. CINSNextBot vtable slots 555..572 (S:0x18069ee20) ---")
    vt = 0x18069EE20
    for slot in range(555, 573):
        ea = _read_u64(vt + slot * 8)
        f = ida_funcs.get_func(ea)
        sz = (f.end_ea - f.start_ea) if f else 0
        # Decode bitmask and timer offset for small input slots
        bit = None
        timer = None
        op_kind = ""
        if f and sz <= 40:
            for iea in idautils.FuncItems(f.start_ea):
                mn = idc.print_insn_mnem(iea)
                o0 = idc.print_operand(iea, 0)
                o1 = idc.print_operand(iea, 1)
                if mn == "or" and "25B0h" in o0:
                    op_kind = "SET"
                    bit = idc.get_operand_value(iea, 1) & 0xFFFFFFFF
                elif mn == "and" and "25B0h" in o0:
                    op_kind = "CLR"
                    bit = (~idc.get_operand_value(iea, 1)) & 0xFFFFFFFF
                elif mn == "add" and o0 == "rcx":
                    timer = idc.get_operand_value(iea, 1)
        extra = ""
        if op_kind:
            extra = f" | {op_kind} bit=0x{bit:08X}" + (f" timer=+0x{timer:X} ({timer})" if timer else "")
        print(f"  Slot {slot:3d}: {hex(ea)} ({sz:3d}B){extra}")

    print("\n--- 3b. CINSNextBot INextBotPlayerInput secondary vtable (S:0x1806a02d0, this+0x25A8) ---")
    vt2 = 0x1806A02D0
    for slot in range(28):
        ea = _read_u64(vt2 + slot * 8)
        f = ida_funcs.get_func(ea)
        if not f:
            break
        sz = f.end_ea - f.start_ea
        bit = None
        timer = None
        op_kind = ""
        if sz <= 40:
            for iea in idautils.FuncItems(f.start_ea):
                mn = idc.print_insn_mnem(iea)
                o0 = idc.print_operand(iea, 0)
                if mn == "or" and "[rcx+8]" in o0:
                    op_kind = "SET"
                    bit = idc.get_operand_value(iea, 1) & 0xFFFFFFFF
                elif mn == "and" and "[rcx+8]" in o0:
                    op_kind = "CLR"
                    bit = (~idc.get_operand_value(iea, 1)) & 0xFFFFFFFF
                elif mn == "add" and o0 == "rcx":
                    timer = idc.get_operand_value(iea, 1)
        if op_kind:
            abs_t = (0x25A8 + timer) if timer is not None else None
            t_s = f" timer=sub+0x{timer:X} (bot+0x{abs_t:X}={abs_t})" if timer is not None else ""
            print(f"  INextBotPlayerInput[{slot:2d}]: {hex(ea)} ({sz:2d}B) | {op_kind} bit=0x{bit:08X}{t_s}")

    print("\n--- 3c. CINSNextBot::Update (S:0x1802f6170, INextBot this+0x2510) timer -> IN_* bits ---")
    f_upd = ida_funcs.get_func(0x1802F6170)
    insns = list(idautils.FuncItems(f_upd.start_ea))
    for i, iea in enumerate(insns):
        if idc.print_insn_mnem(iea) == "or" and "+0A0h]" in idc.print_operand(iea, 0):
            bit = idc.get_operand_value(iea, 1) & 0xFFFFFFFF
            # Find preceding lea rcx, [rsi+OFF]
            t_off = None
            for b in range(1, min(15, i + 1)):
                pea = insns[i - b]
                if idc.print_insn_mnem(pea) == "lea" and idc.print_operand(pea, 0) in ("rcx", "rbx"):
                    t_off = idc.get_operand_value(pea, 1)
                    break
            abs_off = (0x2510 + t_off) if t_off is not None else None
            print(f"  {hex(iea)}: timer=INextBot+0x{t_off:X} (bot+0x{abs_off:X}={abs_off}) -> bit=0x{bit:08X}")


def dump_client():
    print("====================================================================")
    print("INS2 client.dll M0 Evidence: Weapons, PlayerSettings, CINSInput")
    print("====================================================================")

    print("\n--- 1. Client Weapon Definition Parser (C:0x180317ae0, Reset C:0x180316df0) ---")
    dump_kv_parser(
        func_ea=0x180317AE0,
        reset_ea=0x180316DF0,
        getfloat_ea=0x1804C4EF0,
        getint_ea=0x1804C4FB0,
        getstr_ea=0x1804C5130,
        findkey_ea=0x1804C4710,
        getvec_ea=0x180263510,
        curve_ea=0x18031A200,
    )
    dump_sound_slots(0x1808771B0, 18)

    print("\n--- 2. CINSInput +/- ConCommands & kbutton_t globals ---")
    # Map kbutton_state_ea (kbutton_t + 8) -> list of command names
    kb_to_cmds = {0x1809A08E0: ["+use"]}
    cmd_rows = []
    str_re = re.compile(r"^[+-][a-z0-9_]+$")
    for s in idautils.Strings():
        txt = str(s)
        if not str_re.match(txt):
            continue
        for xr in idautils.XrefsTo(s.ea):
            fr = xr.frm
            if not (0x180014000 <= fr <= 0x180030000):
                continue
            rf = ida_funcs.get_func(fr)
            if not rf:
                continue
            cb_ea = None
            for iea in idautils.FuncItems(rf.start_ea):
                if idc.print_insn_mnem(iea) == "lea" and idc.print_operand(iea, 0) == "r8":
                    cb_ea = idc.get_operand_value(iea, 1)
                    break
            kb_ea = None
            if cb_ea:
                cf = ida_funcs.get_func(cb_ea)
                if cf:
                    data_refs = []
                    for ciea in idautils.FuncItems(cf.start_ea):
                        for d in idautils.DataRefsFrom(ciea):
                            if 0x18099D900 <= d <= 0x1809A0B00:
                                data_refs.append(d)
                    if data_refs:
                        if txt.startswith("+"):
                            for d in sorted(set(data_refs)):
                                if (d - 8) in data_refs:
                                    kb_to_cmds.setdefault(d, [])
                                    if txt not in kb_to_cmds[d]:
                                        kb_to_cmds[d].append(txt)
                        kb_ea = min(data_refs)
            cmd_rows.append((txt, rf.start_ea, cb_ea, kb_ea))

    for txt, rfea, cbea, kbea in sorted(cmd_rows, key=lambda r: (r[0][1:], r[0][0])):
        cb_s = hex(cbea) if cbea else "None"
        kb_s = hex(kbea) if kbea else "None"
        print(f"  {txt:20s} reg={hex(rfea)} cb={cb_s:14s} kbutton={kb_s}")

    print("\n--- 3. CINSInput::GetButtonBits (C:0x18019fb00, slot 2) IN_* bitmasks ---")
    f_gb = ida_funcs.get_func(0x18019FB00)
    insns = list(idautils.FuncItems(f_gb.start_ea))
    bit_entries = []
    for i, iea in enumerate(insns):
        mn = idc.print_insn_mnem(iea)
        o0 = idc.print_operand(iea, 0)
        o1 = idc.print_operand(iea, 1)
        if mn == "test" and o1 == "3":
            # Look back for load of kbutton.state
            state_ea = None
            for b in range(0, min(6, i + 1)):
                pea = insns[i - b]
                for d in idautils.DataRefsFrom(pea):
                    if 0x18099D900 <= d <= 0x1809A0B00:
                        state_ea = d
                        break
                if state_ea:
                    break
            # Look forward for `or ebx, IMM`, `mov ebx, IMM`, or `bts ebx, BIT`
            bit = None
            for fw in range(1, min(10, len(insns) - i)):
                nea = insns[i + fw]
                nmn = idc.print_insn_mnem(nea)
                no0 = idc.print_operand(nea, 0)
                if nmn in ("or", "mov") and no0 in ("ebx", "r11d", "esi", "edi"):
                    if idc.get_operand_type(nea, 1) == idc.o_imm:
                        bit = idc.get_operand_value(nea, 1) & 0xFFFFFFFF
                        break
                elif nmn == "bts" and no0 in ("ebx", "r11d", "esi", "edi"):
                    if idc.get_operand_type(nea, 1) == idc.o_imm:
                        bit = 1 << (idc.get_operand_value(nea, 1) & 0x1F)
                        break
            if state_ea and bit:
                names = kb_to_cmds.get(state_ea, ["<unknown>"])
                bit_entries.append((bit, state_ea - 8, state_ea, names))

    for bit, kb, st, names in sorted(bit_entries, key=lambda x: x[0]):
        bidx = (bit & -bit).bit_length() - 1
        print(f"  bit {bidx:2d} (0x{bit:08X}) | kbutton={hex(kb)} (state={hex(st)}) | {', '.join(names)}")


def main():
    fname = (ida_nalt.get_root_filename() or "").lower()
    if "client" in fname:
        dump_client()
    elif "server" in fname:
        dump_server()
    else:
        print(f"Unrecognized binary: {fname}")


main()

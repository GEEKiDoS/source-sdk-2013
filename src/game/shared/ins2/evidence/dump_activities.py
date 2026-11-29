"""INS2 ActivityList_RegisterSharedActivities extractor for server.dll / client.dll (IDA Python).

Usage inside IDA Python (or via `dsm` `db.exec(open(...).read())`):
    Runs `main()` automatically when executed as a script.
    Disassembles `ActivityList_RegisterSharedActivities` (`S:0x18003aaf0` in
    server.dll, `C:0x18003be70` in client.dll), extracts all `(id, name)` pairs
    in order (including the final tail-call `jmp`), validates contiguity and
    uniqueness, and compares against `src/game/shared/ai_activity.h` and
    `src/game/shared/l4d2/terror_activity_names.inc` when a repo root is found.

Read-only: never modifies, renames, or comments the IDA database.
"""

from collections import Counter
import os
import re
import ida_bytes
import ida_funcs
import ida_nalt
import ida_ua
import idc


KNOWN_ACTIVITY_FUNCS = {
    "server.dll": ("S", 0x18003AAF0),
    "client.dll": ("C", 0x18003BE70),
}

DEFAULT_REPO_ROOT = r"E:\repo\source-sdk-l4d2"


def detect_activity_func():
    fname = ida_nalt.get_root_filename().lower()
    if "server" in fname:
        return "server.dll", KNOWN_ACTIVITY_FUNCS["server.dll"][0], KNOWN_ACTIVITY_FUNCS["server.dll"][1]
    if "client" in fname:
        return "client.dll", KNOWN_ACTIVITY_FUNCS["client.dll"][0], KNOWN_ACTIVITY_FUNCS["client.dll"][1]
    raise RuntimeError(f"Unsupported binary: {fname}")


def extract_activities(func_ea=None):
    """Extract ordered list of `(id, name, str_ea)` tuples from ActivityList_RegisterSharedActivities."""
    bin_name, prefix, default_ea = detect_activity_func()
    if func_ea is None:
        func_ea = default_ea

    f = ida_funcs.get_func(func_ea)
    if f is None:
        raise RuntimeError(f"No function defined at {prefix}:0x{func_ea:x}")

    register_helper_ea = None
    ea = f.start_ea
    rcx_ea = None
    edx_val = None
    activities = []

    while ea < f.end_ea and ea != idc.BADADDR:
        insn = ida_ua.insn_t()
        if ida_ua.decode_insn(insn, ea) != 0:
            mnem = insn.get_canon_mnem()
            op0 = insn.ops[0]
            op1 = insn.ops[1]
            # lea rcx, aAct... (x64 reg 1 = rcx)
            if mnem == "lea" and op0.type == ida_ua.o_reg and op0.reg == 1 and op1.type == ida_ua.o_mem:
                rcx_ea = op1.addr
            # xor edx, edx (x64 reg 2 = rdx/edx)
            elif (
                mnem == "xor"
                and op0.type == ida_ua.o_reg
                and op0.reg == 2
                and op1.type == ida_ua.o_reg
                and op1.reg == 2
            ):
                edx_val = 0
            # mov edx, imm
            elif mnem == "mov" and op0.type == ida_ua.o_reg and op0.reg == 2 and op1.type == ida_ua.o_imm:
                edx_val = op1.value & 0xFFFFFFFF
            # call or tail-call jmp to ActivityList_RegisterSharedActivity
            elif mnem in ("call", "jmp") and op0.type == ida_ua.o_near:
                if register_helper_ea is None:
                    register_helper_ea = op0.addr
                if op0.addr == register_helper_ea:
                    raw = ida_bytes.get_strlit_contents(rcx_ea, -1, ida_nalt.STRTYPE_C) if rcx_ea else None
                    name = raw.decode("utf-8", errors="replace") if raw is not None else None
                    activities.append((edx_val, name, rcx_ea))
                    rcx_ea = None
                    edx_val = None
        ea = idc.next_head(ea, f.end_ea)

    return {
        "binary": bin_name,
        "prefix": prefix,
        "func_ea": f.start_ea,
        "func_end": f.end_ea,
        "func_size": f.size(),
        "helper_ea": register_helper_ea,
        "activities": activities,
    }


def load_repo_activities(repo_root=None):
    """Parse ACT_* names from ai_activity.h and terror_activity_names.inc."""
    candidates = []
    if repo_root:
        candidates.append(repo_root)
    candidates.extend([os.getcwd(), DEFAULT_REPO_ROOT])

    root = None
    for c in candidates:
        if c and os.path.isfile(os.path.join(c, "src", "game", "shared", "ai_activity.h")):
            root = c
            break
    if root is None:
        return None

    ai_h_path = os.path.join(root, "src", "game", "shared", "ai_activity.h")
    terror_inc_path = os.path.join(root, "src", "game", "shared", "l4d2", "terror_activity_names.inc")

    ai_names = set()
    in_enum = False
    with open(ai_h_path, "r", encoding="utf-8", errors="replace") as fh:
        for line in fh:
            if "typedef enum" in line:
                in_enum = True
                continue
            if in_enum and "} Activity;" in line:
                break
            if in_enum:
                m = re.match(r"^\s*(ACT_[A-Z0-9_]+)\b", line)
                if m:
                    ai_names.add(m.group(1))

    terror_names = set()
    if os.path.isfile(terror_inc_path):
        with open(terror_inc_path, "r", encoding="utf-8", errors="replace") as fh:
            for line in fh:
                m = re.search(r"TERROR_ACTIVITY\(\s*(ACT_[A-Z0-9_]+)\s*\)", line)
                if m:
                    terror_names.add(m.group(1))

    return {
        "repo_root": root,
        "ai_activity_h": ai_names,
        "terror_activity_names_inc": terror_names,
        "repo_union": ai_names | terror_names,
    }


def compare_with_repo(activities, repo_root=None):
    repo = load_repo_activities(repo_root)
    if repo is None:
        return None
    ins_names = {name for _, name, _ in activities if name}
    shared_ai = ins_names & repo["ai_activity_h"]
    shared_terror = ins_names & repo["terror_activity_names_inc"]
    shared_union = ins_names & repo["repo_union"]
    ins_only = ins_names - repo["repo_union"]
    repo_only = repo["repo_union"] - ins_names
    return {
        "repo_root": repo["repo_root"],
        "ai_activity_h_count": len(repo["ai_activity_h"]),
        "terror_inc_count": len(repo["terror_activity_names_inc"]),
        "repo_union_count": len(repo["repo_union"]),
        "shared_with_ai_h": len(shared_ai),
        "shared_with_terror_inc": len(shared_terror),
        "shared_union": len(shared_union),
        "ins_only": len(ins_only),
        "repo_only": len(repo_only),
    }


def main(print_all=False, repo_root=None):
    data = extract_activities()
    p = data["prefix"]
    acts = data["activities"]
    ids = [a[0] for a in acts]
    names = [a[1] for a in acts]

    min_id = min(ids) if ids else None
    max_id = max(ids) if ids else None
    gaps = sorted(set(range(min_id, max_id + 1)) - set(ids)) if ids else []
    dup_ids = [k for k, v in Counter(ids).items() if v > 1]
    dup_names = [k for k, v in Counter(names).items() if v > 1]
    none_names = sum(1 for n in names if not n)

    print(f"=== Activity Dump: {data['binary']} ===")
    print(
        f"Function: {p}:0x{data['func_ea']:x}..0x{data['func_end']:x} "
        f"(size={data['func_size']} bytes)"
    )
    print(f"Helper:   {p}:0x{data['helper_ea']:x}")
    print(f"Count:    {len(acts)} entries (IDs {min_id}..{max_id} inclusive)")
    print(
        f"Integrity: gaps={len(gaps)} dup_ids={len(dup_ids)} "
        f"dup_names={len(dup_names)} null_names={none_names}"
    )
    print("\nFirst 5:")
    for aid, name, sea in acts[:5]:
        print(f"  {aid:5d}  {name}  ({p}:0x{sea:x})")
    print("Last 5:")
    for aid, name, sea in acts[-5:]:
        print(f"  {aid:5d}  {name}  ({p}:0x{sea:x})")

    cmp_res = compare_with_repo(acts, repo_root=repo_root)
    if cmp_res:
        print(f"\nRepo comparison ({cmp_res['repo_root']}):")
        print(f"  ai_activity.h:             {cmp_res['ai_activity_h_count']}")
        print(f"  terror_activity_names.inc: {cmp_res['terror_inc_count']}")
        print(f"  repo union:                {cmp_res['repo_union_count']}")
        print(f"  shared (vs ai_activity.h): {cmp_res['shared_with_ai_h']}")
        print(f"  shared (vs terror_inc):    {cmp_res['shared_with_terror_inc']}")
        print(f"  shared (vs repo union):    {cmp_res['shared_union']}")
        print(f"  INS-only:                  {cmp_res['ins_only']}")
        print(f"  repo-only:                 {cmp_res['repo_only']}")
    else:
        print("\nRepo comparison: skipped (repo root not found)")

    if print_all:
        print("\nid\tname\tstr_ea")
        for aid, name, sea in acts:
            print(f"{aid}\t{name}\t{p}:0x{sea:x}")

    return data, cmp_res


if globals().get("__name__") == "__main__" or not globals().get("__file__"):
    main(print_all=False)

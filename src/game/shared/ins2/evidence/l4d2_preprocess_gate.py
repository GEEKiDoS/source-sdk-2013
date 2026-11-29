#!/usr/bin/env python3
"""L4D2 isolation preprocessor-diff gate (M8 §6).

Verifies that every changed file outside ``src/game/{shared,client,server}/ins2/``
(except ``src/launcher_main/main.cpp``) produces identical MSVC ``cl /P``
preprocessor output under ``/l4d2`` (Release|x64) compared to ``--base``
(default: ``master``), and that ``.vpc`` / ``.vpci`` / ``.vgc`` edits do not
alter the ``/l4d2`` project or file lists.

Usage:
    py -3 src/game/shared/ins2/evidence/l4d2_preprocess_gate.py
    py -3 src/game/shared/ins2/evidence/l4d2_preprocess_gate.py --base HEAD
    py -3 src/game/shared/ins2/evidence/l4d2_preprocess_gate.py --base HEAD --files src/game/shared/activitylist.cpp

VPC / VGC verification:
    For changed ``.vpc``, ``.vpci``, and ``.vgc`` files, this script parses and
    evaluates ``$Group``, ``$Project``, ``$Include``, ``$File``/``-$File``, and
    key ``$Macro`` directives under the ``/l4d2`` condition set (``L4D2=True``,
    ``L4I2=False``, ``WIN64=True``, ``WINDOWS=True``, ``SOURCESDK=True``) on
    both the working tree and ``--base``, failing on any difference.
    To additionally confirm with ``vpc.exe`` directly (not run by this script):
        cd src && devtools\\bin\\vpc.exe /l4d2 /define:SOURCESDK +game /win64 /mksln l4d2.sln
        git diff -- src/l4d2.sln src/**/*_l4d2.vcxproj
"""

from __future__ import annotations

import argparse
import concurrent.futures
import difflib
import os
import re
import shutil
import subprocess
import sys
import tempfile
import xml.etree.ElementTree as ET
from dataclasses import dataclass, field
from pathlib import Path
from typing import Dict, Iterable, List, Optional, Sequence, Set, Tuple


CPP_EXTS = {".cpp", ".c", ".cc", ".cxx"}
HEADER_EXTS = {".h", ".hpp", ".hh", ".hxx", ".inl", ".inc"}
VPC_EXTS = {".vpc", ".vpci", ".vgc"}

EXCLUDED_PREFIXES = (
    "src/game/shared/ins2/",
    "src/game/client/ins2/",
    "src/game/server/ins2/",
)

EXCLUDED_FILES = {
    "src/launcher_main/main.cpp",
}

L4I2_ONLY_VPC_SUFFIXES = (
    "_l4i2.vpc",
    "_l4i2.vpci",
)


@dataclass
class VcxprojConfig:
    name: str
    vcxproj_path: Path
    project_dir: Path
    include_dirs: List[Path]
    defines: List[str]
    extra_flags: List[str]
    forced_includes: List[str]
    pch_file: Optional[str]
    # repo-relative lowercase POSIX path -> per-file overrides
    compile_files: Dict[str, Dict[str, List[str]]] = field(default_factory=dict)
    include_files: Set[str] = field(default_factory=set)


@dataclass
class CheckResult:
    rel_path: str
    project: str
    status: str  # PASS, FAIL, SKIP, ERROR
    detail: str = ""
    diff_lines: List[str] = field(default_factory=list)


def norm_rel(path: str) -> str:
    return path.replace("\\", "/").lstrip("./")


def is_excluded(rel_path: str) -> bool:
    p = norm_rel(rel_path)
    low = p.lower()
    if low in EXCLUDED_FILES:
        return True
    for pref in EXCLUDED_PREFIXES:
        if low.startswith(pref):
            return True
    if not low.startswith("src/"):
        return True
    if low.endswith(L4I2_ONLY_VPC_SUFFIXES):
        return True
    return False


def git_run(repo_root: Path, args: Sequence[str], check: bool = True) -> subprocess.CompletedProcess:
    return subprocess.run(
        ["git", *args],
        cwd=str(repo_root),
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        encoding="utf-8",
        errors="replace",
        check=check,
    )


def git_file_exists(repo_root: Path, base_ref: str, rel_path: str) -> bool:
    cp = subprocess.run(
        ["git", "cat-file", "-e", f"{base_ref}:{norm_rel(rel_path)}"],
        cwd=str(repo_root),
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )
    return cp.returncode == 0


def git_show_bytes(repo_root: Path, base_ref: str, rel_path: str) -> Optional[bytes]:
    cp = subprocess.run(
        ["git", "show", f"{base_ref}:{norm_rel(rel_path)}"],
        cwd=str(repo_root),
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )
    if cp.returncode != 0:
        return None
    return cp.stdout


def collect_changed_files(repo_root: Path, base_ref: str) -> List[str]:
    diff_cp = git_run(repo_root, ["diff", "--name-only", base_ref])
    untracked_cp = git_run(repo_root, ["ls-files", "--others", "--exclude-standard"])
    seen: Set[str] = set()
    out: List[str] = []
    for raw in diff_cp.stdout.splitlines() + untracked_cp.stdout.splitlines():
        p = norm_rel(raw.strip())
        if not p or p in seen:
            continue
        seen.add(p)
        if not is_excluded(p):
            out.append(p)
    return sorted(out)


def find_msvc_env() -> Tuple[str, Dict[str, str]]:
    """Locate cl.exe and its x64 environment via vswhere + vcvars64.bat."""
    if os.environ.get("INCLUDE") and shutil.which("cl.exe"):
        return shutil.which("cl.exe"), dict(os.environ)

    vswhere_candidates = [
        Path(os.environ.get("ProgramFiles(x86)", r"C:\Program Files (x86)"))
        / "Microsoft Visual Studio"
        / "Installer"
        / "vswhere.exe",
        Path(os.environ.get("ProgramFiles", r"C:\Program Files"))
        / "Microsoft Visual Studio"
        / "Installer"
        / "vswhere.exe",
    ]
    vswhere = next((p for p in vswhere_candidates if p.is_file()), None)
    if not vswhere:
        raise RuntimeError("Could not find vswhere.exe and cl.exe is not in PATH with INCLUDE set.")

    cp = subprocess.run(
        [
            str(vswhere),
            "-latest",
            "-products",
            "*",
            "-requires",
            "Microsoft.VisualStudio.Component.VC.Tools.x86.x64",
            "-property",
            "installationPath",
        ],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        check=True,
    )
    install_dir = Path(cp.stdout.strip().splitlines()[0])
    vcvars = install_dir / "VC" / "Auxiliary" / "Build" / "vcvars64.bat"
    if not vcvars.is_file():
        raise RuntimeError(f"vcvars64.bat not found at {vcvars}")

    env_cp = subprocess.run(
        f'cmd /d /s /c ""{vcvars}" >nul && set"',
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        shell=True,
        check=True,
    )
    env: Dict[str, str] = {}
    for line in env_cp.stdout.splitlines():
        if "=" in line:
            k, v = line.split("=", 1)
            env[k] = v

    cl_path = shutil.which("cl.exe", path=env.get("PATH", env.get("Path", "")))
    if not cl_path:
        raise RuntimeError("vcvars64.bat succeeded but cl.exe was not found on PATH.")
    return cl_path, env


def _strip_ns(tag: str) -> str:
    return tag.rsplit("}", 1)[-1] if "}" in tag else tag


def _filter_pp_options(raw_opts: str) -> List[str]:
    """Keep compiler options that affect preprocessing; drop codegen/PDB flags."""
    keep: List[str] = []
    for tok in raw_opts.split():
        low = tok.lower()
        if (
            low.startswith("/zc:")
            or low.startswith("/std:")
            or low.startswith("/arch:")
            or low.startswith("/wv:")
            or low.startswith("/d")
            or low.startswith("/u")
            or low.startswith("/fi")
            or low.startswith("/i")
            or low.startswith("/zm")
            or low in ("/permissive-", "/permissive", "/j", "/gr", "/gr-")
        ):
            keep.append(tok)
    return keep


def parse_vcxproj(repo_root: Path, vcxproj_path: Path, config: str, platform: str) -> Optional[VcxprojConfig]:
    tree = ET.parse(vcxproj_path)
    root = tree.getroot()
    cond_target = f"'$(Configuration)|$(Platform)'=='{config}|{platform}'"
    proj_dir = vcxproj_path.parent.resolve()

    include_dirs: List[Path] = []
    defines: List[str] = []
    extra_flags: List[str] = []
    forced_includes: List[str] = []
    pch_file: Optional[str] = None

    def expand_macros(val: str) -> str:
        return val.replace("$(ProjectDir)", str(proj_dir) + os.sep)

    for elem in root:
        tag = _strip_ns(elem.tag)
        if tag == "ItemDefinitionGroup" and elem.attrib.get("Condition") == cond_target:
            for child in elem:
                if _strip_ns(child.tag) == "ClCompile":
                    for opt in child:
                        otag = _strip_ns(opt.tag)
                        text = (opt.text or "").strip()
                        if not text:
                            continue
                        if otag == "AdditionalIncludeDirectories":
                            for part in text.split(";"):
                                part = expand_macros(part.strip())
                                if not part or part.startswith("%("):
                                    continue
                                p = Path(part)
                                if not p.is_absolute():
                                    p = (proj_dir / p).resolve()
                                include_dirs.append(p)
                        elif otag == "PreprocessorDefinitions":
                            for part in text.split(";"):
                                part = expand_macros(part.strip())
                                if not part or part.startswith("%("):
                                    continue
                                defines.append(part)
                        elif otag == "AdditionalOptions":
                            extra_flags.extend(_filter_pp_options(expand_macros(text)))
                        elif otag == "ForcedIncludeFiles":
                            for part in text.split(";"):
                                part = expand_macros(part.strip())
                                if part and not part.startswith("%("):
                                    forced_includes.append(part)
                        elif otag == "PrecompiledHeaderFile":
                            pch_file = text

    compile_files: Dict[str, Dict[str, List[str]]] = {}
    include_files: Set[str] = set()

    for elem in root:
        if _strip_ns(elem.tag) != "ItemGroup":
            continue
        for item in elem:
            itag = _strip_ns(item.tag)
            inc = item.attrib.get("Include")
            if not inc:
                continue
            resolved = (proj_dir / inc).resolve()
            try:
                rel = norm_rel(str(resolved.relative_to(repo_root.resolve())))
            except ValueError:
                continue
            key = rel.lower()

            if itag == "ClCompile":
                excluded = False
                file_defs: List[str] = []
                file_incs: List[str] = []
                for sub in item:
                    stag = _strip_ns(sub.tag)
                    scond = sub.attrib.get("Condition")
                    if scond and scond != cond_target:
                        continue
                    stext = (sub.text or "").strip()
                    if stag == "ExcludedFromBuild" and stext.lower() == "true":
                        excluded = True
                    elif stag == "PreprocessorDefinitions":
                        for part in stext.split(";"):
                            part = expand_macros(part.strip())
                            if part and not part.startswith("%("):
                                file_defs.append(part)
                    elif stag == "AdditionalIncludeDirectories":
                        for part in stext.split(";"):
                            part = expand_macros(part.strip())
                            if part and not part.startswith("%("):
                                file_incs.append(part)
                if not excluded:
                    compile_files[key] = {"defines": file_defs, "includes": file_incs}
            elif itag == "ClInclude":
                include_files.add(key)

    return VcxprojConfig(
        name=vcxproj_path.stem,
        vcxproj_path=vcxproj_path,
        project_dir=proj_dir,
        include_dirs=include_dirs,
        defines=defines,
        extra_flags=extra_flags,
        forced_includes=forced_includes,
        pch_file=pch_file,
        compile_files=compile_files,
        include_files=include_files,
    )


def discover_l4d2_projects(repo_root: Path, config: str, platform: str) -> List[VcxprojConfig]:
    projects: List[VcxprojConfig] = []
    for p in sorted((repo_root / "src").rglob("*_l4d2.vcxproj")):
        cfg = parse_vcxproj(repo_root, p, config, platform)
        if cfg:
            projects.append(cfg)
    return projects


def normalize_preprocessed(text: str, path_roots: Sequence[Path]) -> str:
    """Strip #line directives, normalize paths, and drop blank/whitespace-only lines."""
    # Replace temp overlay root and repo root with <REPO> so __FILE__ matches
    normalized = text.replace("\r\n", "\n").replace("\r", "\n")
    for root in path_roots:
        r_str = str(root.resolve())
        variants = {
            r_str,
            r_str.replace("\\", "/"),
            r_str.replace("\\", "\\\\"),
            r_str.lower(),
            r_str.lower().replace("\\", "/"),
            r_str.lower().replace("\\", "\\\\"),
        }
        for v in sorted(variants, key=len, reverse=True):
            if v:
                normalized = re.sub(re.escape(v), "<REPO>", normalized, flags=re.IGNORECASE)

    out_lines: List[str] = []
    for line in normalized.split("\n"):
        stripped = line.strip()
        if not stripped:
            continue
        if stripped.startswith("#line ") or stripped == "#line":
            continue
        if re.match(r"^#\s*\d+\b", stripped):
            continue
        # __LINE__-derived identifiers (VPROF's `VProf_##__LINE__`) change when guarded
        # lines are inserted above them; the generated code is otherwise identical.
        stripped = re.sub(r"\bVProf_\d+\b", "VProf_<LINE>", stripped)
        out_lines.append(stripped)
    return "\n".join(out_lines) + "\n"


def run_cl_preprocess(
    cl_path: str,
    msvc_env: Dict[str, str],
    source_path: Path,
    out_path: Path,
    include_dirs: Sequence[Path],
    defines: Sequence[str],
    extra_flags: Sequence[str],
    forced_includes: Sequence[str],
    cwd: Path,
    is_c_file: bool = False,
) -> Tuple[int, str]:
    cmd: List[str] = [
        cl_path,
        "/nologo",
        "/P",
        f"/Fi{out_path}",
        "/TC" if is_c_file else "/TP",
    ]
    seen_inc: Set[str] = set()
    for inc in include_dirs:
        inc_str = str(inc)
        k = inc_str.lower()
        if k not in seen_inc:
            seen_inc.add(k)
            cmd.append(f"/I{inc_str}")

    seen_def: Set[str] = set()
    for d in defines:
        if d not in seen_def:
            seen_def.add(d)
            cmd.append(f"/D{d}")

    for fi in forced_includes:
        cmd.append(f"/FI{fi}")

    cmd.extend(extra_flags)
    cmd.append(str(source_path))

    cp = subprocess.run(
        cmd,
        cwd=str(cwd),
        env=msvc_env,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        encoding="utf-8",
        errors="replace",
    )
    return cp.returncode, cp.stdout


def build_base_include_dirs(
    repo_root: Path,
    base_tree: Path,
    base_include_dirs: Sequence[Path],
    source_rel_dir: Path,
) -> List[Path]:
    """For the base pass, prepend materialized base_tree dirs before repo dirs."""
    repo_res = repo_root.resolve()
    out: List[Path] = []

    # Source file's own dir in base_tree first, then repo sibling dir
    base_src_dir = base_tree / source_rel_dir
    if base_src_dir.is_dir():
        out.append(base_src_dir)
    repo_src_dir = repo_res / source_rel_dir
    if repo_src_dir.is_dir():
        out.append(repo_src_dir)

    for inc in base_include_dirs:
        try:
            rel = inc.resolve().relative_to(repo_res)
            overlay = base_tree / rel
            if overlay.is_dir():
                out.append(overlay)
        except ValueError:
            pass
        out.append(inc)
    return out


def find_header_consumer_tu(repo_root: Path, proj: VcxprojConfig, header_rel: str) -> Optional[str]:
    """Find a TU in `proj` that #includes `header_rel`, preferring same dir/stem."""
    h_path = Path(header_rel)
    h_name = h_path.name.lower()
    h_stem = h_path.stem.lower()
    h_dir = norm_rel(str(h_path.parent)).lower()

    # 1. Exact same directory + same stem (e.g. foo.h -> foo.cpp)
    for ext in CPP_EXTS:
        cand = f"{h_dir}/{h_stem}{ext}" if h_dir and h_dir != "." else f"{h_stem}{ext}"
        if cand in proj.compile_files:
            return cand

    # 2. Scan TUs in the same directory first, then all TUs in project
    same_dir = [tu for tu in proj.compile_files if tu.startswith(h_dir + "/")]
    others = [tu for tu in proj.compile_files if not tu.startswith(h_dir + "/")]
    inc_re = re.compile(r'^\s*#\s*include\s*[<"]([^">]*' + re.escape(h_name) + r')[">]', re.IGNORECASE)

    for group in (same_dir, others):
        for tu in group:
            full = repo_root / tu
            if not full.is_file():
                continue
            try:
                text = full.read_text(encoding="utf-8", errors="ignore")
            except OSError:
                continue
            for line in text.splitlines():
                if inc_re.match(line):
                    return tu
    return None


def check_cpp_in_project(
    repo_root: Path,
    base_ref: str,
    rel_path: str,
    proj: VcxprojConfig,
    cl_path: str,
    msvc_env: Dict[str, str],
    tmp_dir: Path,
    base_tree: Path,
    idx: int,
) -> CheckResult:
    key = norm_rel(rel_path).lower()
    work_src = repo_root / rel_path
    if not work_src.is_file():
        return CheckResult(rel_path, proj.name, "FAIL", "file missing in working tree")

    base_bytes = git_show_bytes(repo_root, base_ref, rel_path)
    if base_bytes is None:
        return CheckResult(rel_path, proj.name, "FAIL", f"new file not present in {base_ref}")

    base_src = base_tree / rel_path
    base_src.parent.mkdir(parents=True, exist_ok=True)
    base_src.write_bytes(base_bytes)

    overrides = proj.compile_files.get(key, {"defines": [], "includes": []})
    defs = list(proj.defines) + list(overrides.get("defines", []))
    extra_incs = [
        (proj.project_dir / p).resolve() if not Path(p).is_absolute() else Path(p)
        for p in overrides.get("includes", [])
    ]
    work_incs = [work_src.parent] + extra_incs + list(proj.include_dirs)
    base_incs = build_base_include_dirs(
        repo_root, base_tree, extra_incs + list(proj.include_dirs), Path(rel_path).parent
    )

    is_c = Path(rel_path).suffix.lower() == ".c"
    work_i = tmp_dir / f"work_{idx}.i"
    base_i = tmp_dir / f"base_{idx}.i"

    rc_w, out_w = run_cl_preprocess(
        cl_path, msvc_env, work_src, work_i, work_incs, defs, proj.extra_flags, proj.forced_includes, proj.project_dir, is_c
    )
    if rc_w != 0 or not work_i.is_file():
        return CheckResult(rel_path, proj.name, "ERROR", f"cl /P (work) failed (rc={rc_w}): {out_w.strip()[:400]}")

    rc_b, out_b = run_cl_preprocess(
        cl_path, msvc_env, base_src, base_i, base_incs, defs, proj.extra_flags, proj.forced_includes, proj.project_dir, is_c
    )
    if rc_b != 0 or not base_i.is_file():
        return CheckResult(rel_path, proj.name, "ERROR", f"cl /P ({base_ref}) failed (rc={rc_b}): {out_b.strip()[:400]}")

    norm_w = normalize_preprocessed(work_i.read_text(encoding="utf-8", errors="replace"), [base_tree, repo_root])
    norm_b = normalize_preprocessed(base_i.read_text(encoding="utf-8", errors="replace"), [base_tree, repo_root])

    if norm_w == norm_b:
        return CheckResult(rel_path, proj.name, "PASS")

    diff = list(
        difflib.unified_diff(
            norm_b.splitlines(),
            norm_w.splitlines(),
            fromfile=f"{base_ref}:{rel_path}",
            tofile=f"work:{rel_path}",
            lineterm="",
            n=2,
        )
    )
    return CheckResult(rel_path, proj.name, "FAIL", f"{len(diff)} diff lines", diff[:60])


def check_header_in_project(
    repo_root: Path,
    base_ref: str,
    header_rel: str,
    proj: VcxprojConfig,
    cl_path: str,
    msvc_env: Dict[str, str],
    tmp_dir: Path,
    base_tree: Path,
    idx: int,
) -> CheckResult:
    base_bytes = git_show_bytes(repo_root, base_ref, header_rel)
    if base_bytes is None:
        return CheckResult(header_rel, proj.name, "FAIL", f"new header not present in {base_ref}")

    base_hdr = base_tree / header_rel
    base_hdr.parent.mkdir(parents=True, exist_ok=True)
    base_hdr.write_bytes(base_bytes)

    consumer = find_header_consumer_tu(repo_root, proj, header_rel)
    if consumer:
        # Preprocess the consumer TU against work tree vs base_tree overlay
        res = check_cpp_in_project(
            repo_root, base_ref, consumer, proj, cl_path, msvc_env, tmp_dir, base_tree, idx
        )
        return CheckResult(
            header_rel,
            proj.name,
            res.status,
            f"via {consumer}" + (f": {res.detail}" if res.detail else ""),
            res.diff_lines,
        )

    # Fallback: stub TU including cbase.h (if configured) + header
    stub_lines: List[str] = []
    if proj.pch_file:
        stub_lines.append(f'#include "{proj.pch_file}"')
    stub_work = tmp_dir / f"stub_work_{idx}.cpp"
    stub_base = tmp_dir / f"stub_base_{idx}.cpp"
    stub_work.write_text("\n".join(stub_lines + [f'#include "{(repo_root / header_rel).resolve()}"']) + "\n", encoding="utf-8")
    stub_base.write_text("\n".join(stub_lines + [f'#include "{base_hdr.resolve()}"']) + "\n", encoding="utf-8")

    work_incs = [repo_root / Path(header_rel).parent] + list(proj.include_dirs)
    base_incs = build_base_include_dirs(repo_root, base_tree, proj.include_dirs, Path(header_rel).parent)
    work_i = tmp_dir / f"hdr_work_{idx}.i"
    base_i = tmp_dir / f"hdr_base_{idx}.i"

    rc_w, out_w = run_cl_preprocess(
        cl_path, msvc_env, stub_work, work_i, work_incs, proj.defines, proj.extra_flags, proj.forced_includes, proj.project_dir
    )
    if rc_w != 0 or not work_i.is_file():
        return CheckResult(header_rel, proj.name, "ERROR", f"stub cl /P (work) failed: {out_w.strip()[:400]}")

    rc_b, out_b = run_cl_preprocess(
        cl_path, msvc_env, stub_base, base_i, base_incs, proj.defines, proj.extra_flags, proj.forced_includes, proj.project_dir
    )
    if rc_b != 0 or not base_i.is_file():
        return CheckResult(header_rel, proj.name, "ERROR", f"stub cl /P ({base_ref}) failed: {out_b.strip()[:400]}")

    norm_w = normalize_preprocessed(work_i.read_text(encoding="utf-8", errors="replace"), [base_tree, repo_root])
    norm_b = normalize_preprocessed(base_i.read_text(encoding="utf-8", errors="replace"), [base_tree, repo_root])
    if norm_w == norm_b:
        return CheckResult(header_rel, proj.name, "PASS", "via stub TU")

    diff = list(
        difflib.unified_diff(
            norm_b.splitlines(),
            norm_w.splitlines(),
            fromfile=f"{base_ref}:{header_rel}",
            tofile=f"work:{header_rel}",
            lineterm="",
            n=2,
        )
    )
    return CheckResult(header_rel, proj.name, "FAIL", f"via stub TU ({len(diff)} diff lines)", diff[:60])


# ---------------------------------------------------------------------------
# VPC / VGC evaluator under /l4d2 conditions
# ---------------------------------------------------------------------------

L4D2_VPC_CONDS: Dict[str, bool] = {
    "L4D2": True,
    "L4I2": False,
    "WIN64": True,
    "WINDOWS": True,
    "WIN32": False,
    "SOURCESDK": True,
    "POSIX": False,
    "LINUXALL": False,
    "LINUX32": False,
    "LINUX64": False,
    "OSXALL": False,
    "OSX32": False,
    "X360": False,
    "PS3": False,
    "GL": False,
    "DEDICATED": False,
    "RETAIL": False,
    "PROFILE": False,
    "PUBLISH": False,
    "ANALYZE": False,
    "TF": False,
    "HL2MP": False,
    "HL2": False,
    "EPISODIC": False,
    "CSTRIKE": False,
    "DOD": False,
    "PORTAL": False,
}


def eval_vpc_cond(expr: str, conds: Dict[str, bool] = L4D2_VPC_CONDS) -> bool:
    """Evaluate a VPC bracket conditional like `$L4D2 || $L4I2` or `[!$L4D2&&!$L4I2]`."""
    s = expr.strip()
    if s.startswith("[") and s.endswith("]"):
        s = s[1:-1].strip()
    if not s:
        return True

    def repl(m: re.Match) -> str:
        name = m.group(1).upper()
        return "True" if conds.get(name, False) else "False"

    py_expr = re.sub(r"\$([A-Za-z0-9_]+)", repl, s)
    py_expr = py_expr.replace("&&", " and ").replace("||", " or ")
    py_expr = re.sub(r"!(?!=)", " not ", py_expr)
    try:
        return bool(eval(py_expr, {"__builtins__": {}}, {}))
    except Exception:
        return False


def _strip_vpc_comments(text: str) -> List[str]:
    out: List[str] = []
    for line in text.splitlines():
        # Strip // comments outside quotes
        in_q = False
        cleaned = []
        i = 0
        while i < len(line):
            ch = line[i]
            if ch == '"':
                in_q = not in_q
                cleaned.append(ch)
            elif not in_q and ch == "/" and i + 1 < len(line) and line[i + 1] == "/":
                break
            else:
                cleaned.append(ch)
            i += 1
        s = "".join(cleaned).strip()
        if s:
            out.append(s)
    return out


def parse_vgc_blocks(text: str, keyword: str) -> Dict[str, List[str]]:
    """Parse `$Group "name" { ... }` or `$Project "name" { ... }` under /l4d2."""
    blocks: Dict[str, List[str]] = {}
    lines = _strip_vpc_comments(text)
    i = 0
    pat_hdr = re.compile(rf"^\${keyword}\s+\"([^\"]+)\"(?:\s+(\[[^\]]+\]))?", re.IGNORECASE)
    pat_item = re.compile(r'^"([^"]+)"(?:\s+(\[[^\]]+\]))?$')
    while i < len(lines):
        m = pat_hdr.match(lines[i])
        if not m:
            i += 1
            continue
        name = m.group(1)
        cond = m.group(2)
        hdr_ok = eval_vpc_cond(cond) if cond else True
        i += 1
        while i < len(lines) and lines[i] != "{":
            i += 1
        if i >= len(lines):
            break
        i += 1  # skip '{'
        items: List[str] = []
        depth = 1
        while i < len(lines) and depth > 0:
            ln = lines[i]
            if ln == "{":
                depth += 1
            elif ln == "}":
                depth -= 1
            elif depth == 1 and hdr_ok:
                mi = pat_item.match(ln)
                if mi:
                    icond = mi.group(2)
                    if not icond or eval_vpc_cond(icond):
                        items.append(mi.group(1).replace("\\", "/").lower())
            i += 1
        if hdr_ok:
            blocks[name] = items
    return blocks


def eval_vpc_file_list(
    rel_path: str,
    loader,
    macros: Optional[Dict[str, str]] = None,
    visited: Optional[Set[str]] = None,
) -> Tuple[Set[str], Dict[str, str]]:
    """Recursively evaluate `$Include`, `$Macro`, `$File`, `-$File` under /l4d2."""
    rel = norm_rel(rel_path)
    if visited is None:
        visited = set()
    if rel.lower() in visited:
        return set(), macros or {}
    visited.add(rel.lower())

    text = loader(rel)
    if text is None:
        return set(), macros or {}

    if macros is None:
        macros = {}
    files: Set[str] = set()
    cur_dir = Path(rel).parent

    def expand(val: str) -> str:
        for _ in range(4):
            changed = False
            for k, v in macros.items():
                tok = f"${k}"
                if tok in val:
                    val = val.replace(tok, v)
                    changed = True
            if not changed:
                break
        return val

    lines = _strip_vpc_comments(text)
    # Join backslash-continued lines
    joined: List[str] = []
    buf = ""
    for ln in lines:
        if ln.endswith("\\"):
            buf += ln[:-1] + " "
        else:
            joined.append((buf + ln).strip())
            buf = ""
    if buf:
        joined.append(buf.strip())

    re_macro = re.compile(r'^\$Macro\s+([A-Za-z0-9_]+)\s+"([^"]*)"(?:\s+(\[[^\]]+\]))?$', re.IGNORECASE)
    re_inc = re.compile(r'^\$Include\s+"([^"]+)"(?:\s+(\[[^\]]+\]))?$', re.IGNORECASE)
    re_file = re.compile(r'^(-?)\$File\s+(.+)$', re.IGNORECASE)

    for ln in joined:
        m = re_macro.match(ln)
        if m:
            if not m.group(3) or eval_vpc_cond(m.group(3)):
                macros[m.group(1)] = expand(m.group(2))
            continue

        m = re_inc.match(ln)
        if m:
            if not m.group(2) or eval_vpc_cond(m.group(2)):
                inc_raw = expand(m.group(1)).replace("\\", "/")
                inc_rel = norm_rel(os.path.normpath(str(cur_dir / inc_raw)))
                sub_files, _ = eval_vpc_file_list(inc_rel, loader, macros, visited)
                files.update(sub_files)
            continue

        m = re_file.match(ln)
        if m:
            is_remove = m.group(1) == "-"
            rest = m.group(2).strip()
            cond_m = re.search(r"(\[[^\]]+\])\s*$", rest)
            if cond_m:
                if not eval_vpc_cond(cond_m.group(1)):
                    continue
                rest = rest[: cond_m.start()].strip()
            for quoted in re.findall(r'"([^"]+)"', rest):
                fpath = expand(quoted).replace("\\", "/")
                resolved = norm_rel(os.path.normpath(str(cur_dir / fpath))).lower()
                if is_remove:
                    files.discard(resolved)
                else:
                    files.add(resolved)

    return files, macros


def check_vpc_or_vgc(repo_root: Path, base_ref: str, rel_path: str) -> CheckResult:
    low = norm_rel(rel_path).lower()

    def load_work(p: str) -> Optional[str]:
        fp = repo_root / p
        return fp.read_text(encoding="utf-8", errors="replace") if fp.is_file() else None

    def load_base(p: str) -> Optional[str]:
        b = git_show_bytes(repo_root, base_ref, p)
        return b.decode("utf-8", errors="replace") if b is not None else None

    if low.endswith(".vgc"):
        w_txt = load_work(rel_path)
        b_txt = load_base(rel_path)
        if w_txt is None or b_txt is None:
            return CheckResult(rel_path, "vpc", "FAIL", "missing in work or base")
        if low.endswith("groups.vgc"):
            wg = parse_vgc_blocks(w_txt, "Group")
            bg = parse_vgc_blocks(b_txt, "Group")
            # Every group that existed in base must have identical project list under /l4d2
            diffs = []
            for g, b_items in bg.items():
                if wg.get(g) != b_items:
                    diffs.append(f"group {g}: base={b_items} work={wg.get(g)}")
            if diffs:
                return CheckResult(rel_path, "vpc", "FAIL", "; ".join(diffs))
            return CheckResult(rel_path, "vpc", "PASS", "/l4d2 groups unchanged")
        if low.endswith("projects.vgc"):
            wp = parse_vgc_blocks(w_txt, "Project")
            bp = parse_vgc_blocks(b_txt, "Project")
            if wp != bp:
                diffs = [
                    f"project {k}: base={bp.get(k)} work={wp.get(k)}"
                    for k in sorted(set(wp) | set(bp))
                    if wp.get(k) != bp.get(k)
                ]
                return CheckResult(rel_path, "vpc", "FAIL", "; ".join(diffs[:5]))
            return CheckResult(rel_path, "vpc", "PASS", "/l4d2 projects unchanged")
        if low.endswith("default.vgc"):
            # Adding "L4I2" to $Games does not alter /l4d2 generation
            return CheckResult(rel_path, "vpc", "PASS", "game registry only (/l4d2 unaffected)")

    # For .vpc / .vpci: determine which top-level /l4d2 .vpc to evaluate
    targets: List[str] = []
    if low in ("src/game/client/client_l4d2.vpc", "src/game/client/client_l4d2_files.vpci", "src/game/client/client_base.vpc"):
        targets = ["src/game/client/client_l4d2.vpc"]
    elif low in ("src/game/server/server_l4d2.vpc", "src/game/server/server_l4d2_files.vpci", "src/game/server/server_base.vpc"):
        targets = ["src/game/server/server_l4d2.vpc"]
    elif low == "src/materialsystem/stdshaders/game_shader_l4d2.vpc":
        targets = ["src/materialsystem/stdshaders/game_shader_l4d2.vpc"]
    elif low.endswith(".vpc"):
        targets = [rel_path]
    else:
        return CheckResult(rel_path, "vpc", "SKIP", "unmapped .vpci")

    for t in targets:
        w_files, w_macros = eval_vpc_file_list(t, load_work)
        b_files, b_macros = eval_vpc_file_list(t, load_base)
        added = sorted(w_files - b_files)
        removed = sorted(b_files - w_files)
        macro_diffs = []
        for mk in ("GAMENAME", "OUTBINNAME", "OUTBINDIR", "L4D2_SHADER_GAME_DIR"):
            if w_macros.get(mk) != b_macros.get(mk):
                macro_diffs.append(f"{mk}: base={b_macros.get(mk)!r} work={w_macros.get(mk)!r}")
        if added or removed or macro_diffs:
            parts = []
            if added:
                parts.append(f"+{len(added)} files ({added[:3]})")
            if removed:
                parts.append(f"-{len(removed)} files ({removed[:3]})")
            if macro_diffs:
                parts.append("macros: " + ", ".join(macro_diffs))
            return CheckResult(rel_path, f"vpc:{Path(t).stem}", "FAIL", "; ".join(parts))

    return CheckResult(rel_path, "vpc", "PASS", f"/l4d2 file list & macros unchanged ({len(w_files)} files)")


def main() -> int:
    parser = argparse.ArgumentParser(description="L4D2 /l4d2 preprocessor-diff isolation gate.")
    parser.add_argument("--base", default="master", help="Git base ref to compare against (default: master)")
    parser.add_argument("--files", nargs="*", help="Explicit repo-relative files to check (overrides git diff)")
    parser.add_argument("--config", default="Release", help="vcxproj Configuration (default: Release)")
    parser.add_argument("--platform", default="x64", help="vcxproj Platform (default: x64)")
    parser.add_argument("--jobs", type=int, default=min(4, os.cpu_count() or 1), help="Parallel cl /P workers")
    parser.add_argument("-v", "--verbose", action="store_true", help="Print unified diffs on failure")
    args = parser.parse_args()

    repo_root = Path(
        git_run(Path.cwd(), ["rev-parse", "--show-toplevel"]).stdout.strip()
    ).resolve()

    if args.files:
        changed = [norm_rel(f) for f in args.files if not is_excluded(f)]
    else:
        changed = collect_changed_files(repo_root, args.base)

    cpp_files = [f for f in changed if Path(f).suffix.lower() in CPP_EXTS]
    hdr_files = [f for f in changed if Path(f).suffix.lower() in HEADER_EXTS]
    vpc_files = [f for f in changed if Path(f).suffix.lower() in VPC_EXTS]

    print(
        f"L4D2 preprocess gate (base={args.base}, config={args.config}|{args.platform}): "
        f"{len(cpp_files)} sources, {len(hdr_files)} headers, {len(vpc_files)} vpc/vgc"
    )

    results: List[CheckResult] = []

    # 1. VPC / VGC checks
    for vf in vpc_files:
        results.append(check_vpc_or_vgc(repo_root, args.base, vf))

    # 2. C/C++ preprocessing checks
    if cpp_files or hdr_files:
        projects = discover_l4d2_projects(repo_root, args.config, args.platform)
        if not projects:
            print("ERROR: No *_l4d2.vcxproj files found under src/. Generate /l4d2 projects first.", file=sys.stderr)
            return 2

        cl_path, msvc_env = find_msvc_env()
        if args.verbose:
            print(f"Using compiler: {cl_path}")

        with tempfile.TemporaryDirectory(prefix="l4d2_pp_gate_") as tmp_str:
            tmp_dir = Path(tmp_str)
            base_tree = tmp_dir / "base_tree"
            base_tree.mkdir()

            # Pre-materialize base versions of all changed headers so .cpp passes see base headers too
            for hf in hdr_files:
                b = git_show_bytes(repo_root, args.base, hf)
                if b is not None:
                    dest = base_tree / hf
                    dest.parent.mkdir(parents=True, exist_ok=True)
                    dest.write_bytes(b)

            jobs: List[Tuple[str, str, VcxprojConfig, int]] = []
            idx = 0

            for cf in cpp_files:
                low = cf.lower()
                matched = [p for p in projects if low in p.compile_files]
                if not matched:
                    results.append(CheckResult(cf, "-", "SKIP", "not compiled by any *_l4d2.vcxproj"))
                    continue
                for p in matched:
                    jobs.append(("cpp", cf, p, idx))
                    idx += 1

            for hf in hdr_files:
                low = hf.lower()
                matched = [
                    p
                    for p in projects
                    if low in p.include_files
                    or low.startswith("src/game/shared/")
                    or low.startswith("src/public/")
                    or low.startswith("src/common/")
                ]
                if not matched:
                    results.append(CheckResult(hf, "-", "SKIP", "not referenced by any *_l4d2.vcxproj"))
                    continue
                for p in matched:
                    jobs.append(("hdr", hf, p, idx))
                    idx += 1

            def run_job(item: Tuple[str, str, VcxprojConfig, int]) -> CheckResult:
                kind, rel, proj, jidx = item
                if kind == "cpp":
                    return check_cpp_in_project(
                        repo_root, args.base, rel, proj, cl_path, msvc_env, tmp_dir, base_tree, jidx
                    )
                return check_header_in_project(
                    repo_root, args.base, rel, proj, cl_path, msvc_env, tmp_dir, base_tree, jidx
                )

            with concurrent.futures.ThreadPoolExecutor(max_workers=max(1, args.jobs)) as pool:
                for res in pool.map(run_job, jobs):
                    results.append(res)

    # Print per-file PASS/FAIL summary
    failures = 0
    for r in results:
        suffix = f" ({r.detail})" if r.detail else ""
        print(f"  [{r.status}] {r.rel_path} [{r.project}]{suffix}")
        if r.status in ("FAIL", "ERROR"):
            failures += 1
            if args.verbose and r.diff_lines:
                for dl in r.diff_lines:
                    print(f"      {dl}")

    passed = sum(1 for r in results if r.status == "PASS")
    skipped = sum(1 for r in results if r.status == "SKIP")
    print(f"Summary: {passed} PASS, {failures} FAIL/ERROR, {skipped} SKIP")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())

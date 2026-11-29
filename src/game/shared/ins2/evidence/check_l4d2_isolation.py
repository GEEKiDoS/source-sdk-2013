"""Quick pre-gate guard check: scans git diff of modified non-ins2/ .cpp files
under src/game/ to flag any unguarded additions outside #if defined( INSURGENCY2 ).
(Full §6 M8 gate runs `cl /P` preprocessor diff against HEAD.)
"""
import subprocess
import sys
from pathlib import Path

def main():
    out = subprocess.check_output(["git", "diff", "--name-only", "src/game/"], text=True).splitlines()
    cpp_files = [f for f in out if f.endswith(".cpp") and "/ins2/" not in f.replace("\\", "/")]
    print(f"Checking {len(cpp_files)} modified non-ins2/ .cpp files under src/game/:")
    failed = []
    for f in cpp_files:
        diff = subprocess.check_output(["git", "diff", "-U0", f], text=True)
        hunks = []
        in_ins2 = False
        unguarded = []
        for ln in diff.splitlines():
            if ln.startswith("@@"):
                in_ins2 = False
            elif ln.startswith("+") and not ln.startswith("+++"):
                text = ln[1:].strip()
                if text.startswith("#if") and "INSURGENCY2" in text:
                    in_ins2 = True
                elif text.startswith("#endif"):
                    in_ins2 = False
                elif text.startswith("#else"):
                    pass
                elif not in_ins2 and text != "":
                    unguarded.append(text)
        status = "PASS" if not unguarded else f"FAIL ({len(unguarded)} unguarded lines)"
        print(f"  {f}: {status}")
        if unguarded:
            failed.append((f, unguarded[:5]))
    if failed:
        print("\nFAILED files:")
        for f, lines in failed:
            print(f"  {f}: {lines}")
        sys.exit(1)
    print("\nALL_ISOLATION_CHECKS_PASSED")

if __name__ == "__main__":
    main()

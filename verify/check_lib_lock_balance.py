#!/usr/bin/env python3
"""b256 lib_lock balance gate (top-level function blocks, no silent skips).
For each static function that contains StfsWinEaCall:
  * print acquire/release counts (StfsWinLibCallEnter / ExAcquire...(&...lib_lock)
    vs ExReleaseResourceLite(&...lib_lock)) for the whole block;
  * FAIL if it acquires lib_lock but has zero releases (b253p clone/EOF);
  * FAIL on two consecutive lib_lock releases in one block (b254p EOF double release).
Every EA function is printed (checked or skipped); supports --file for b253p/b254p checks.
"""
import re, sys, argparse
from pathlib import Path

def main():
    ap = argparse.ArgumentParser(); ap.add_argument("--file"); a = ap.parse_args()
    path = Path(a.file) if a.file else (Path(__file__).resolve().parent.parent / "windows-driver" / "stfs_win.c")
    lines = path.read_text(encoding="utf-8", errors="replace").splitlines()
    starts = []
    for i, l in enumerate(lines):
        if re.match(r"^static\s", l) and "(" in l:
            j = i
            while j < min(i + 12, len(lines)) and ";" not in lines[j]:
                if "{" in lines[j]: break
                j += 1
            if j < len(lines) and ";" in lines[j] and "{" not in lines[j]:
                continue
            starts.append(i)
    bad = []; seen = []
    ea_lines = [i for i, l in enumerate(lines) if "StfsWinEaCall" in l and "static stfs_status_t StfsWinEaCall" not in l]
    for st in starts:
        en = len(lines) - 1
        for k in range(st + 1, len(lines)):
            if lines[k].startswith("}"):
                en = k; break
        body = lines[st:en+1]
        txt = "\n".join(body)
        if "StfsWinEaCall" not in txt: continue
        name = re.search(r"\b([A-Za-z_]\w*)\s*\(", lines[st]).group(1)
        acq = len(re.findall(r"StfsWinLibCallEnter\s*\(|ExAcquireResourceExclusiveLite\s*\(\s*&[^\)]*lib_lock", txt))
        rel = len(re.findall(r"ExReleaseResourceLite\s*\(\s*&[^\)]*lib_lock", txt))
        seen.append((name, acq, rel))
        if acq > 0 and rel == 0:
            bad.append((name, "acquire=%d release=0" % acq))
        # consecutive release lines in the same block
        prev = False
        for l in body:
            is_rel = bool(re.search(r"ExReleaseResourceLite\s*\(\s*&[^\)]*lib_lock", l))
            if is_rel and prev:
                bad.append((name, "consecutive lib_lock releases (double release)")); break
            prev = is_rel and l.strip() != ""
    # per EA call site: double release within 10 lines, and missing release when
    # an acquire is adjacent (catches b253p clone/EOF and b254p EOF double release).
    for ln in ea_lines:
        w = "\n".join(lines[ln:min(len(lines), ln + 11)])
        pre = "\n".join(lines[max(0, ln - 32):ln])
        rel = len(re.findall(r"ExReleaseResourceLite\s*\(\s*&[^\)]*lib_lock", w))
        acq = len(re.findall(r"StfsWinLibCallEnter\s*\(|ExAcquireResourceExclusiveLite\s*\(\s*&[^\)]*lib_lock", pre))
        tag = "" if (rel == 1 or (acq == 0 and rel == 0)) else (" FAIL")
        print("  SITE line=%d acq_prev32=%d rel_next10=%d%s" % (ln + 1, acq, rel, tag))
        if rel >= 2 or (acq > 0 and rel == 0):
            bad.append(("line %d" % (ln + 1), "releases=%d (acquire_prev10=%d)" % (rel, acq)))
    print("lib-lock-balance: ea_funcs=%d" % len(seen))
    for n, a, r in seen:
        print("  CHECK %s acquire=%d release=%d%s" % (n, a, r, "" if a == 0 or r > 0 else " FAIL"))
    for n, why in bad:
        print("  FAIL %s: %s" % (n, why))
    sys.exit(1 if bad else 0)
if __name__ == "__main__":
    main()

#!/usr/bin/env python3
"""Hot-path kernel stack frame guard (GUI4 0x7F double-fault regression).

The 2026-12-21 GUI4 crash was a 24 KiB kernel-stack exhaustion in the write ->
transaction-commit synchronous storage chain.  Moving file_overwrite_fast_impl's
large locals (subjects/iores/fhbuf/bhdr) and file_data_relayout_impl's
(subjects/fhbuf) into their work arenas cut 992 B off the active chain.

The 2026-12-21 deltest 0x7F (unpreallocated FileStream.Create append) was the
same 24 KiB stack wall on the append path: file_append_fast_impl was 1640 B
(vs overwrite 536 B) and the relayout->append_fast->txn_commit->ledger chain
overflowed at 14 MiB.  Its heads/acc/fhbuf/bhdr/vbh/res/bres now live in the
work arena; frame is 552 B.  Budget added below.

This gate reads the built .sys (public/private symbols from the sibling PDB via
dumpbin /disasm) and fails if either hot function's frame grows back past its
post-fix budget.  It is deliberately per-function: the generic 2048 B gate in
drvbuild.py is too loose for a path whose caller chain is already near 24 KiB.
"""
import glob
import os
import re
import shutil
import subprocess
import sys

BUDGET = {
    "file_overwrite_fast_impl": 640,
    "file_append_fast_impl": 640,
    "file_data_relayout_impl": 1100,
    # 2026-12-21 第三个 7F（del /f /q 64MB 文件）：cleanup -> dir_remove_entry 5216 B
    # （childbuf[4096] + acc[8]）-> txn_commit_inner 4864 B -> ledger -> lower drivers。
    # childbuf/acc 已移入工作区；dir_remove_entry wrapper 280 B + impl 792 B。
    "dir_remove_entry": 320,
    "dir_remove_entry_impl": 900,
    "stfs_meta_dir_remove_subject": 420,
}


def find_dumpbin():
    exe = shutil.which("dumpbin")
    if exe:
        return exe
    roots = [
        r"C:\Program Files (x86)\Microsoft Visual Studio",
        r"C:\Program Files\Microsoft Visual Studio",
    ]
    pats = []
    for root in roots:
        pats.append(os.path.join(root, "*", "*", "VC", "Tools", "MSVC", "*", "bin", "Hostx64", "x64", "dumpbin.exe"))
    for pat in pats:
        hits = glob.glob(pat)
        if hits:
            return sorted(hits)[-1]
    return None


def parse_prologues(text, targets):
    lines = text.splitlines()
    starts = {}
    for i, line in enumerate(lines):
        m = re.match(r"^([A-Za-z_?$@][\w?$@.\-]*):\s*$", line)
        if not m or m.group(1) not in targets or m.group(1) in starts:
            continue
        for j in range(i + 1, min(i + 6, len(lines))):
            m2 = re.match(r"^\s*([0-9A-Fa-f]{16}):", lines[j])
            if m2:
                starts[m.group(1)] = j
                break
    out = {}
    for name, idx in starts.items():
        frame = 0
        for line in lines[idx:idx + 16]:
            m = re.match(r"^\s*[0-9A-Fa-f]{16}:\s+[0-9A-Fa-f ]*?\s{2,}(\w+)\s+(.*)$", line)
            if not m:
                continue
            op, args = m.group(1), m.group(2).strip()
            if op == "push":
                frame += 8
            elif op == "sub" and args.startswith("rsp,"):
                imm = args.split(",", 1)[1].strip().lower()
                try:
                    if imm.endswith("h"):
                        frame += int(imm[:-1], 16)
                    else:
                        frame += int(imm, 0)
                except ValueError:
                    pass
                break
            elif op in ("call", "jmp", "ret"):
                break
        out[name] = frame
    return out


def main():
    sys_path = sys.argv[1] if len(sys.argv) > 1 else r"F:\Workspace\.tools\drv-out\bigfile-attr-diag.sys"
    dumpbin = find_dumpbin()
    if dumpbin is None:
        print("SKIP: dumpbin.exe not found (cannot measure stack frames)")
        return 0
    proc = subprocess.run([dumpbin, "/nologo", "/disasm", sys_path], capture_output=True, text=True, errors="ignore")
    if proc.returncode != 0:
        print("FAIL: dumpbin /disasm failed rc=%d" % proc.returncode)
        return 2
    frames = parse_prologues(proc.stdout, set(BUDGET))
    ok = True
    for name, budget in BUDGET.items():
        got = frames.get(name)
        if got is None:
            print("FAIL: %s not found in %s" % (name, os.path.basename(sys_path)))
            ok = False
        elif got > budget:
            print("FAIL: %s frame %d B > budget %d B" % (name, got, budget))
            ok = False
        else:
            print("OK  %s frame %d B <= %d B" % (name, got, budget))
    print("HOT-STACK: %s" % ("PASS" if ok else "FAIL"))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())

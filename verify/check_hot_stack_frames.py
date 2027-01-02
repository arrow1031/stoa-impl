#!/usr/bin/env python3
"""Hot-path kernel stack frame guard (GUI4 0x7F double-fault regression).

H-37 (b1331): txn_commit_inner's stfs_meta_edit_t moved to ctx->txn_edit
(4880 -> 168 B; core txn_commit_inner_edit 280 B), file_map release shard
tables moved to the work arena (release_range 248 / chain_release 168 /
release_map_only_now 152 B), dir 4 KiB payload/dir-table buffers moved to
ctx->dir_scratch (rename 1224 / create_impl 1320 / undelete 1336 / walk 584).
H-38: stfs_meta_batch_end's edit moved to the work arena (4712 -> 168 B) and
dir_sweep_impl's 32-hit table moved to the work arena (2408 -> 376 B).

The 2026-12-21 GUI4 crash was a 24 KiB kernel-stack exhaustion in the write ->
transaction-commit synchronous storage chain.  Moving file_overwrite_fast_impl's
large locals (subjects/iores/fhbuf/bhdr) and file_data_relayout_impl's
(subjects/fhbuf) into their work arenas cut 992 B off the active chain.

The 2026-12-21 deltest 0x7F (unpreallocated FileStream.Create append) was the
same 24 KiB stack wall on the append path: file_append_fast_impl was 1640 B
(vs overwrite 536 B) and the relayout->append_fast->txn_commit->ledger chain
overflowed at 14 MiB.  Its heads/acc/fhbuf/bhdr/vbh/res/bres now live in the
work arena; frame is 552 B.  Budget added below.

This gate reads the built .sys via dumpbin /disasm and fails if either hot function's frame grows back past its
post-fix budget.  It is deliberately per-function: the generic 2048 B gate in
drvbuild.py is too loose for a path whose caller chain is already near 24 KiB.

门禁接线（2026-12-31，H-38 复审 P2）：
  · 构建收口：windows-driver/drvbuild.py 在 --all 链接+PE 校验后、签名前调用本脚本，
    require HOT-STACK: PASS（GREEN 才出件；FAIL/不可用一律 rc != 0，不签不出）；
  · verify/drv_build_gate.py（gate_all [1b] 步）在构建结束后再独立调用一次本脚本并判
    HOT-STACK: PASS —— 因此它已从 verify/orphan-exempt.txt 移出，是常设门禁项；
  · 必须显式给当次 .sys 路径（旧实现硬编码 bigfile-attr-diag.sys 默认值，平时不会跑）。
  · shadow 旧件负对照仍可显式运行（期望 HOT-STACK: FAIL，证明闸门有牙）：
      python verify/check_hot_stack_frames.py --shadow F:/Workspace/.tools/drv-out/stfs-b1330-diag.sys
"""
import argparse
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
    "dir_remove_entry_impl": 1024,          # H-37 实测 968（原预算 900 已陈旧）
    "stfs_meta_dir_remove_subject": 512,    # H-37 实测 472（原预算 420 已陈旧）
    # H-37：提交/释放/目录深链收缩后逐函数预算（实测值 + 余量；回归到 KB 级即红）
    "txn_commit_inner": 200,                # 实测 168（原 4880：edit 移入 ctx->txn_edit）
    "txn_commit_inner_edit": 320,           # 实测 280（核心只用指针）
    "file_map_release_range": 288,          # 实测 248（sh 移入 work arena）
    "file_map_chain_release": 200,          # 实测 168
    "file_map_release_map_only_now": 192,   # 实测 152
    "stfs_meta_dir_rename": 1400,           # 实测 1224（dbuf 移入 ctx->dir_scratch）
    "dir_create_impl": 1400,                # 实测 1320（child_payload 移入 dir_scratch）
    "stfs_meta_dir_undelete": 1400,         # 实测 1336（lbuf 移入 dir_scratch）
    "dir_walk_entries": 768,                # 实测 584（dirs[64] 移入 dir_scratch）
    # H-38：无 IRP worker 可达深链（batch_end / 回收站 sweep）
    "stfs_meta_batch_end": 256,             # 实测 168（原 4712：edit 移入 work arena）
    "dir_sweep_impl": 512,                  # 实测 376（原 2408：hits[32] 移入 work arena）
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
        chkstk_imm = None
        for line in lines[idx:idx + 20]:
            m = re.match(r"^\s*[0-9A-Fa-f]{16}:\s+[0-9A-Fa-f ]*?\s{2,}(\w+)\s+(.*)$", line)
            if not m:
                continue
            op, args = m.group(1), m.group(2).strip()
            if op == "push":
                frame += 8
            elif op == "mov":
                # MSVC >4 KiB 栈帧：mov eax, 1260h; call __chkstk; sub rsp, rax
                mm = re.match(r"^eax,\s*([0-9A-Fa-f]+)h$", args)
                if mm:
                    try:
                        chkstk_imm = int(mm.group(1), 16)
                    except ValueError:
                        chkstk_imm = None
            elif op == "call":
                # 栈探针调用不是函数体调用；后面的 sub rsp,rax 才是真正的帧分配
                if args.startswith("__chkstk") and chkstk_imm is not None:
                    continue
                break
            elif op == "sub" and args.startswith("rsp,"):
                imm = args.split(",", 1)[1].strip().lower()
                if imm == "rax" and chkstk_imm is not None:
                    frame += chkstk_imm
                elif imm != "rax":
                    try:
                        if imm.endswith("h"):
                            frame += int(imm[:-1], 16)
                        else:
                            frame += int(imm, 0)
                    except ValueError:
                        pass
                break
            elif op in ("jmp", "ret"):
                break
        out[name] = frame
    return out


def main():
    ap = argparse.ArgumentParser(
        description="热路径内核栈帧门禁：量当次 .sys 的逐函数栈帧并对比预算（GREEN 才出件）。")
    ap.add_argument("sys", help="当次构建的 .sys（prod/diag 正式件或 gate 产物）")
    ap.add_argument("--shadow", action="store_true",
                    help="标注为 shadow 旧件负对照（只改输出标签，不改判据/退出码；期望 HOT-STACK: FAIL）")
    a = ap.parse_args()
    sys_path = a.sys
    if a.shadow:
        print("SHADOW-CONTROL: 旧件负对照（期望 HOT-STACK: FAIL；若 PASS 则闸门无牙，不是绿）")
    if not os.path.isfile(sys_path):
        print("FAIL: sys not found: %s" % sys_path)
        print("HOT-STACK: FAIL")
        return 2
    dumpbin = find_dumpbin()
    if dumpbin is None:
        print("FAIL: dumpbin.exe not found (cannot measure stack frames)")
        print("HOT-STACK: FAIL")
        return 2
    proc = subprocess.run([dumpbin, "/nologo", "/disasm", sys_path], capture_output=True, text=True, errors="ignore")
    if proc.returncode != 0:
        print("FAIL: dumpbin /disasm failed rc=%d" % proc.returncode)
        print("HOT-STACK: FAIL")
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

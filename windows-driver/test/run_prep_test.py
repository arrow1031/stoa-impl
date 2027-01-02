#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""run_prep_test.py —— H-45/H-261 两段式写 fallback + drain 优雅化/no-drain 选路的 mock 回归。

判据来源：windows-driver/stfs_win.c 的 StfsWinPrepDrainLocked / StfsWinPrepWriteLocked /
StfsWinMetaSessionJoinExLocked（gen_slice.py prep 抽取）。判据：
  a) 卷 live 未取消：drain/grace 超时/head 超时 → abort token + 移除 ticket + 仍持 lib_lock，
     return FALSE 回退旧同步写（不把 ERROR_BUSY 抛给用户）；
  b) cancel / !VolLive → 仍返回 STFS_ERR_BUSY/TIMEOUT，不写盘；
  c) commit BUSY fallback 期间 stream lock 仍持有（drop 在旧写之后）；
  d) H-261：drain 先 graceful（draining 拒新 prep，已 active 自然 commit），grace=min(2s,cg_ms+1000ms)
     到点才置 prep_abort_now 唤醒 fallback；10s 上界保留；
  e) 良性元数据走 MetaSessionJoinNoDrain（有 active prep 也不 drain），破坏性路径仍 drain。

接口约定：exit 0=PASS；最后一行 SUMMARY slice_prep verdict=... checks=<n> failed=<m> selftest=<p>/<t>。
"""
import argparse
import json
import os
import pathlib
import shutil
import subprocess
import sys

_root = pathlib.Path(__file__).resolve()
while not (_root / "verify" / "_tmpdir.py").exists() and _root.parent != _root:
    _root = _root.parent
sys.path.insert(0, str(_root / "verify"))
import _tmpdir  # noqa: E402

HERE = pathlib.Path(__file__).resolve().parent
DRV = HERE.parent / "stfs_win.c"
REPO = HERE.parent.parent
VERIFY = REPO / "verify"
INC_NAME = "slice_prep.inc"
SRC_NAME = "slice_prep_test.c"

MUTANTS = [
    ("m1_no_fallback", "grace 超时：return FALSE（回退旧写）",
     ("        if (Irp != NULL && Irp->Cancel == FALSE && StfsWinVolLive(d) != FALSE) {\n            return FALSE;\n        }",
      "        if (0) {\n            return FALSE;\n        }")),
    ("m2_drop_before_fallback", "commit BUSY：旧写期间 stream lock 仍持有，之后才 drop",
     ("        rc = StfsWinEaCall((uint32_t)STFS_OP_FILE_WRITE,\n                           &(stfs_ea_o2_fwrite_args_t){ .struct_size = (uint32_t)sizeof(stfs_ea_o2_fwrite_args_t), wo, wr });\n        StfsWinWriteDropStreamLock(Irp);",
      "        StfsWinWriteDropStreamLock(Irp);\n        rc = StfsWinEaCall((uint32_t)STFS_OP_FILE_WRITE,\n                           &(stfs_ea_o2_fwrite_args_t){ .struct_size = (uint32_t)sizeof(stfs_ea_o2_fwrite_args_t), wo, wr });")),
    ("m3_cancel_also_fallback", "cancel：返回 TRUE + STFS_ERR_BUSY",
     ("        if (Irp != NULL && Irp->Cancel == FALSE && StfsWinVolLive(d) != FALSE) {",
      "        if (1) {")),
    ("m4_drain_never_sets_abort", "drain grace：超 grace 后置 prep_abort_now=1 唤醒等待者",
     ("            d->prep_abort_now = 1;", "            d->prep_abort_now = 0;")),
    ("m5_nodrain_actually_drains", "no-drain：active/draining 时不调用 DrainLocked",
     ("    StfsWinMetaSessionJoinExLocked(d, FALSE);", "    StfsWinMetaSessionJoinExLocked(d, TRUE);")),
    ("m6_graceful_head_aborts_on_draining", "graceful：draining 下正常完成 commit（TRUE+OK）",
     ("            KeClearEvent(&d->prep_evt);\n            if (d->prep_abort_now != 0 || !StfsWinVolLive(d) || Irp->Cancel != FALSE) {",
      "            KeClearEvent(&d->prep_evt);\n            if (d->prep_draining != 0 || !StfsWinVolLive(d) || Irp->Cancel != FALSE) {")),
    # H-262：把 clear-before-check 变异回旧顺序（check→clear→wait），丢唤醒用例必须红。
    ("m7_head_lost_wakeup", "H-262 clear-before-check：未进入 100ms wait、无 abort",
     ("            KeClearEvent(&d->prep_evt);\n"
      "            if (d->prep_abort_now != 0 || !StfsWinVolLive(d) || Irp->Cancel != FALSE) {\n"
      "                draining_abort = TRUE;\n"
      "                break;\n"
      "            }\n"
      "            if (d->prep_head_ticket == ticket) {\n"
      "                (void)StfsWinLibLockAcquire(d, TRUE);\n"
      "                lock_held = TRUE;\n"
      "                if (d->prep_abort_now != 0 || !StfsWinVolLive(d) || Irp->Cancel != FALSE) {\n"
      "                    draining_abort = TRUE;\n"
      "                    break;\n"
      "                }\n"
      "                if (d->prep_head_ticket == ticket) { head_ok = TRUE; break; }\n"
      "                ExReleaseResourceLite(&d->lib_lock);\n"
      "                lock_held = FALSE;\n"
      "            } else if (logged_wait == FALSE) {\n"
      "                logged_wait = TRUE;\n"
      "                StfsWinDiag(L\"PrepHeadWaitN\", (ULONG)InterlockedIncrement(&g_prep_head_wait_n));\n"
      "            }\n"
      "            wn = KeQueryPerformanceCounter(NULL);\n"
      "            if (wfq.QuadPart > 0 && wn.QuadPart >= wq0.QuadPart) {\n"
      "                waited = ((wn.QuadPart - wq0.QuadPart) * 1000ll) / wfq.QuadPart;\n"
      "            }\n"
      "            if (waited >= limit_ms) { timed_out = TRUE; break; }\n"
      "            {\n"
      "                LARGE_INTEGER to;",
      "            if (d->prep_abort_now != 0 || !StfsWinVolLive(d) || Irp->Cancel != FALSE) {\n"
      "                draining_abort = TRUE;\n"
      "                break;\n"
      "            }\n"
      "            if (d->prep_head_ticket == ticket) {\n"
      "                (void)StfsWinLibLockAcquire(d, TRUE);\n"
      "                lock_held = TRUE;\n"
      "                if (d->prep_abort_now != 0 || !StfsWinVolLive(d) || Irp->Cancel != FALSE) {\n"
      "                    draining_abort = TRUE;\n"
      "                    break;\n"
      "                }\n"
      "                if (d->prep_head_ticket == ticket) { head_ok = TRUE; break; }\n"
      "                ExReleaseResourceLite(&d->lib_lock);\n"
      "                lock_held = FALSE;\n"
      "            } else if (logged_wait == FALSE) {\n"
      "                logged_wait = TRUE;\n"
      "                StfsWinDiag(L\"PrepHeadWaitN\", (ULONG)InterlockedIncrement(&g_prep_head_wait_n));\n"
      "            }\n"
      "            wn = KeQueryPerformanceCounter(NULL);\n"
      "            if (wfq.QuadPart > 0 && wn.QuadPart >= wq0.QuadPart) {\n"
      "                waited = ((wn.QuadPart - wq0.QuadPart) * 1000ll) / wfq.QuadPart;\n"
      "            }\n"
      "            if (waited >= limit_ms) { timed_out = TRUE; break; }\n"
      "            KeClearEvent(&d->prep_evt);\n"
      "            {\n"
      "                LARGE_INTEGER to;")),
    # H-266：小写门限/pending 预检去掉后，对应判据必须红（小写走 prep 分配 token；pending 下也浪费 token+begin）。
    ("m8_small_not_gated", "H-266 small：want<PrepMinBytes 直接回退旧写（return FALSE）",
     ("    if (want < (ULONG)d->prep_min_bytes) {\n",
      "    if (0) {\n")),
    ("m9_pending_not_prechecked", "H-266 pending：未分配 token、未 begin、FallbackN=1",
     ("    if (d->ktbl.commit_group_pending != NULL && d->ktbl.commit_group_pending(d->vol) != 0u) {\n",
      "    if (0) {\n")),
]

#: H-261 调用点审计（静态）：良性 no-drain 调用点旁不得紧跟破坏性操作；破坏性操作前必须是 draining 版。
FORBIDDEN_NEAR_NO_DRAIN = ("STFS_OP_FILE_TRUNCATE", "STFS_OP_DIR_RENAME", "STFS_OP_DIR_REMOVE", "dir_remove_subject")


def check_call_sites() -> list:
    lines = DRV.read_text(encoding="utf-8").splitlines()
    bad = []
    nd = 0
    for i, line in enumerate(lines):
        if "StfsWinMetaSessionJoinNoDrainLocked(d);" not in line or "static void" in line:
            continue
        nd += 1
        win = "\n".join(lines[i:i + 2])
        for tok in FORBIDDEN_NEAR_NO_DRAIN:
            if tok in win:
                bad.append("第 %d 行 NoDrain 调用旁紧跟破坏性操作 %s" % (i + 1, tok))
    # 破坏性操作：同行或前 4 行应出现 draining 版 Join（不得用 NoDrain 冒充）
    destructive = ("&(stfs_ea_o2_truncate_args_t)", "&(stfs_ea_o2_rename_args_t)",
                   "&(stfs_ea_o2_dremove_args_t)", "d->api->dir_remove_subject(")
    seen = 0
    for i, line in enumerate(lines):
        if not any(tok in line for tok in destructive):
            continue
        prev = "\n".join(lines[max(0, i - 4):i])
        if "StfsWinMetaSessionJoin" in prev:
            seen += 1
            if "StfsWinMetaSessionJoinNoDrainLocked(d);" in prev:
                bad.append("第 %d 行破坏性操作前出现 NoDrain 调用" % (i + 1))
    if nd < 4:
        bad.append("no-drain 调用点过少（%d < 4）" % nd)
    if seen < 6:
        bad.append("破坏性调用点覆盖过少（%d < 6）" % seen)
    return bad


def find_zig(explicit):
    cand = []
    if explicit:
        cand.append(explicit)
    for env in ("STFS_ZIG", "ZIG"):
        v = os.environ.get(env)
        if v:
            cand.append(v)
    for c in cand:
        if c and pathlib.Path(c).is_file():
            return c
    try:
        sys.path.insert(0, str(VERIFY))
        import stfs_pkg  # type: ignore
        z = stfs_pkg.find_zig(REPO)
        if z:
            return z
    except Exception:
        pass
    return shutil.which("zig")


def gen(out: pathlib.Path) -> str:
    rc = subprocess.run([sys.executable, str(HERE / "gen_slice.py"), "prep", str(out)]).returncode
    if rc != 0:
        raise SystemExit(2)
    return out.read_text(encoding="utf-8")


def apply_mutation(text: str, old: str, new: str) -> str:
    n = text.count(old)
    if n != 1:
        raise ValueError("变异锚点出现 %d 次（必须恰好 1 次）：%r" % (n, old[:70]))
    return text.replace(old, new)


def build(zig: str, out_dir: pathlib.Path, inc_name: str) -> pathlib.Path:
    exe = out_dir / ("slice_prep_" + inc_name.replace(".", "_") + (".exe" if os.name == "nt" else ""))
    cmd = [zig, "cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function",
           "-I", str(out_dir), "-I", str(HERE), "-I", str(VERIFY), "-I", str(REPO / "fs-api-design"),
           "-DSLICE_INC_FILE=\"%s\"" % inc_name,
           str(HERE / SRC_NAME), "-o", str(exe)]
    print("  $ " + " ".join(cmd))
    if subprocess.run(cmd).returncode != 0:
        return pathlib.Path()
    return exe


def run_exe(exe: pathlib.Path):
    p = subprocess.run([str(exe)], capture_output=True, text=True)
    return p.returncode, (p.stdout or "") + (p.stderr or "")


def parse_summary(out: str) -> dict:
    for line in reversed(out.strip().splitlines()):
        if line.startswith("RESULT: "):
            parts = line.split()
            d = {}
            for p in parts[1:]:
                if "=" in p:
                    k, v = p.split("=", 1)
                    d[k] = v
            d["verdict"] = parts[1] if len(parts) > 1 else "UNKNOWN"
            return d
    return {}


def main() -> int:
    ap = argparse.ArgumentParser(description="H-45 两段式写 fallback 的 mock 回归")
    ap.add_argument("--zig", default=None, help="zig 可执行文件（默认按 STFS_ZIG/ZIG/stfs_pkg/PATH）")
    ap.add_argument("--out-dir", default=None, help="产物目录（默认系统临时目录，不入仓库）")
    ap.add_argument("--keep", action="store_true", help="保留临时产物目录")
    ap.add_argument("--self-test", dest="self_test", action="store_true", default=True)
    ap.add_argument("--no-self-test", dest="self_test", action="store_false")
    ap.add_argument("--json-out", default=None)
    args = ap.parse_args()

    zig = find_zig(args.zig)
    if not zig:
        print("  [FAIL] 找不到 zig")
        print("SUMMARY slice_prep verdict=FAIL checks=0 failed=1 selftest=0/0")
        return 1
    if not DRV.is_file():
        print("  [FAIL] 找不到驱动源：%s" % DRV)
        print("SUMMARY slice_prep verdict=FAIL checks=0 failed=1 selftest=0/0")
        return 1
    site_bad = check_call_sites()
    if site_bad:
        for b in site_bad:
            print("  [FAIL] " + b)
        print("SUMMARY slice_prep verdict=FAIL checks=0 failed=1 selftest=0/0")
        return 1
    print("  [OK]   调用点审计：良性 no-drain 未紧跟破坏性操作；truncate/delete/rename 前仍为 drain 版")

    tmp = pathlib.Path(args.out_dir) if args.out_dir else pathlib.Path(_tmpdir.mk_tmpdir(prefix="stfs-prep-"))
    tmp.mkdir(parents=True, exist_ok=True)
    print("  zig = %s" % zig)
    print("  产物 = %s" % tmp)

    base = gen(tmp / INC_NAME)
    exe = build(zig, tmp, INC_NAME)
    if not exe.name:
        print("  [FAIL] 编译失败（切片与 mock 接口不一致，见上）")
        print("SUMMARY slice_prep verdict=FAIL checks=0 failed=1 selftest=0/0")
        return 1
    rc, out = run_exe(exe)
    print(out.rstrip())
    s = parse_summary(out)
    checks = int(s.get("checks", 0) or 0)
    failed = int(s.get("failed", 0) or 0)
    if rc != 0 or failed != 0 or s.get("verdict") != "PASS":
        print("SUMMARY slice_prep verdict=FAIL checks=%d failed=%d selftest=0/0" % (checks, failed or 1))
        if not args.keep:
            shutil.rmtree(tmp, ignore_errors=True)
        return 1

    st_ok = 0
    st_all = 0
    if args.self_test:
        print("== --self-test：变异生产原文，确认判据有牙 ==")
        for name, expect_label, (old, new) in MUTANTS:
            st_all += 1
            try:
                mut = apply_mutation(base, old, new)
            except ValueError as e:
                print("  [FAIL] 变异 %s 无法施加：%s" % (name, e))
                continue
            inc2 = "slice_mut_%s.inc" % name
            (tmp / inc2).write_text(mut, encoding="utf-8")
            exe2 = build(zig, tmp, inc2)
            if not exe2.name:
                print("  [FAIL] 变异 %s 编译失败（变异本身不合法）" % name)
                continue
            rc2, out2 = run_exe(exe2)
            caught = (rc2 != 0) and ("[FAIL]" in out2) and (expect_label in out2)
            if caught:
                st_ok += 1
                print("  [OK]   变异 %s ⇒ 被判据「%s」抓住" % (name, expect_label))
            else:
                print("  [FAIL] 变异 %s 未被抓住（rc=%d，期望判据「%s」）" % (name, rc2, expect_label))

    verdict = "PASS" if (st_ok == st_all) else "FAIL"
    print("SUMMARY slice_prep verdict=%s checks=%d failed=0 selftest=%d/%d"
          % (verdict, checks, st_ok, st_all))
    if args.json_out:
        pathlib.Path(args.json_out).write_text(json.dumps({
            "suite": "slice_prep",
            "verdict": verdict,
            "checks": checks,
            "failed": 0 if verdict == "PASS" else 1,
            "selftest": "%d/%d" % (st_ok, st_all),
            "rc": 0 if verdict == "PASS" else 1,
        }, ensure_ascii=False), encoding="utf-8")
    if not args.keep:
        shutil.rmtree(tmp, ignore_errors=True)
    return 0 if verdict == "PASS" else 1


if __name__ == "__main__":
    raise SystemExit(main())

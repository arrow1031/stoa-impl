#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""run_quota_test.py —— 配额 FSCTL 搬运本体的判据（跑生产原文 + 变异自证）。

判据来源：windows-driver/stfs_win.c 里 `@slice:begin quota-core` … `@slice:end quota-core`
之间的**生产代码原文**（gen_slice.py quota 机械抽取），与 slice_quota_test.c 的 mock 一起
编译执行 —— 不做静态正则判定。

为什么这一层要判（任务 task-193 的判据③「拒绝 vs 只记账」在驱动侧的落点）：
  配额的产品路径 = FSCTL → 05 → 40。**语义**全在 40（quota.c：上限表、用量派生、-71 闸门），
  驱动只允许搬运。于是驱动能错的地方只有四类，全部在这条缝上判：
    ① 入参被改写（尤其把 bit0=0 的软限制顺手升级成硬限制 ⇒ 「只记账」变成「会拒」）；
    ② 失败被吞（失败还记账 = 假装设上了）；
    ③ METHOD_BUFFERED 的 in/out 共用缓冲没先拷走（拿被覆盖的输入去调库）；
    ④ 长度/指针不对时没先拒（拿半份结果回填）。

接口约定（供闸门接入，**稳定**）：
  exit code : 0 = PASS ｜ 1 = FAIL（含缺工具链 / 编译失败 / --self-test 变异未被抓住）｜ 2 = 用法错误
  stdout    : 每条判据一行 `  [OK] ...` / `  [FAIL] ...`；**最后一行**固定
              `SUMMARY slice_quota verdict=PASS|FAIL checks=<n> failed=<m> selftest=<p>/<t>`
  --json-out: 写 {"suite":"slice_quota", ...} 供闸门直接读

用法：
  python windows-driver/test/run_quota_test.py               # 回归 + 变异自证（默认都跑）
  python windows-driver/test/run_quota_test.py --no-self-test
  python windows-driver/test/run_quota_test.py --keep        # 保留临时产物
"""
import argparse
import json
import os
import pathlib
import shutil
import subprocess
import sys

# 临时目录统一走 verify/_tmpdir.py（0700 在受限令牌下不可用；见该文件头）
_root = pathlib.Path(__file__).resolve()
while not (_root / "verify" / "_tmpdir.py").exists() and _root.parent != _root:
    _root = _root.parent
sys.path.insert(0, str(_root / "verify"))
import _tmpdir  # noqa: E402

HERE = pathlib.Path(__file__).resolve().parent
DRV = HERE.parent / "stfs_win.c"
REPO = HERE.parent.parent
VERIFY = REPO / "verify"
INC_NAME = "slice_quota.inc"
SRC_NAME = "slice_quota_test.c"

#: 变异自证表：(名字, 期望被抓的判据子串, (生产原文片段, 变异后片段))
#: 每条片段必须**唯一**（apply_mutation 会核唯一性；不唯一 ⇒ 硬红，防静默失效）。
MUTANTS = [
    # 「只记账」那支被删掉/走错：软限制被当成硬限制记账 ⇒ 软限制用例必红。
    ("m1_soft_as_hard", "S2 QuotaSoftN = 1",
     ("        if ((in_q.flags & 1u) != 0u) {", "        if (1) {")),
    # 输出缓冲闸门被拆：半份结构体也会写回调用方 ⇒ 缓冲不足用例必红。
    ("m2_no_out_len_gate", "S5 输出缓冲 79 B",
     ("    if (out_len < (ULONG)sizeof(out_q)) { return STATUS_BUFFER_TOO_SMALL; }",
      "    if (out_len < (ULONG)sizeof(out_q) && 0) { return STATUS_BUFFER_TOO_SMALL; }")),
    # subject 透传断掉（拿输出缓冲里的 subject 去问库 = 0）⇒ 主体保真用例必红。
    ("m3_subject_not_forwarded", "S4 库收到的 subject",
     ("    rc = get_fn(vol, &in_q.subject, &out_q);",
      "    rc = get_fn(vol, &out_q.subject, &out_q);")),
]


def find_zig(explicit):
    """按约定顺序找 zig；找不到返回 None（调用方硬红）。"""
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
    rc = subprocess.run([sys.executable, str(HERE / "gen_slice.py"), "quota", str(out)]).returncode
    if rc != 0:
        raise SystemExit(2)
    return out.read_text(encoding="utf-8")


def apply_mutation(text: str, old: str, new: str) -> str:
    n = text.count(old)
    if n != 1:
        raise ValueError("变异锚点出现 %d 次（必须恰好 1 次）：%r" % (n, old[:70]))
    return text.replace(old, new)


def build(zig: str, out_dir: pathlib.Path, inc_name: str) -> pathlib.Path:
    exe = out_dir / ("slice_quota_" + inc_name.replace(".", "_") + (".exe" if os.name == "nt" else ""))
    cmd = [zig, "cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function",
           "-I", str(out_dir), "-I", str(HERE), "-I", str(VERIFY),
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
    ap = argparse.ArgumentParser(description="配额 FSCTL 搬运本体的 mock 回归")
    ap.add_argument("--zig", default=None, help="zig 可执行文件（默认按 STFS_ZIG/ZIG/stfs_pkg/PATH）")
    ap.add_argument("--out-dir", default=None, help="产物目录（默认为系统临时目录，不入仓库）")
    ap.add_argument("--keep", action="store_true", help="保留临时产物目录")
    ap.add_argument("--self-test", dest="self_test", action="store_true", default=True,
                    help="变异自证（默认开启）")
    ap.add_argument("--no-self-test", dest="self_test", action="store_false")
    ap.add_argument("--json-out", default=None, help="把结论写成 JSON 供闸门读取")
    args = ap.parse_args()

    zig = find_zig(args.zig)
    if not zig:
        print("  [FAIL] 找不到 zig：--zig / $STFS_ZIG / $ZIG / verify/stfs_pkg.find_zig / PATH 全部未命中")
        print("SUMMARY slice_quota verdict=FAIL checks=0 failed=1 selftest=0/0")
        return 1
    if not DRV.is_file():
        print("  [FAIL] 找不到驱动源：%s" % DRV)
        print("SUMMARY slice_quota verdict=FAIL checks=0 failed=1 selftest=0/0")
        return 1

    tmp = pathlib.Path(args.out_dir) if args.out_dir else pathlib.Path(_tmpdir.mk_tmpdir(prefix="stfs-quota-"))
    tmp.mkdir(parents=True, exist_ok=True)
    print("  zig = %s" % zig)
    print("  产物 = %s" % tmp)

    base = gen(tmp / INC_NAME)
    exe = build(zig, tmp, INC_NAME)
    if not exe.name:
        print("  [FAIL] 编译失败（切片与 mock 接口不一致，见上）")
        print("SUMMARY slice_quota verdict=FAIL checks=0 failed=1 selftest=0/0")
        return 1
    rc, out = run_exe(exe)
    print(out.rstrip())
    s = parse_summary(out)
    checks = int(s.get("checks", 0) or 0)
    failed = int(s.get("failed", 0) or 0)
    if rc != 0 or failed != 0 or s.get("verdict") != "PASS":
        print("SUMMARY slice_quota verdict=FAIL checks=%d failed=%d selftest=0/0" % (checks, failed or 1))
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
    print("SUMMARY slice_quota verdict=%s checks=%d failed=0 selftest=%d/%d"
          % (verdict, checks, st_ok, st_all))
    if args.json_out:
        pathlib.Path(args.json_out).write_text(json.dumps({
            "suite": "slice_quota",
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

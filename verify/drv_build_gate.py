#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""drv_build_gate.py -- 「驱动镜像至少能编过」的**常规验证面**判据（2026-12-16，task-195）。

## 为什么这条非有不可

`windows-driver/drvbuild.py` 有两条口径：
  · `--shared`：只编 6 个库包（20/30/40/50/70/80）→ 各出一个 `.lib`，**完全不碰 stfs_win.c**；
  · `--all`   ：再编 `stfs_win.c`（驱动 shim）+ A0 + 05 装配点 + 链接 + PE 补丁 → `stfs.sys`。

常规验证（各流自己的提交前检查、门禁的驱动段）都在跑 `--shared`。于是 2026-12-16 出现了这一幕：
五个包 + `--shared` 全绿，而 `--all` 在 `stfs_win.c` 上两个 error（`Length` 当指针、`SL_*` 内核头没有）
⇒ **整个驱动镜像编不出来**，一路绿到合并，是 thin-drv 在隔离 worktree 里撞见的。

    「`--shared` 绿」证明的是「库能编」，不是「驱动能编」。这两件事之间差着 stfs_win.c 这一个 1.3 MB 的 TU。

## 本脚本做两件事（顺序不能换）

1. **真的编一次**：`drvbuild.py --all --no-sign --out-name <专用名>.sys`。
   用专用名而不是 `stfs.sys`：默认目标 `stfs.sys` 是 `verify/drv_image.py` 的判据对象，
   必须带签名；`--no-sign` 覆盖它会制造假红（drvbuild.py:708-712 记过两次现场）。
2. **判产物而不是判退出码**：
     · 输出里必须出现 `[1] 编 Windows 兼容层 (stfs_win.c)` 这句（证明那一步真的被执行）；
     · `stfs_win.o` 存在、大小 ≥ 下限、**mtime ≥ 本轮开跑时刻**（证明它是这一轮编出来的，不是旧件）；
     · `.sys` 存在、比 `.o` 更新（链接发生在编译之后），且 PE 校验行是 PASS。
3. **判热路径栈帧门禁**（2026-12-31，H-38 复审 P2）：
     · 对本轮产出的 .sys 调用 `verify/check_hot_stack_frames.py <sys>`；
     · 必须 rc=0 且输出 `HOT-STACK: PASS`；`SKIP`/缺 dumpbin/超预算一律红（不把「没量到」当绿）。
   只看 rc 的判据挡不住「复用了上一次的产物」「链接根本没跑」这两类。

用法：
    python verify/drv_build_gate.py                # 编译 + 判产物（门禁用这条）
    python verify/drv_build_gate.py --judge-only   # 只判现存产物（调试 / 已编过）
    python verify/drv_build_gate.py --selftest     # 判据自检：三条负对照必须被抓

退出码：0 = 绿；1 = 红（产物/时间戳/编译任何一项不成立）；2 = 前置缺失（zig/WDK），**也是红**
（缺工具链不等于「驱动没问题」，门禁侧的 `--skip-drvbld` 才是显式声明）。
"""
from __future__ import annotations

import argparse
import os
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
PY = sys.executable

# 临时目录统一走 verify/_tmpdir.py：本仓硬约定，`tempfile.TemporaryDirectory/mkdtemp`
# **只许**出现在 `verify/_tmpdir.py` 里（理由见该文件头：Windows 受限令牌下 0700 建不出来）。
# 自举写法与其它 selftest 一致 —— 被 runpy 从别处调用时也不会 ModuleNotFoundError。
import sys as _sys
import pathlib as _pl
_sys.path.insert(0, str(_pl.Path(__file__).resolve().parent))
import _tmpdir  # noqa: E402

for _s in (sys.stdout, sys.stderr):
    try:
        _s.reconfigure(encoding="utf-8", errors="replace", line_buffering=True)
    except Exception:
        pass

DRVBUILD = ROOT / "windows-driver" / "drvbuild.py"
SHIM = ROOT / "windows-driver" / "stfs_win.c"
HOT_STACK = ROOT / "verify" / "check_hot_stack_frames.py"
#: 专用产物名（**不许**用默认的 stfs.sys：那是 verify/drv_image.py 的签名判据对象）。
OUT_NAME = "stfs-drvbuildgate-unsigned.sys"
#: 编译标记：drvbuild.py:551 原样打印。缺了它说明那一步根本没跑（例如有人把 --all 改成了 --shared）。
MARK_COMPILE = "[1] 编 Windows 兼容层 (stfs_win.c)"
MARK_PE_PASS = "[verify] PE32+=True"
#: 产物下限（2026-12-16 实测 stfs_win.o = 1,371,360 B、stfs.sys = 775,680 B；
#: 取实测的 ~1/2 作为「不是空文件/不是别的什么」的下限，不做精确断言）。
MIN_OBJ_B = 500_000
MIN_SYS_B = 400_000


def tools_paths() -> tuple[Path, Path]:
    """与 drvbuild.py:160-161 同源：STFS_DRV_OBJDIR / STFS_DRV_OUTDIR 覆盖，默认在 .tools 下。"""
    tools = Path(os.environ.get("STFS_TOOLS") or r"F:/Workspace/.tools")
    if not tools.is_dir():
        tools = ROOT.parent / ".tools"
    objroot = Path(os.environ.get("STFS_DRV_OBJDIR") or (tools / "drv-auto-obj"))
    outdir = Path(os.environ.get("STFS_DRV_OUTDIR") or (tools / "drv-out"))
    return objroot / "stfs_win.o", outdir / OUT_NAME


def judge_artifacts(out_text: "str | None", obj: Path, sysp: Path, started_at: float,
                    min_obj: int = MIN_OBJ_B, min_sys: int = MIN_SYS_B) -> list[str]:
    """**唯一**判定点：只吃「输出 + 产物 + 本轮开跑时刻」，不重跑编译，便于自检。

    返回失败原因列表（空 = 绿）。每一条都是「不看退出码也能判」的证据：
      ① 输出里有没有「编 stfs_win.c」这一句；
      ② .o 在不在、够不够大、是不是**本轮**写的；
      ③ .sys 在不在、够不够大、是不是**晚于** .o（链接真的跑过）；
      ④ PE 校验是否 PASS。
    """
    bad: list[str] = []
    # out_text=None ⇒ 只看产物（--judge-only 调试口径；文字判据无从谈起，不许假装判过）。
    if out_text is not None and MARK_COMPILE not in out_text:
        bad.append("输出里没有 %r ⇒ stfs_win.c **根本没被编**"
                   "（典型原因：把 --all 跑成了 --shared）" % MARK_COMPILE)
    if not obj.exists():
        bad.append("编译产物不存在：%s" % obj)
    else:
        st = obj.stat()
        if st.st_size < min_obj:
            bad.append("编译产物只有 %d B（下限 %d B）⇒ 不是一次真编译" % (st.st_size, min_obj))
        # 时间戳判据：mtime 必须落在本轮开跑之后（容忍 2 s 的文件系统时间粒度）。
        if st.st_mtime < started_at - 2.0:
            bad.append("编译产物 mtime=%s 早于本轮开跑 %s ⇒ **这是旧件**，本轮没真编"
                       % (time.strftime("%H:%M:%S", time.localtime(st.st_mtime)),
                          time.strftime("%H:%M:%S", time.localtime(started_at))))
    if not sysp.exists():
        bad.append("驱动镜像不存在：%s" % sysp)
    else:
        ss = sysp.stat()
        if ss.st_size < min_sys:
            bad.append("驱动镜像只有 %d B（下限 %d B）" % (ss.st_size, min_sys))
        if obj.exists() and ss.st_mtime + 2.0 < obj.stat().st_mtime:
            bad.append("驱动镜像 mtime 早于 stfs_win.o ⇒ 链接没在本轮跑过（.sys 是旧的）")
    if out_text is not None and MARK_PE_PASS not in out_text:
        bad.append("输出里没有 PE 校验通过行 %r ⇒ PE 补丁/校验那一步没跑到" % MARK_PE_PASS)
    return bad


def judge_hot_stack(rc: int, out: str) -> list[str]:
    """**唯一**热栈门禁判定点：rc=0 且明确输出 HOT-STACK: PASS 才算绿；SKIP 不算。"""
    bad: list[str] = []
    text = out or ""
    if rc != 0:
        bad.append("热路径栈帧门禁 rc=%d（check_hot_stack_frames.py 未通过）" % rc)
    if "HOT-STACK: PASS" not in text:
        bad.append("输出里没有 'HOT-STACK: PASS' ⇒ 栈帧门禁未通过（不可把 SKIP/缺工具当绿）")
    if "SKIP:" in text:
        bad.append("热栈门禁输出含 SKIP ⇒ 不可用量不是绿")
    return bad


def run_hot_stack(sysp: Path) -> tuple[int, str]:
    """对当次产物独立跑热路径栈帧门禁（流式打印）。"""
    if not HOT_STACK.exists():
        return 2, "FAIL: 缺少 verify/check_hot_stack_frames.py\nHOT-STACK: FAIL\n"
    if not sysp.exists():
        return 2, "FAIL: 产物不存在，无法量热路径栈帧\nHOT-STACK: FAIL\n"
    cmd = [PY, str(ROOT / "verify" / "check_hot_stack_frames.py"), str(sysp)]
    print("[drv-build-gate] 热路径栈帧门禁: %s" % " ".join(cmd), flush=True)
    proc = subprocess.Popen([PY, str(ROOT / "verify" / "check_hot_stack_frames.py"), str(sysp)],
                            cwd=str(ROOT), stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT, text=True,
                            encoding="utf-8", errors="replace", bufsize=1)
    assert proc.stdout is not None
    buf: list[str] = []
    for ln in proc.stdout:
        buf.append(ln)
        print("  | " + ln.rstrip(), flush=True)
    proc.wait(timeout=600)
    return proc.returncode, "".join(buf)


def run_build() -> tuple[int, str]:
    """真编一次。返回 (rc, 输出全文)。

    **逐行流转**（不是 capture_output 一次性收）：
      · 门禁里一条跑 3 分钟的步必须能看见进度（本仓「门禁卡住 45 min 无日志」的先例）；
      · 子进程的孙子进程若继承了管道句柄，一次性收取会一直等句柄关闭 ——
        2026-12-16 实测撞到一次（同一条命令在 PowerShell 里 39 s，用管道收了 5 分钟没回来）。
    """
    cmd = [PY, str(DRVBUILD), "--all", "--no-sign", "--out-name", OUT_NAME]
    print("[drv-build-gate] %s" % " ".join(cmd), flush=True)
    buf: list[str] = []
    proc = subprocess.Popen(cmd, cwd=str(ROOT), stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT, text=True,
                            encoding="utf-8", errors="replace", bufsize=1)
    assert proc.stdout is not None
    for ln in proc.stdout:
        buf.append(ln)
        print("  | " + ln.rstrip(), flush=True)
    proc.wait(timeout=1800)
    return proc.returncode, "".join(buf)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--judge-only", action="store_true",
                    help="不编译，只判现存产物（调试用；门禁**不许**用它）")
    ap.add_argument("--selftest", action="store_true", help="判据自检：三条负对照必须被抓")
    ap.add_argument("--verbose", action="store_true", help="打印编译输出尾部")
    a = ap.parse_args()

    obj, sysp = tools_paths()

    if a.selftest:
        return selftest()

    started_at = time.time()
    rc = 0
    out = None if a.judge_only else ""
    if a.judge_only:
        print("[drv-build-gate] --judge-only：不编译，只判现存产物（**不作为门禁口径**；文字判据跳过，只判存在/大小/时间戳）")
        started_at = 0.0   # 没有本轮起点可比 ⇒ 新鲜度判据在这里退化为「没有判」
    else:
        try:
            rc, out = run_build()
        except subprocess.TimeoutExpired:
            print("[drv-build-gate] FAIL 编译超时（1800 s）—— 超时不是绿")
            return 1
        if a.verbose:
            for ln in out.splitlines()[-40:]:
                print("  | " + ln)

    bad = judge_artifacts(out, obj, sysp, started_at)
    # H-38 复审 P2：产物热路径栈帧门禁（独立复判；GREEN 才出件）
    if sysp.exists():
        hrc, hout = run_hot_stack(sysp)
        bad.extend(judge_hot_stack(hrc, hout))
    else:
        bad.append("热路径栈帧门禁未跑：产物不存在（不是绿）")
    # 编译自己失败也要原样带出来：那条才是真正要修的东西（stfs_win.c 的 error）。
    if rc != 0:
        errs = [ln.strip() for ln in (out or "").splitlines() if "error:" in ln]
        bad.insert(0, "drvbuild --all rc=%d（stfs_win.c 编译/链接失败）%s"
                   % (rc, ("：" + errs[0]) if errs else ""))
    try:
        o_b = obj.stat().st_size if obj.exists() else 0
        s_b = sysp.stat().st_size if sysp.exists() else 0
    except OSError:
        o_b = s_b = 0
    print("[drv-build-gate] OBJ=%s %d B | SYS=%s %d B | rc=%d | VERDICT=%s"
          % (obj.name, o_b, sysp.name, s_b, rc, "FAIL" if bad else "PASS"))
    if bad:
        for b in bad:
            print("[drv-build-gate] FAIL " + b)
        return 1
    print("[drv-build-gate] PASS：stfs_win.c 本轮真的编过（.o 新鲜）+ 镜像本轮真的链过（.sys 晚于 .o）")
    return 0


def selftest() -> int:
    """三条负对照 + 一条正对照：证明「判产物」比「判退出码」多抓到了东西。

    负对照全用**真文件 + 受控 mtime**造出来（不是字符串模拟），所以时间戳判据本身也被验到：
      ① 输出缺「编 stfs_win.c」那一句（= 拿 --shared 冒充驱动绿）⇒ 必红；
      ② .o 是旧件（mtime 早于开跑时刻）⇒ 必红；
      ③ .sys 比 .o 旧（链接没跑）⇒ 必红；
      ④ 正对照（全新鲜）⇒ 必绿。
    """
    ok_text = "\n".join([MARK_COMPILE, "  obj = 1371360 B", MARK_PE_PASS + " … ⇒ PASS"])
    now = time.time()
    bad = 0
    hot_cases = [
        ("热栈正对照 HOT-STACK: PASS", 0, "OK  x\nHOT-STACK: PASS\n", False),
        ("热栈超预算 FAIL", 1, "FAIL: x frame 10 B > budget 1 B\nHOT-STACK: FAIL\n", True),
        ("热栈 SKIP 当绿", 0, "SKIP: dumpbin.exe not found\n", True),
        ("热栈缺 PASS 行", 0, "OK  x\n", True),
        ("热栈空输出", 0, "", True),
    ]
    hot_bad = 0
    for label, rc, text, want_bad in hot_cases:
        got = judge_hot_stack(rc, text)
        hit = bool(got) == want_bad
        hot_bad += 0 if hit else 1
        print("  [%s] %-32s 期望红=%s 实得红=%s  %s"
              % ("绿" if hit else "红", label, want_bad, bool(got),
                 (got[0] if got else "")[:90]))
    with _tmpdir.tmpdir(prefix="drvbldgate_") as td:
        root = Path(td)
        obj = root / "stfs_win.o"
        sysp = root / "stfs.sys"
        obj.write_bytes(b"x" * (MIN_OBJ_B + 1))
        sysp.write_bytes(b"x" * (MIN_SYS_B + 1))
        os.utime(obj, (now, now))
        os.utime(sysp, (now + 1, now + 1))

        cases = [
            ("--shared 冒充驱动绿（缺编译标记）",
             "共享各包: OK=83 FAIL=0", now - 10, True),
            ("旧件（.o mtime 早于开跑）",
             ok_text, now + 60, True),
            ("链接没跑（.sys 早于 .o）", ok_text, now - 10, True),
            ("正对照（全新鲜）", ok_text, now - 10, False),
        ]
        for i, (label, text, started, want_bad) in enumerate(cases, 1):
            # 第三条要单独把 .sys 弄旧，其余情况恢复
            os.utime(obj, (now, now))
            os.utime(sysp, (now + 1, now + 1))
            if "链接没跑" in label:
                os.utime(obj, (now + 30, now + 30))
            got = judge_artifacts(text, obj, sysp, started)
            hit = bool(got) == want_bad
            bad += 0 if hit else 1
            print("  [%s] %-32s 期望红=%s 实得红=%s  %s"
                  % ("绿" if hit else "红", label, want_bad, bool(got),
                     (got[0] if got else "")[:90]))
    total = 4 + len(hot_cases)
    ok_n = total - bad - hot_bad
    print("==== drv_build_gate --selftest：%d/%d 符合期望 ====" % (ok_n, total))
    return 0 if (bad == 0 and hot_bad == 0) else 1


if __name__ == "__main__":
    sys.exit(main())
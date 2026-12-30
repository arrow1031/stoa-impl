#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""bridge_semantics_selftest.py —— 双向桥语义判定（P1 收口）的真编译 + 真运行回归。

被测代码**不是抄本**：从 windows-driver/stfs_win.c 里按 `BRIDGE-SEM-BEGIN/END` 标记
机械抽取那一段纯函数（未知信息类 / 无缓冲 / 两种缓冲口径 / MDL 跨度闸门 / 卷名来源），
带 #line 指回原文件行号后编译运行。产品一改签名，这里编译不过 ⇒ 判据跟着产品走。

判据三组：
  ① 单值：一个事实一个码（INVALID_INFO_CLASS / INVALID_USER_BUFFER / 两族 Information 口径）
  ② 真值表：MDL 跨度闸门（无 MDL / 相等 / 更大 / 更小）
  ③ 等价性：卷名来源 16 种开关组合，收敛后的判定与**改前两段 if 的抄本**逐个相同
     —— 这一组就是「默认行为逐字不变」的机器证据。

用法：
  python verify/bridge_semantics_selftest.py             # 跑全部场景
  python verify/bridge_semantics_selftest.py --self-test # 追加变异自证（4 例：3 红 1 绿）
  python verify/bridge_semantics_selftest.py --keep      # 保留生成物并打印目录
工具链：STFS_ZIG → ZIG → verify/stfs_pkg.find_zig → PATH；找不到即硬红退出（不静默跳过）。
"""
from __future__ import annotations

import pathlib as _pl  # noqa: E402 统一自举别名（见 verify/check_selftest_tmp.py BOOTSTRAP_FORMS）

import argparse
import os
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(_pl.Path(__file__).resolve().parent))
import _tmpdir  # noqa: E402 临时目录唯一实现（只许 verify/_tmpdir.py 造目录）

try:
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")
except Exception:
    pass

REPO = Path(__file__).resolve().parent.parent
SRC = REPO / "windows-driver" / "stfs_win.c"
INC = REPO / "verify" / "test_bridge_semantics.inc.c"
BEGIN = "/* ==BRIDGE-SEM-BEGIN== */"
END = "/* ==BRIDGE-SEM-END== */"

PRELUDE = [
    "/* 生成物：判据夹具（勿手改；由 verify/bridge_semantics_selftest.py 生成） */",
    "#include <stdio.h>",
    "typedef unsigned long ULONG;",
    "typedef unsigned long long ULONG_PTR;",
    "typedef long NTSTATUS;",
    "#define STATUS_SUCCESS              0x00000000L",
    "#define STATUS_INVALID_INFO_CLASS   0xC0000003L",
    "#define STATUS_INVALID_PARAMETER    0xC000000DL",
    "#define STATUS_NOT_IMPLEMENTED      0xC0000002L",
    "#define STATUS_INVALID_USER_BUFFER  0xC00000E8L",
    "#define STATUS_INVALID_BUFFER_SIZE  0xC0000206L",
    "#define STATUS_BUFFER_OVERFLOW      0x80000005L",
    "#define STATUS_BUFFER_TOO_SMALL     0xC0000023L",
    "",
]


def find_zig() -> Path | None:
    """与其余验收脚本同源：STFS_ZIG → ZIG → stfs_pkg.find_zig → PATH。"""
    for env in ("STFS_ZIG", "ZIG"):
        v = os.environ.get(env)
        if v and Path(v).exists():
            return Path(v)
    try:
        import stfs_pkg  # noqa: E402

        z = stfs_pkg.find_zig(REPO)
        if z:
            return Path(z)
    except Exception:
        pass
    for cand in (REPO / ".tools" / "ziglang" / "zig.exe",
                 REPO.parent / ".tools" / "ziglang" / "zig.exe"):
        if cand.exists():
            return cand
    import shutil

    w = shutil.which("zig")
    return Path(w) if w else None


def extract_block(text: str) -> tuple[str, int]:
    """抽取 BRIDGE-SEM 块；返回 (块文本, 原文件起始行号)。标记缺失即硬红。"""
    i = text.find(BEGIN)
    j = text.find(END)
    if i < 0 or j < 0 or j <= i:
        raise SystemExit("[bridge-sem] 硬红：stfs_win.c 里找不到 BRIDGE-SEM 标记"
                         "（产品块被删/改名 ⇒ 判据失去覆盖，必须先修标记）")
    line0 = text.count("\n", 0, i) + 1
    return text[i + len(BEGIN):j], line0


def build_tu(block: str, line0: int) -> str:
    return "\n".join(PRELUDE + [f"#line {line0} \"windows-driver/stfs_win.c\"", block,
                                f"#line 1 \"verify/test_bridge_semantics.inc.c\"",
                                f"#include \"{INC.as_posix()}\"", ""])


def compile_and_run(zig: Path, tu_text: str, workdir: Path, tag: str) -> tuple[int, str]:
    tu = workdir / (tag + ".c")
    tu.write_text(tu_text, encoding="utf-8")
    exe = workdir / (tag + ".exe")
    # 缓存目录必须落在可写位置：默认 %LOCALAPPDATA%\zig 在受限令牌下 AccessDenied（实测）。
    env = dict(os.environ)
    env["TMP"] = str(workdir)
    env["TEMP"] = str(workdir)
    env["ZIG_GLOBAL_CACHE_DIR"] = str(workdir / "zigglobal")
    env["ZIG_LOCAL_CACHE_DIR"] = str(workdir / "zigcache")
    cp = subprocess.run([str(zig), "cc", "-std=c99", "-w", "-o", str(exe), str(tu)],
                        capture_output=True, text=True, encoding="utf-8", errors="replace",
                        env=env)
    if cp.returncode != 0:
        return 2, "编译失败：\n" + (cp.stderr or "")[-3000:]
    rp = subprocess.run([str(exe)], capture_output=True, text=True,
                        encoding="utf-8", errors="replace", env=env)
    return rp.returncode, (rp.stdout or "") + (rp.stderr or "")


MUTATIONS = [
    ("未知类回退成 INVALID_PARAMETER",
     "return STATUS_INVALID_INFO_CLASS;",
     "return STATUS_INVALID_PARAMETER;"),
    ("MDL 跨度不足却放行",
     "if (mdl_bytes < want) { return STATUS_INVALID_BUFFER_SIZE; }",
     "if (mdl_bytes < want) { return STATUS_SUCCESS; }"),
    ("卷名/到达名优先级对调",
     "    if (have_vol != 0u) { return STFS_WIN_NAME_SRC_VOLUME; }\n"
     "    if (mgrprobe != 0u && have_arrive != 0u) { return STFS_WIN_NAME_SRC_ARRIVE; }",
     "    if (mgrprobe != 0u && have_arrive != 0u) { return STFS_WIN_NAME_SRC_ARRIVE; }\n"
     "    if (have_vol != 0u) { return STFS_WIN_NAME_SRC_VOLUME; }"),
]


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--self-test", action="store_true", help="追加变异自证")
    ap.add_argument("--keep", action="store_true", help="保留生成物")
    args = ap.parse_args()

    if not SRC.exists():
        print(f"[bridge-sem] 硬红：缺产品源 {SRC}")
        return 2
    zig = find_zig()
    if zig is None:
        print("[bridge-sem] 硬红：找不到 zig（STFS_ZIG / ZIG / .tools/ziglang / PATH 全无）")
        return 2

    text = SRC.read_text(encoding="utf-8", errors="replace")
    block, line0 = extract_block(text)
    print(f"[bridge-sem] 抽取 BRIDGE-SEM 块：{len(block)} B，起始行 {line0}")

    try:
        tmp = Path(_tmpdir.mk_tmpdir(prefix="bridge-sem-"))
    except _tmpdir.TmpdirUnavailable as e:
        return _tmpdir.report_unavailable("bridge_semantics_selftest", str(e))
    try:
        rc, out = compile_and_run(zig, build_tu(block, line0), tmp, "green")
        print(out.strip())
        ok = (rc == 0)
        print(f"[bridge-sem] {"PASS" if ok else "FAIL"} 正对照（未变异） rc={rc}")

        bad = 0
        if args.self_test:
            print("[bridge-sem] 变异自证：每一条都必须变红，否则判据是空壳")
            for name, old, new in MUTATIONS:
                if old not in block:
                    print(f"  [红] 变异点在图外（产品已重构？）：{name}")
                    bad += 1
                    continue
                mrc, mout = compile_and_run(zig, build_tu(block.replace(old, new), line0),
                                            tmp, "mut" + str(abs(hash(name)) % 100000))
                red = (mrc != 0)
                print(f"  [{'绿' if red else '红'}] {name} ⇒ 期望红={True} 实得红={red}")
                if not red:
                    bad += 1
            print(f"[bridge-sem] 变异自证 {'全部按期望变红' if bad == 0 else str(bad) + ' 条没变红'}")
        if args.keep:
            print(f"[bridge-sem] 生成物保留在 {tmp}")
    finally:
        if not args.keep:
            import shutil

            shutil.rmtree(tmp, ignore_errors=True)

    if not ok or bad != 0:
        print("[bridge-sem] VERDICT=FAIL")
        return 1
    print("[bridge-sem] VERDICT=PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())

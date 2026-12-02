#!/usr/bin/env python3
"""check_batch_files.py —— 批次交付物**存在性**门禁（给商汤闭环用）。

为什么需要它（真实事故）：包 70 批 70-B 的闭环门禁是
`build.py && check_deps && quality_scan`，而 `build.py` 只编译**SPEC 里已声明的源**、
跑**已存在的**测试 ⇒ 模型这一轮**只更新了计划文件、一个交付物都没落盘**，
门禁照样全绿、闭环宣布"完成"。
**一个能被"什么都不做"通过的门禁，等于没有门禁。**
所以批次的交付物清单必须在**模型改不到的地方**（共享设施里）被机械核对。

用法：
    python verify/check_batch_files.py --pkg 70-文件块与分配 --files free.c,test/test_free_alloc.c
    python verify/check_batch_files.py --pkg 70-文件块与分配 --files free.c --min-lines 60

判据：
  1. 文件必须存在且**非空**；
  2. `--min-lines`（可选）要求文件内容不少于该行数（防"建个空壳骗门禁"）；
  3. 在 `F:\\Workspace\\stoa-impl` 下解析路径（与包门禁同一工作目录）。
"""

from __future__ import annotations

import argparse
import sys
from pathlib import Path

# 原实现写死主检出路径，导致**所有 worktree 批次**在这一条上必红
# （实测：产物在 worktree 里、主检出上没有 ⇒ 误报"缺失"）。
# 改为从脚本位置推导：`<repo>/verify/check_batch_files.py` ⇒ `<repo>`。
ROOT = Path(__file__).resolve().parents[1]

for _stream in (sys.stdout, sys.stderr):
    try:
        _stream.reconfigure(encoding="utf-8", errors="replace")
    except Exception:
        pass


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--pkg", required=True, help="包目录名，如 70-文件块与分配")
    ap.add_argument("--files", required=True, help="逗号分隔的**包内相对路径**清单")
    ap.add_argument("--min-lines", type=int, default=1, help="每个文件的至少行数（默认 1，即非空）")
    ap.add_argument("--root", default=None,
                    help="仓库根（默认取本脚本所在 verify/ 的上一级；worktree 场景自动正确）")
    args = ap.parse_args()

    root = Path(args.root).resolve() if args.root else ROOT
    pkg_root = root / args.pkg
    if not pkg_root.is_dir():
        print(f"FAIL 包目录不存在：{pkg_root}")
        return 1

    bad: list[str] = []
    for rel in [f.strip() for f in args.files.split(",") if f.strip()]:
        if rel.startswith(f"{args.pkg}/"):     # 容忍误写包名前缀
            rel = rel[len(args.pkg) + 1:]
        path = pkg_root / rel
        if not path.is_file():
            bad.append(f"缺失：{rel}")
            continue
        lines = [ln for ln in path.read_text(encoding="utf-8", errors="replace").splitlines()
                 if ln.strip()]
        if len(lines) < args.min_lines:
            bad.append(f"内容过少：{rel}（有效行 {len(lines)} < {args.min_lines}）")
        else:
            print(f"OK   {rel}（有效行 {len(lines)}）")

    if bad:
        print("\nFAIL 本批交付物未落盘：")
        for b in bad:
            print(f"  {b}")
        print("  说明：门禁要**机械核对交付物存在**，否则'什么都不做'也能通过（已发生过一次）。")
        return 1
    print(f"\nOK   本批 {len(args.files.split(','))} 个交付物均已落盘（阈值 {args.min_lines} 行）")
    return 0


if __name__ == "__main__":
    sys.exit(main())

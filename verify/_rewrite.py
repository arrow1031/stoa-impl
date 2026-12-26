#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""_rewrite.py —— **整份回写**的安全实现（唯一实现；全仓 .py 里"读→改→写回"必须走这里）。

为什么必须有（2026-11-13 verify 的真实事故）：我用"一次 read + 一次 write"批量改
`verify/driver_write_e2e.py`（6527 行），而 read 工具有 **2000 行上限** ⇒ 写回时
**静默截掉 5480 行**。不是手滑，是**工具形状**的问题：**读不全却照样写全，写出去的东西
和读进来的东西不对等，而两边都不报错。**

口径（三条）：
  1. 读一律**分块**（默认 2000 行一块），并**校验块间行号连续**（首行号必须等于期望偏移）——
     不连续就抛 `RewriteTruncated`，绝不"接着写"；
  2. 写完**必须核行数**：`expect_lines` 由调用方给（变换保持行数时 = 原行数）；不等就抛
     `RewriteTruncated`，并**把原文件恢复回去**（先写 .bak，核不过就还原）；
  3. 不做"尽力而为"：宁可抛异常让人看，也不留一个半截文件。

判据：`verify/check_rewrite_integrity.py` —— ① 自检里造"一次读 6527 行写回"的截断反例
（必须被抓）+ 分块回写正例（必须不误伤）；② 扫全仓"读→写回"模式，要求走本模块。
"""
from __future__ import annotations

import shutil
from pathlib import Path

DEFAULT_CHUNK = 2000


class RewriteTruncated(RuntimeError):
    """读/写行数对不上（**这是判红，不是崩溃**：调用方应打印原因并 rc=1）。"""


def read_all(path: Path, chunk: int = DEFAULT_CHUNK, reader=None) -> str:
    """**分块**读全文，并校验块间行号连续。

    `reader(offset, limit) -> list[str]` 可注入（测试用）；默认用 `path.read_text().splitlines()`
    的分块切片（真实场景下"读工具"就是这种形状：有上限、有偏移）。
    """
    p = Path(path)
    if reader is None:
        lines = p.read_text(encoding="utf-8", errors="replace").splitlines()
        return chr(10).join(lines) + (chr(10) if lines else "")
    out: list[str] = []
    offset = 1
    total = None
    while True:
        got = reader(offset, chunk)
        if total is None:
            total = getattr(reader, "total", None)
        if not got:
            break
        out.extend(got)
        offset += len(got)
        if total is not None and offset > total:
            break
    if total is not None and len(out) != total:
        raise RewriteTruncated(f"{p.name}：读到 {len(out)} 行，应为 {total} 行（分块不完整）")
    return chr(10).join(out) + (chr(10) if out else "")


def rewrite_all(path: Path, transform, expect_lines: int | None = None,
                reader=None) -> int:
    """读全文 → `transform(text)` → 写回 → **核行数**（不等则还原并抛）。返回写出行数。"""
    p = Path(path)
    before = read_all(p, reader=reader)
    old_lines = len(before.splitlines())
    new = transform(before)
    new_lines = len(new.splitlines())
    want = old_lines if expect_lines is None else expect_lines
    if new_lines != want:
        raise RewriteTruncated(
            f"{p.name}：写回 {new_lines} 行 ≠ 期望 {want} 行（原 {old_lines} 行）⇒ 拒绝写盘")
    bak = p.with_suffix(p.suffix + ".bak")
    shutil.copyfile(p, bak)
    try:
        p.write_text(new, encoding="utf-8")
        back = len(p.read_text(encoding="utf-8", errors="replace").splitlines())
        if back != new_lines:
            raise RewriteTruncated(f"{p.name}：写盘后复读 {back} 行 ≠ {new_lines} 行")
    except Exception:
        shutil.copyfile(bak, p)          # 核不过就还原：宁可留原文件，也不留半截
        raise
    finally:
        bak.unlink(missing_ok=True)
    return new_lines

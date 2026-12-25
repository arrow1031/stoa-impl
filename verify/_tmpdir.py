#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""_tmpdir.py —— 判据/自检用的**临时目录**（唯一实现）。

为什么必须有（2026-11-11 环境假红 + 2026-11-12 verify 复现）：
  `tempfile.mkdtemp/TemporaryDirectory` 在 Windows 上走 `os.mkdir(path, 0o700)`。
  **受限令牌下 0700 目录连子文件、子目录都建不出来**（WinError 5）⇒ 自检在
  `(root / "verify").mkdir()` 处崩成 PermissionError traceback。
  **"崩了"不等于"报红"**：人看到 traceback 只会当成环境问题跳过 ⇒ 判据等于没有。
  2026-11-11 是用 PYTHONPATH 垫片绕过的（外部依赖，换个会话就忘）；从 2026-11-12 起
  改成**判据自身兜底**，全仓统一走这一个文件。

口径（改这里之前先读）：
  1. 建目录只用普通 `mkdir()`（**不传 mode**），名字带 uuid ⇒ 不碰 0700；
  2. 建完**真验一次"能建子目录"** —— 只建顶层成功**不算**可用（实测过：顶层能建、子目录不能）；
  3. 不可用时**明确判红**：`mk_tmpdir()` 抛 `TmpdirUnavailable`（带原因）；
     想自己打印红、不想处理异常的地方用 `try_mk_tmpdir()`，它**返回** `(None, 原因)`。

判据（机器强制，别绕）：`verify/check_selftest_tmp.py` —— 全仓 `.py` 里
`TemporaryDirectory(` / `mkdtemp(` **只许出现在本文件里**，其它地方出现 ⇒ 门禁红。
所以"统一改"不会长回来；要新增用法就改这里，别在调用点自己造。
"""
from __future__ import annotations

import contextlib
import os
import shutil
import uuid
from pathlib import Path

DEFAULT_PREFIX = "stfs-tmp-"


class TmpdirUnavailable(RuntimeError):
    """临时目录建不出来（**这是判红，不是崩溃**：调用方应打印原因并 rc=1）。"""


def _bases() -> list[Path]:
    """候选父目录：先环境变量（TMPDIR/TEMP/TMP），最后仓内 `verify/`。"""
    out: list[Path] = []
    for env in ("TMPDIR", "TEMP", "TMP"):
        v = os.environ.get(env)
        if v:
            out.append(Path(v))
    # 2026-12-16：仓旁 `_arena/tmp`（DSH 派生的 Low-IL python 实测：系统 %TEMP% 与仓内目录都被拒 WinError 5，
    #   而仓库外的这个目录可写）。放在 verify/ 之前 —— 仓内 verify/ 在受限令牌下其实**不一定**可写。
    repo = Path(__file__).resolve().parent.parent
    out.append(repo.parent / "_arena" / "tmp")
    out.append(Path(__file__).resolve().parent)      # 最后兜底：仓内 verify/
    return out


def try_mk_tmpdir(prefix: str = DEFAULT_PREFIX) -> tuple[Path | None, str]:
    """建临时目录；成功返回 `(Path, "")`，失败返回 `(None, 原因)` —— **不抛异常**。"""
    reasons: list[str] = []
    for base in _bases():
        d = base / (prefix + uuid.uuid4().hex[:12])
        try:
            base.mkdir(parents=True, exist_ok=True)
            d.mkdir()                                  # **不传 mode**：0700 在受限令牌下不可用
            probe = d / "probe"
            probe.mkdir()                              # 真验"能建子目录"
            probe.rmdir()
        except OSError as e:
            reasons.append(f"{base}: {type(e).__name__}({getattr(e, 'winerror', None)}) {e}")
            shutil.rmtree(d, ignore_errors=True)
            continue
        return d, ""
    return None, "；".join(reasons) or "没有任何候选父目录"


def mk_tmpdir(prefix: str = DEFAULT_PREFIX) -> Path:
    """建临时目录（失败抛 `TmpdirUnavailable`，消息里带每个候选父目录的失败原因）。"""
    d, why = try_mk_tmpdir(prefix)
    if d is None:
        raise TmpdirUnavailable("临时目录建不出来：" + why)
    return d


@contextlib.contextmanager
def tmpdir(prefix: str = DEFAULT_PREFIX):
    """`with tmpdir() as d:` —— 等价于 `TemporaryDirectory()`，但**不用 0700**。"""
    d = mk_tmpdir(prefix)
    try:
        yield d
    finally:
        shutil.rmtree(d, ignore_errors=True)


def report_unavailable(where: str, why: str = "") -> int:
    """标准红行：临时目录不可用 ⇒ 判据**未执行**（不是通过）。返回 1 方便 `return`。"""
    print(f"  FAIL  {where}：临时目录不可用 ⇒ 判据未执行，判红（不许当通过）")
    if why:
        print(f"        原因：{why}")
    return 1

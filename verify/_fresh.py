#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""_fresh.py —— 「这条门禁测的是**哪份代码**」的机械判据（产物新鲜度）。

为什么必须有（Lead 2026-11-13 实测）：`verify/pack_e2e.py` 跑的是 `tools/build/stfs_use.exe`，
而那个 exe 是 **11-10 22:46** 编的、`40-元数据引擎/file.c` 是 **11-13 01:30** ⇒ **exe 比源码旧 3 天**。
⇒ 这条门禁**从来没测过当前源码**：它红也好绿也好，测的都是另一份代码。
**一条"测旧二进制"的门禁比没有门禁更坏 —— 它给人"我验过了"的错觉。**

口径：
  · 判据 = **产物 mtime 必须晚于它链接的每一个源文件**（链接闭包取自工具自己的构建脚本
    `--print-sources`；取不到就退回"仓内所有包目录 + tools/"，**宁严不松**）；
  · 不满足 ⇒ **判红**（不是跳过、不是警告），判词带两边时间与**重编命令**；
  · 判据只读不写：**重编由人做**（沙箱里编不了仓库树）。
"""
from __future__ import annotations

import subprocess
import sys
from datetime import datetime
from pathlib import Path

FMT = "%Y-%m-%d %H:%M"


def _fmt(ts: float) -> str:
    return datetime.fromtimestamp(ts).strftime(FMT)


def _newest(paths) -> tuple[float, Path | None]:
    best, who = 0.0, None
    for p in paths:
        try:
            m = Path(p).stat().st_mtime
        except OSError:
            continue
        if m > best:
            best, who = m, Path(p)
    return best, who


def closure_from_script(script: Path, root: Path) -> list[Path]:
    """跑 `<script> --print-sources` 拿**链接闭包**（工具自己的构建脚本是权威）。

    解析不了就返回 []（调用方退回"包目录"口径，宁严不松）。
    """
    if not script.exists():
        return []
    try:
        r = subprocess.run([sys.executable, str(script), "--print-sources"], cwd=str(root),
                           capture_output=True, text=True, encoding="utf-8", errors="replace",
                           timeout=180)
    except Exception:
        return []
    if r.returncode != 0:
        return []
    out = []
    # **两个流都要看**：构建脚本把清单打到 stderr 也是合法的（实测踩过：只看 stdout ⇒ 闭包 0 个，
    # 于是退回"包目录"口径，把 `windows-driver/stfs_win.c` 也算成 stfs_use 的依赖 ⇒ 假红）。
    for line in ((r.stdout or "") + chr(10) + (r.stderr or "")).splitlines():
        s = line.strip().replace(chr(92), "/")
        if not s or "：" in s or s.startswith("#"):
            continue
        if s.endswith((".c", ".h")):
            out.append(root / s)
    return out


PKG_DIR_RE = __import__("re").compile(r"^[0-9A-Fa-f]{2}-|^[A-Fa-f]0-")


def fallback_sources_for_script(script: Path, root: Path) -> list[Path]:
    """构建脚本**跑不起来**时的兜底：只扫脚本自己点名的包目录。

    为什么不能一上来就扫全仓（2026-11-13 实测）：`tools/build_stfs_use.py` 当时第 130 行混进了一句
    C 注释（`/* TEMP: lib-40 定位用 */`）⇒ `--print-sources` 直接 SyntaxError ⇒ 闭包 0 个 ⇒ 退回"全仓包目录"
    ⇒ 把 `windows-driver/stfs_win.c` 也算成 stfs_use 的依赖 ⇒ **假红**。
    正确做法：从**脚本文本**里捞出它点名的包目录（`TOOL_PKGS` 之类），只扫那些 ⇒ 既不需要执行、也不放水。
    """
    try:
        text = script.read_text(encoding="utf-8", errors="replace")
    except OSError:
        return []
    import re
    pkgs = sorted({m.group(1) for m in re.finditer(r"[\"\']([0-9A-Fa-f][0-9A-Fa-f]-[^\"\']+)[\"\']", text)
                   if PKG_DIR_RE.match(m.group(1))})
    out: list[Path] = []
    for name in pkgs:
        d = root / name
        if not d.is_dir():
            continue
        for f in d.rglob("*"):
            if f.is_file() and f.suffix in (".c", ".h") and "build" not in f.parts:
                out.append(f)
    return out


def fallback_sources(root: Path) -> list[Path]:
    """兜底口径：仓内所有包目录 + `tools/` 里的 .c/.h（排除 build 产物目录）。"""
    out: list[Path] = []
    for d in list(root.iterdir()) + [root / "tools"]:
        if not d.is_dir() or d.name in ("verify", "fs-api-design", ".git"):
            continue
        for f in d.rglob("*"):
            if f.is_file() and f.suffix in (".c", ".h") and "build" not in f.parts:
                out.append(f)
    return out


def stale_reason(tool: Path, sources: list[Path], rebuild_hint: str,
                 root: Path | None = None) -> str | None:
    """产物陈旧则返回**判词**（供 `check(False, …)` 直接打印），新鲜返回 None。"""
    tool = Path(tool)
    if not tool.exists():
        return f"工具产物缺失：{tool}（请先 {rebuild_hint}）"
    try:
        t_m = tool.stat().st_mtime
    except OSError as e:
        return f"工具产物读不了：{tool}（{e}）"
    s_m, who = _newest(sources)
    if who is None:
        return None                      # 没有可比对的源 ⇒ 不凭空判红（但由调用方说明）
    if t_m >= s_m:
        return None
    rel_tool = tool.relative_to(root).as_posix() if root else tool.as_posix()
    rel_src = who.relative_to(root).as_posix() if root else who.as_posix()
    return (f"工具产物陈旧：{rel_tool} ({_fmt(t_m)}) 早于源码 {rel_src} ({_fmt(s_m)})。"
            f"请先 {rebuild_hint}。（测旧二进制 = 没测；判据必须指向被测对象）")


def stale_reason_for_tool(tool: Path, script: Path, root: Path, rebuild_hint: str) -> str | None:
    """组合口径：先按构建脚本的链接闭包判，取不到再退回包目录口径。"""
    srcs = closure_from_script(script, root)
    if not srcs:
        srcs = fallback_sources_for_script(script, root)
    if not srcs:
        srcs = fallback_sources(root)
    return stale_reason(tool, srcs, rebuild_hint, root)

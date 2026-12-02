#!/usr/bin/env python3
"""e2e_evidence.py — 两条 e2e 线（driver_write_e2e.py / driver_e2e.py）共用的证据管理。

为什么抽出来（RETRO-PROJECT §7 / L4）：
  driver_write_e2e.py 早就把「上一轮的 guest-* 与 report.json 收进 archive/pre-run-<ts>/」
  做对了；但孪生脚本 driver_e2e.py 仍直接往报告目录写 guest-*，全文没有 archive ——
  同一仓库两条 e2e 线，一条有证据管理、一条没有，等于留了个后门：
  上一轮的 guest-* 会被当成本轮的证据，陈旧的成功冒充新的成功。
  证据管理只写一份，两条线共用。

用法（每轮开始时、写任何证据之前）：
    from e2e_evidence import archive_previous, prune_archives
    arch = archive_previous(report_dir)
    prune_archives(report_dir, keep=30)
"""

from __future__ import annotations

import shutil
import time
from pathlib import Path

__all__ = ["archive_previous", "prune_archives"]

#: 每轮都要先归档的"上一轮证据"模式（guest-* 是两条线共用命名）
ARCHIVE_PATTERNS = ("guest-*",)
#: 判定原件（历史判定从此可回溯，不用 grep 日志）
ARCHIVE_EXTRA_FILES = ("report.json",)


def _archive_dir(report_dir: Path) -> Path:
    return report_dir / "archive" / ("pre-run-" + time.strftime("%Y%m%d-%H%M%S"))


def archive_previous(report_dir: Path, patterns=ARCHIVE_PATTERNS,
                     extra_files=ARCHIVE_EXTRA_FILES, log=print) -> dict:
    """把上一轮证据整体移入 archive/pre-run-<时间戳>/，返回 {dir, moved, errors}。

    不删除任何东西（保留现场，只是不再冒充本轮证据）。
    """
    report_dir = Path(report_dir)
    dest = _archive_dir(report_dir)
    moved, errors = [], []
    targets = []
    for pat in patterns:
        targets.extend(sorted(report_dir.glob(pat)))
    for name in extra_files:
        targets.append(report_dir / name)
    for p in targets:
        if not p.exists():
            continue
        try:
            dest.mkdir(parents=True, exist_ok=True)
            shutil.move(str(p), str(dest / p.name))
            moved.append(p.name)
        except Exception as e:                      # noqa: BLE001 —— 归档失败要留痕但不炸
            errors.append("%s: %s" % (p.name, e))
            log("  …旧证据归档失败 %s: %s" % (p.name, e))
    if moved:
        log("  ★旧轮证据已归档（不得当作本轮证据）：%d 个 -> %s" % (len(moved), dest))
    return {"dir": str(dest), "moved": moved, "errors": errors}


def prune_archives(report_dir: Path, keep: int = 30, log=print) -> list:
    """只保留最近 keep 个 pre-run-* 目录（0/负数 = 不清理），返回被删目录名。

    为什么需要：last/archive 单层曾经堆到 51,705 文件 / 1.07 GB（连 ls 都拖成后台作业）。
    """
    try:
        keep = int(keep)
    except Exception:
        keep = 30
    if keep <= 0:
        return []
    arch = Path(report_dir) / "archive"
    if not arch.is_dir():
        return []
    dirs = sorted([d for d in arch.glob("pre-run-*") if d.is_dir()],
                  key=lambda d: d.name, reverse=True)
    removed = []
    for d in dirs[keep:]:
        try:
            shutil.rmtree(str(d), ignore_errors=True)
            removed.append(d.name)
        except Exception as e:                      # noqa: BLE001
            log("  …旧归档清理失败 %s: %s" % (d.name, e))
    if removed:
        log("  ★旧归档已清理 %d 个（保留最近 %d 轮）" % (len(removed), keep))
    return removed

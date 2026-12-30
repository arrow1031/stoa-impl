#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""check_script_encoding.py —— 脚本编码门禁（AGENTS.md 的两条硬约定）。

为什么要有这条：编码错是「一旦真错就静默」的类型，靠人记不住。
  · 2026-12-09 `build.cmd` 的中文注释在 GBK 码页下把命令拼错；
  · 同夜探针 v10 的 `!VAR!` 全成字面量（非 ASCII 与延迟展开同处一条命令）；
  · d27 现场 `driver_e2e_agent.ps1` 丢了 BOM ⇒ 5.1 按 ACP 解码 ⇒ 解析失败、一行日志都写不出来，
    闸门空等 107 分钟才发现（见 agent_lint.py 头的记录）。

判据（照 AGENTS.md 原文，不给自己开例外）：
  1 `.cmd` / `.bat`：**全文件**不许出现任何大于 0x7F 的字节（不是"只算代码行"）；
  2 `.ps1`：文件前 3 字节必须是 UTF-8 BOM `EF BB BF`（Windows PowerShell 5.1 才按 UTF-8 解码）。

扫描范围：`git ls-files` 的**已跟踪**文件（未跟踪的临时产物与别人的工作区不该让门禁红），
再排除 `.driver-e2e-report/`（stage 产物，由源重生成）与 `node_modules/`。

用法：
  python verify/check_script_encoding.py                # 扫全仓（门禁用这个）
  python verify/check_script_encoding.py --self-test    # 四个场景验证本工具自己会红也会绿
  python verify/check_script_encoding.py <文件...>      # 只查指定文件（排查用）

退出码：0 通过；1 有违规。
"""

from __future__ import annotations

import pathlib
import subprocess
import sys

REPO = pathlib.Path(__file__).resolve().parent.parent
CMD_EXT = {".cmd", ".bat"}
PS1_EXT = {".ps1"}
BOM = b"\xef\xbb\xbf"
# 排除：产物目录（由源重生成）、依赖目录。用前缀匹配，命中即跳过。
EXCLUDE_PREFIXES = (".driver-e2e-report/", "node_modules/", ".git/")


def tracked_files(root: pathlib.Path = REPO) -> list:
    """已跟踪文件中带 .cmd/.bat/.ps1 的那些（相对路径，正斜杠）。"""
    try:
        out = subprocess.run(["git", "ls-files"], cwd=str(root), capture_output=True,
                             text=True, errors="replace", timeout=120).stdout
    except Exception:  # noqa: BLE001
        return []
    keep = []
    for rel in out.splitlines():
        rel = rel.strip()
        if not rel:
            continue
        if any(rel.startswith(p) or ("/" + p) in rel for p in EXCLUDE_PREFIXES):
            continue
        ext = pathlib.Path(rel).suffix.lower()
        if ext in CMD_EXT or ext in PS1_EXT:
            keep.append(rel)
    return keep


def first_nonascii_line(data: bytes):
    """第一个大于 0x7F 的字节所在行号（1 基）与该字节值；没有则 (None, None)。"""
    for i, b in enumerate(data):
        if b > 0x7F:
            return data[:i].count(b"\n") + 1, b
    return None, None


def check_file(path: pathlib.Path) -> list:
    """单个文件的违规列表（空 = 通过）。path 用绝对路径，返回的说明里用文件名。"""
    ext = path.suffix.lower()
    try:
        data = path.read_bytes()
    except OSError as e:
        return ["%s: 读不到（%s）" % (path.name, e)]
    if ext in CMD_EXT:
        line, byte = first_nonascii_line(data)
        if line is None:
            return []
        return ["%s: %d: 非 ASCII 字节 0x%02X（.cmd/.bat 必须是纯 ASCII，注释也不例外）"
                % (path.name, line, byte)]
    if ext in PS1_EXT:
        if not data.startswith(BOM):
            head = " ".join("%02X" % x for x in data[:3])
            return ["%s: 1: 缺 UTF-8 BOM（前 3 字节是 %s；Windows PowerShell 5.1 会按系统 ACP 解码）"
                    % (path.name, head)]
        return []
    return []


def scan(paths) -> tuple:
    """返回 (违规行列表, 扫描数, cmd 数, ps1 数)。paths 为绝对或相对 REPO 的路径列表。"""
    bad, n, ncmd, nps = [], 0, 0, 0
    for p in paths:
        path = pathlib.Path(p)
        if not path.is_absolute():
            path = REPO / path
        ext = path.suffix.lower()
        if ext in CMD_EXT:
            ncmd += 1
        elif ext in PS1_EXT:
            nps += 1
        else:
            continue
        n += 1
        bad.extend(check_file(path))
    return bad, n, ncmd, nps


def self_test() -> int:
    """四个场景：两个正例（不该被拒）+ 两个负例（必须红，且负例 1 的行号要对）。"""
    import shutil

    sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
    import _tmpdir  # noqa: E402

    tmp = pathlib.Path(_tmpdir.mk_tmpdir(prefix="sce_st_"))
    cases = []
    try:
        ok_cmd = tmp / "ok.cmd"
        ok_cmd.write_bytes(b"@echo off\r\nrem plain ascii\r\necho hi\r\n")
        bad_cmd = tmp / "bad.cmd"
        # 第 3 行放一个中文注释：行号必须是 3
        bad_cmd.write_bytes("@echo off\r\nrem fine\r\nrem 注释\r\necho hi\r\n".encode("utf-8"))
        ok_ps1 = tmp / "ok.ps1"
        ok_ps1.write_bytes(BOM + "Write-Host '中文也允许，只要有 BOM'\r\n".encode("utf-8"))
        bad_ps1 = tmp / "bad.ps1"
        bad_ps1.write_bytes("Write-Host '没有 BOM'\r\n".encode("utf-8"))

        cases.append(("正例 .cmd 纯 ASCII ⇒ 不许红", not check_file(ok_cmd)))
        got = check_file(bad_cmd)
        cases.append(("负例 .cmd 含中文 ⇒ 必须红", bool(got)))
        cases.append(("负例 .cmd 报的行号 = 3", bool(got) and ": 3:" in got[0]))
        cases.append(("正例 .ps1 带 BOM ⇒ 不许红", not check_file(ok_ps1)))
        cases.append(("负例 .ps1 无 BOM ⇒ 必须红", bool(check_file(bad_ps1))))

        print("== check_script_encoding --self-test ==")
        bad_n = 0
        for title, ok in cases:
            bad_n += 0 if ok else 1
            print("  %s  %s" % ("OK  " if ok else "**不符合!**", title))
        print("==== %d 个场景，%d 个不符合 ====" % (len(cases), bad_n))
        return 0 if bad_n == 0 else 1
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


def main(argv) -> int:
    args = [a for a in argv[1:] if not a.startswith("-")]
    if "--self-test" in argv[1:]:
        return self_test()
    if args:
        bad, n, ncmd, nps = scan(args)
    else:
        bad, n, ncmd, nps = scan(tracked_files())
    for x in bad:
        print("FAIL " + x)
    if bad:
        print("==== check_script_encoding：%d 个文件违规 / 共扫 %d 个 ====" % (len(bad), n))
        return 1
    print("OK %d files (.cmd/.bat %d, .ps1 %d)" % (n, ncmd, nps))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))

#!/usr/bin/env python3
"""SMART 周期触发的**运行期证据**校验器（裁定 R2 的充分性面）。

为什么需要（GATE-ROSTER §2.27）：`ruling_gates` 的 R2 只能静态证明「poll 与周期调度在同一函数体」，
证不出「真的按周期跑起来」。而在 Windows 宿主上跑不了 Linux 驱动（用的是 schedule_delayed_work），
所以 R2 的充分性只能靠**外部 Linux 运行期证据**。

本脚本的职责：把那份证据按**可核对的四要素**验一遍，而不是“看到日志就当过”。

四要素（缺一即 FAIL）：
  ① 原始日志：≥3 次 poll，且时间戳单调、间隔可算
  ② 周期性：相邻间隔落在 [0.5, 2.0] × 标称周期（标称 = **取证时用的模块参数** smart_poll_ms）。
     默认 60000 ms（历史那份证据就是 60000）；驱动默认自 2026-12-16 起改为 300000 ms
     （30 的 STFS_ST_SMART_DEFAULT_POLL_INTERVAL_MS，见 linux-driver/stfs_linux.h）⇒
     若按**默认周期**取证，请显式加 `--nominal-ms 300000`，否则本校验器按 60 s 判，会误红。
  ③ 身份：meta 里给出模块 sha256 与源码 commit；commit 必须匹配本仓某个提交前缀
  ④ 可复现：meta 里给出复现命令（steps= 非空）

用法：
  python verify/smart_periodic_evidence.py <log> [--meta <file>]
  python verify/smart_periodic_evidence.py --self-test

meta 文件格式（key=value，一行一条，`#` 开头为注释）：
  module_sha256=<64 hex>
  kernel=<uname -r 原文>
  commit=<本仓 git 提交，≥7 位>
  steps=<复现命令序列，可多行用 \n 转义>
"""

from __future__ import annotations

import argparse
import hashlib
import re
import subprocess
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
# 标称周期只用于②的容差带。默认值 = 2026-11-14 那份历史证据用的模块参数（60000 ms）；
# 驱动默认已改为 300000 ms（30 的口径），跑默认周期取证时用 --nominal-ms 覆盖。
NOMINAL_MS = 60000.0
INTERVAL_LO = 0.5             # 允许的间隔系数下界（容忍调度抖动与聚合）
INTERVAL_HI = 2.0
MIN_POLLS = 3                 # ≥3 次才看得出“周期”

# dmesg 默认形态：`[12345.678901] stfs ... smart_poll ...`；journalctl 形态：`Nov 14 10:00:01 host kernel: ...`
RE_DMESG_TS = re.compile(r"^\[\s*(\d+\.\d+)\]")
RE_JOURNAL_TS = re.compile(r"^([A-Z][a-z]{2}\s+\d{1,2}\s+\d{2}:\d{2}:\d{2})")
# poll 的“足迹”：允许两种实现写法（当前直连 stfs_st_smart_poll；收口后走 api->smart_poll）
RE_POLL = re.compile(r"smart_poll|SMART\s*不可用|smart 周期", re.IGNORECASE)


def _polls_from_dmesg(text: str) -> list[float]:
    ts = []
    for line in text.splitlines():
        m = RE_DMESG_TS.match(line)
        if not m:
            continue
        if RE_POLL.search(line):
            ts.append(float(m.group(1)))
    return ts


def _polls_from_journal(text: str) -> list[float]:
    """journalctl 只有墙钟时间，没有 uptime 秒数 ⇒ 用相邻时间差（秒）算间隔。"""
    import datetime as _dt
    ts = []
    for line in text.splitlines():
        m = RE_JOURNAL_TS.match(line)
        if not m or not RE_POLL.search(line):
            continue
        try:
            d = _dt.datetime.strptime("2026 " + m.group(1), "%Y %b %d %H:%M:%S")
        except ValueError:
            continue
        ts.append(d.timestamp())
    return ts


def read_meta(path: Path | None) -> dict[str, str]:
    if path is None:
        return {}
    meta: dict[str, str] = {}
    for line in path.read_text(encoding="utf-8", errors="replace").splitlines():
        line = line.strip()
        if not line or line.startswith("#") or "=" not in line:
            continue
        k, v = line.split("=", 1)
        meta[k.strip()] = v.strip()
    return meta


def commit_known(commit: str) -> bool:
    if not re.fullmatch(r"[0-9a-f]{7,40}", commit):
        return False
    try:
        r = subprocess.run(["git", "-C", str(REPO), "cat-file", "-e", commit + "^{commit}"],
                           capture_output=True, timeout=60)
    except Exception:
        return False
    return r.returncode == 0


def verify(log_text: str, meta: dict[str, str],
           nominal_ms: float = NOMINAL_MS) -> tuple[bool, str]:
    polls = _polls_from_dmesg(log_text)
    kind = "dmesg"
    if len(polls) < MIN_POLLS:
        polls = _polls_from_journal(log_text)
        kind = "journal"
    if len(polls) < MIN_POLLS:
        return False, (f"① 不足：只认出 {len(polls)} 次 poll（要 ≥{MIN_POLLS} 次才看得出周期）"
                       f" —— 单次调用不能证明“按周期跑”")
    if any(b < a for a, b in zip(polls, polls[1:])):
        return False, "① 时间戳非单调 ⇒ 日志被拼接/编辑过，不能当证据"

    gaps = [b - a for a, b in zip(polls, polls[1:])]
    lo, hi = nominal_ms * INTERVAL_LO / 1000.0, nominal_ms * INTERVAL_HI / 1000.0
    bad = [g for g in gaps if not (lo <= g <= hi)]
    if bad:
        return False, (f"② 周期性不足：标称 {nominal_ms/1000:.0f}s，允许 [{lo:.0f}s, {hi:.0f}s]；"
                       f"实测间隔 {[round(g, 1) for g in gaps]} 有 {len(bad)} 个越界")

    sha = meta.get("module_sha256", "")
    if not re.fullmatch(r"[0-9a-f]{64}", sha):
        return False, "③ 缺模块身份：meta 的 module_sha256 必须是 64 位小写 hex（.ko 的 sha256sum）"
    commit = meta.get("commit", "")
    if not commit_known(commit):
        return False, f"③ 源码身份对不上：meta 的 commit={commit!r} 不是本仓的提交"
    if not meta.get("kernel", "").strip():
        return False, "③ 缺编译内核版本：meta 的 kernel= 为空"
    if not meta.get("steps", "").strip():
        return False, "④ 缺复现步骤：meta 的 steps= 为空（别人必须能照着重来）"

    gaps_s = ", ".join(f"{g:.1f}s" for g in gaps)
    return True, (f"OK：{len(polls)} 次 poll（{kind}），间隔 [{gaps_s}] 均在 [{lo:.0f}s,{hi:.0f}s]；"
                  f"模块 sha256={sha[:12]}…；commit={commit[:9]}；kernel={meta.get("kernel", "")[:40]}")


def self_test() -> int:
    ok_n = bad_n = 0

    def chk(cond: bool, label: str, detail: str = "") -> None:
        nonlocal ok_n, bad_n
        if cond:
            ok_n += 1
            print(f"  OK    {label}")
        else:
            bad_n += 1
            print(f"  FAIL  {label} —— {detail}")

    good_meta = {"module_sha256": "a" * 64, "kernel": "6.12.116", "commit": "HEAD", "steps": "insmod; mount; sleep 200"}
    try:
        head = subprocess.run(["git", "-C", str(REPO), "rev-parse", "--short", "HEAD"],
                              capture_output=True, text=True, timeout=60).stdout.strip()
    except Exception:
        head = ""
    good_meta["commit"] = head

    good = "\n".join(f"[{60.0*i:9.3f}] stfs: smart_poll ok" for i in range(1, 6))
    ok, ev = verify(good, good_meta)
    chk(ok, "正例：5 次 poll、间隔 60s、meta 齐全 ⇒ 绿", ev)

    one = "[60.000] stfs: smart_poll ok"
    ok, ev = verify(one, good_meta)
    chk(not ok, "① 只有 1 次 poll ⇒ 红（证不了周期）", ev)

    irregular = "\n".join(f"[{t:9.3f}] stfs: smart_poll ok" for t in (60, 61, 62, 63))
    ok, ev = verify(irregular, good_meta)
    chk(not ok, "② 间隔 1s（不是周期）⇒ 红", ev)

    ok, ev = verify(good, {**good_meta, "module_sha256": ""})
    chk(not ok, "③ 缺模块 sha256 ⇒ 红", ev)

    ok, ev = verify(good, {**good_meta, "commit": "deadbee"})
    chk(not ok, "③ commit 不是本仓提交 ⇒ 红", ev)

    ok, ev = verify(good, {**good_meta, "steps": ""})
    chk(not ok, "④ 缺复现步骤 ⇒ 红", ev)

    print(f"\n==== smart_periodic_evidence 自测：通过 {ok_n}，失败 {bad_n} ====")
    return 0 if bad_n == 0 else 1


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("log", nargs="?", help="dmesg/journalctl 原文文件")
    ap.add_argument("--meta", help="身份与复现步骤（key=value）")
    ap.add_argument("--nominal-ms", type=float, default=NOMINAL_MS,
                    help="取证时的模块参数 smart_poll_ms（默认 %.0f；驱动默认现为 300000）" % NOMINAL_MS)
    ap.add_argument("--self-test", action="store_true")
    a = ap.parse_args()
    if a.self_test:
        return self_test()
    if not a.log:
        print("需要日志文件（或用 --self-test）", file=sys.stderr)
        return 2
    p = Path(a.log)
    if not p.exists():
        print(f"日志不存在：{p}", file=sys.stderr)
        return 2
    ok, ev = verify(p.read_text(encoding="utf-8", errors="replace"),
                    read_meta(Path(a.meta) if a.meta else None), a.nominal_ms)
    print(("  OK    " if ok else "  FAIL  ") + ev)
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
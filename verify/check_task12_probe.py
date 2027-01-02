#!/usr/bin/env python3
# -*- coding: utf-8 -*-
r"""check_task12_probe.py —— task-12 探针的**判据装置**（宿主侧，不需要客机就能验判据本身）

为什么需要它（2026-12-16 收割轮 §1 task-12）：
  上一版探针（rep12.ps1）在「Get-Volume 看不到 StFS 卷」时走 NO_STFS_LETTER_SKIP_TESTS，
  用例一条没跑 —— 而报告里只留下「跳过」两个字。判据于是**没被打**，看起来却像没红。
  这个脚本把「探针不该能静默跳过」变成可执行判据：
    · 契约检查（静态）：探针源里必须有 wmic logicaldisk / fsutil fsinfo volumeinfo / cmd dir+vol
      三条找卷通道、必须有 CreateFileW 直调、**不许**出现 Get-Volume 和任何 SKIP 分支；
    · 报告判据（动态）：找不到卷 ⇒ 必须 TASK12-VOL=RED **且**三条 TRIED-P* 都在（每条方法都留读数），
      找到卷 ⇒ 五条用例必须**逐条出现且全 OK**（缺一条也算红：缺 = 没跑 = 判据没打）；
    · --selftest：用合成报告把这三种形态（绿 / 红带三方法 / 静默跳过）各喂一遍，
      证明判据在该红的时候会红 —— 这就是「变异测试」那一半。

用法：
  python verify/check_task12_probe.py --contract verify/task12_subdir_open_probe.ps1
  python verify/check_task12_probe.py --report F:\...\task12.txt
  python verify/check_task12_probe.py --selftest
退出码：0 = 判据成立（绿 / 红判得对），1 = 判据不成立（红 / 判据自己坏了），2 = 用法错
"""
import argparse
import re
import sys
from pathlib import Path

PROBE_REL = Path("verify") / "task12_subdir_open_probe.ps1"

# 五条用例 = 判据本体（少一条就是「没跑」，不是「通过」）
REQUIRED_CASES = (
    "open-existing-subdir-file",
    "create-new-subdir-file",
    "create-new-nested2-file",
    "open-subdir-as-directory-handle",
    "open-missing-file-expect-2",
)
# 找卷的三条通道（名字 → 源里必须出现的原始命令行片段）
REQUIRED_METHODS = (
    ("P1", "wmic logicaldisk"),
    ("P2", "fsutil fsinfo volumeinfo"),
    ("P3", "dir /a /b"),
)
FORBIDDEN = (
    ("Get-Volume", "用 Get-Volume 找卷：它看不到 StFS 卷（2026-12-16 现场 VOLCOUNT=7，N: 不在其中）"),
    ("SKIP_TESTS", "存在整脚本跳过分支：跳过 = 判据没打，不是通过"),
    ("NO_STFS_LETTER", "存在旧版跳过标记（NO_STFS_LETTER_SKIP_TESTS）"),
)


def strip_comments(src: str) -> str:
    """去掉 PowerShell 的行注释与块注释（<# ... #>）。

    只做判据用，不追求完整词法：行首 #、行内 " #" 之后、以及 #> 包围的块整段删掉。
    为什么需要：探针源码的注释里**必须**写清「为什么不用 Get-Volume」「旧版跳过分支是什么」，
    而那些词本身不该触发契约红 —— 判的是代码，不是解释。
    """
    out = []
    in_block = False
    for line in src.splitlines():
        s = line
        if in_block:
            if "#>" in s:
                s = s.split("#>", 1)[1]
                in_block = False
            else:
                continue
        while "<#" in s:
            head, rest = s.split("<#", 1)
            if "#>" in rest:
                s = head + rest.split("#>", 1)[1]
            else:
                s = head
                in_block = True
                break
        if not in_block:
            idx = s.find("#")
            # 只截断作为注释起点的 #（前面是行首或空白），字符串里的 # 不动
            while idx >= 0:
                if idx == 0 or s[idx - 1] in " \t;":
                    s = s[:idx]
                    break
                idx = s.find("#", idx + 1)
        out.append(s)
    return "\n".join(out)


def check_contract(path: Path) -> list:
    """静态契约：探针源必须能在这台客机上真的跑起来，且不许有静默跳过。返回问题列表。"""
    bad = []
    if not path.exists():
        return ["探针源不存在：%s" % path]
    raw = path.read_text(encoding="utf-8-sig", errors="replace")
    # 注释里会**解释**为什么不用 Get-Volume / 为什么删掉旧跳过分支 ⇒ 判据只看**去注释后的代码**。
    # （否则替一条旧错误写理由反而会让契约红，那就成了「不许写注释」的荒唐规矩。）
    txt = strip_comments(raw)
    for name, snippet in REQUIRED_METHODS:
        if snippet.lower() not in txt.lower():
            bad.append("缺找卷通道 %s（源里找不到 %r）" % (name, snippet))
    if "CreateFileW" not in txt:
        bad.append("缺 CreateFileW 直调（判据本体是 CreateFileW，不是 System.IO）")
    if "TRIED-" not in txt:
        bad.append("找不到卷时不打印 TRIED-P*（红的时候必须说清试过哪三种）")
    for token, why in FORBIDDEN:
        if token.lower() in txt.lower():
            bad.append("源里出现 %s：%s" % (token, why))
    return bad


def judge_report(text: str) -> dict:
    """把客机日志判成绿/红。**缺读数一律红**（不把「没跑」读成「没问题」）。"""
    lines = [l.rstrip() for l in text.splitlines()]
    res = {"verdict": "RED", "reasons": [], "vol": "", "cases": {}, "tried": {}}
    skip = [l for l in lines if re.search(r"(SKIP_TESTS|NO_STFS_LETTER_SKIP)", l, re.I)]
    if skip:
        res["reasons"].append("日志里有整脚本跳过标记：%r" % skip[0][:80])
    for l in lines:
        m = re.match(r"TASK12-VOL=(RED|FOUND)\s*(.*)$", l.strip())
        if m:
            res["vol"] = m.group(1)
            res["vol_detail"] = m.group(2).strip()
        m = re.match(r"TRIED-(P\d|ARG)=(.*)$", l.strip())
        if m:
            res["tried"][m.group(1)] = m.group(2).strip()
        m = re.match(r"CASE\s+(\S+)\s*\|.*result=(\w+)", l.strip())
        if m:
            res["cases"][m.group(1)] = m.group(2)
        m = re.match(r"TASK12-VERDICT=(\w+)", l.strip())
        if m:
            res["script_verdict"] = m.group(1)
    if not res["vol"]:
        res["reasons"].append("日志里没有 TASK12-VOL=（探针没写结论：崩溃/被杀/脚本没跑）")
        return res
    if res["vol"] == "RED":
        # 红也要红得可查：三条通道的读数必须都在
        for name, _ in REQUIRED_METHODS:
            if name not in res["tried"]:
                res["reasons"].append("没找到卷，但缺 TRIED-%s（这条通道试过没有、读了什么，必须留下）" % name)
        if not res["reasons"]:
            res["verdict"] = "RED-OK"
            res["reasons"].append("卷没找到，但三通道读数齐全 ⇒ 判据正确地报红（不是静默跳过）")
        return res
    # FOUND：五条用例必须逐条出现且全 OK
    missing = [c for c in REQUIRED_CASES if c not in res["cases"]]
    if missing:
        res["reasons"].append("找到卷了，但缺用例：%s（缺 = 没跑 = 判据没打）" % ", ".join(missing))
    failed = [c for c in REQUIRED_CASES if res["cases"].get(c) == "FAIL"]
    if failed:
        res["reasons"].append("用例 FAIL：%s" % ", ".join(failed))
    if res.get("script_verdict") == "RED":
        res["reasons"].append("脚本自己判 RED")
    if not res["reasons"]:
        res["verdict"] = "GREEN"
        res["reasons"].append("卷 %s，五条 CreateFileW 用例全 OK" % (res["vol_detail"] or "(未写盘符)"))
    return res


# ------------------------------------------------------------------ selftest
GREEN_REPORT = """=== task12 probe start 2026-12-16T09:00:00 ===
P1-HIT N fs=StFS label=STFS-GPT size=134217728
TRIED-P1=rows=8 hit=1 [C/ ; N/StFS/STFS-GPT/134217728]
TRIED-P2=skipped: P1 已命中（N）
TRIED-P3=skipped: 已命中（N）
TASK12-VOL=FOUND N:
CASE open-existing-subdir-file | result=OK | handle=1234 | lasterr=0
CASE create-new-subdir-file | result=OK | handle=1236 | lasterr=0
CASE create-new-nested2-file | result=OK | handle=1238 | lasterr=0
CASE open-subdir-as-directory-handle | result=OK | handle=1240 | lasterr=0
CASE open-missing-file-expect-2 | result=OK | handle=-1 | lasterr=2
TASK12-CASES fails=0
TASK12-VERDICT=GREEN
"""

RED_WITH_METHODS = """=== task12 probe start 2026-12-16T09:00:00 ===
TRIED-P1=rows=7 hit=0 [C/NTFS/Windows ; D/NTFS/Data]
TRIED-P2=letters=3 hit=0 [C=NTFS ; D=NTFS ; E=]
TRIED-P3=letters=3 hit=0 [C:dir_rc=0:vol=[Volume in drive C is Windows] ; D:dir_rc=0:vol=[Volume in drive D is Data]]
TASK12-VOL=RED
TASK12-VOLWHY=没找到 StFS 卷
"""

SILENT_SKIP = """=== task12 probe start 2026-12-16T09:00:00 ===
VOLCOUNT=7
STFSVOLCOUNT=0
NO_STFS_LETTER_SKIP_TESTS
=== rep12 end ===
"""

OLD_GETVOLUME = """=== task12 probe start ===
VOLCOUNT=7
STFSVOLCOUNT=0
TASK12-VOL=RED
"""


def selftest() -> int:
    cases = [
        ("绿报告（五条用例齐 + 卷找到）", GREEN_REPORT, "GREEN"),
        ("红报告（没找到卷，但三通道读数齐）", RED_WITH_METHODS, "RED-OK"),
        ("旧式静默跳过（rep12 那种）", SILENT_SKIP, "RED"),
        ("没找卷也没留三通道（缺读数）", OLD_GETVOLUME, "RED"),
    ]
    bad = 0
    for why, text, want in cases:
        got = judge_report(text)
        ok = (got["verdict"] == want)
        if not ok:
            bad += 1
        print("  [%s] %-34s want=%-7s got=%-7s  %s"
              % ("OK " if ok else "BAD", why, want, got["verdict"],
                 "；".join(got["reasons"])[:110]))
    # 变异：把内嵌证明改成读键 —— 这里是「把用例读数改成缺一条」
    mutated = GREEN_REPORT.replace(
        "CASE open-existing-subdir-file | result=OK | handle=1234 | lasterr=0\n", "")
    got = judge_report(mutated)
    ok = (got["verdict"] == "RED")
    if not ok:
        bad += 1
    print("  [%s] 变异：删掉判据本体那条用例             want=RED     got=%-7s %s"
          % ("OK " if ok else "BAD", got["verdict"], "；".join(got["reasons"])[:110]))
    print("SELFTEST %s (%d 项不如预期)" % ("OK" if bad == 0 else "FAIL", bad))
    return 0 if bad == 0 else 1


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--contract", default="", help="只做静态契约检查（探针源路径）")
    ap.add_argument("--report", default="", help="判一份客机日志")
    ap.add_argument("--selftest", action="store_true", help="判据自测（合成报告 + 变异）")
    a = ap.parse_args()
    if a.selftest:
        return selftest()
    if a.contract:
        p = Path(a.contract)
        bad = check_contract(p)
        if bad:
            for b in bad:
                print("  [红] " + b)
            print("CONTRACT FAIL (%d)" % len(bad))
            return 1
        print("CONTRACT OK  三条找卷通道 + CreateFileW 直调 + 无 Get-Volume / 无跳过分支")
        return 0
    if a.report:
        got = judge_report(Path(a.report).read_text(encoding="utf-8-sig", errors="replace"))
        print("verdict = %s" % got["verdict"])
        for r in got["reasons"]:
            print("  · " + r)
        if got["cases"]:
            print("  cases=%s" % got["cases"])
        if got["tried"]:
            print("  tried=%s" % sorted(got["tried"]))
        return 0 if got["verdict"] in ("GREEN", "RED-OK") else 1
    ap.print_help()
    return 2


if __name__ == "__main__":
    sys.exit(main())
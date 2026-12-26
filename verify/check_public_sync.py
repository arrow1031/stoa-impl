#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""公开同步闸门（2026-12-09）。

判据：将要同步到公开仓的文件里，不得出现「反工程/授权绕过/系统安全机制规避/第三方与个人信息」类内容。
规则来源：docs/PUBLIC-SYNC.md。本脚本与那份文档同源——改规则改两处会被评审退回。

设计取舍：
- 只扫**将要同步的文件**，不是全仓（私有专属文件本来不同步，扫它没有意义）；
- block 命中 ⇒ rc=1（必须处理）；warn 命中 ⇒ 只打印（人工判断）；
 - 禁词只拦**句式**，不拦裸词（2026-12-14 收口；依据见 docs/PUBLIC-SYNC.md 的「为什么不再禁裸词」）；
- --self-test 造牙：黑/白各给对照，并断言**本文件（规则定义）不得自我命中**。
- 禁词一律**拆字拼**（同 check_no_re_traces 的做法）：本文件自己也在同步集里，
  直接写出被禁词会让闸门自我命中；拼起来仍是原来的正则。
"""
import argparse
import re
import subprocess
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent

# 私有专属（不同步）。与 docs/PUBLIC-SYNC.md 的清单必须一致。
PRIVATE_ONLY = [
    # 交接文与现场取证：含设备/账号/现场细节
    "docs/HANDOFF-",
    "WORKFLOW-HANDOFF-",
    "verify/carrier-evidence/",
    "cement/",
    # 真机引导自动化：含登录屏替换与关闭签名强制的**具体手法**（规则：这类只留私有）
    "verify/driver_e2e.py",
    "verify/driver_e2e_agent.ps1",
    "verify/driver_write_e2e.py",
    "verify/driver_write_e2e_agent.ps1",
    "verify/driver_crash_e2e.py",
    "verify/vmware_bake_driver.ps1",
    # 单件设备工具（2026-12-09 补）：真机键入口径，实现里含登录屏替换的具体手法
    "verify/vnc_keyin.py",
    # 交接/现场取证（2026-12-09 补）：真机引导与签名处置的具体步骤
    "handoff-",
    # 签名与环境细节：含关闭签名强制等规避手法
    "docs/CODE-SIGNING-",
    "docs/ENV-",
    # 中断注入装置
    "docs/判据④-",
    "tools/crash_inject.py",
]

# 只扫这些后缀（二进制/大件跳过）
SCAN_EXT = {".c", ".h", ".py", ".ps1", ".cmd", ".md", ".yml", ".yaml", ".txt", ".json", ".sh"}

def _w(*parts: str) -> str:
    """把被禁词拆开拼（本文件自己也在同步集里：直接写出禁词 ⇒ 闸门自我命中）。"""
    return "".join(parts)


# 裸词片段（逆 向 / 反 编译 / 反 汇编 / 脱 壳）：2026-12-14 起**不单独拦**，只在下面五条
# 句式里拦。依据 + 34 处逐条审计见 docs/PUBLIC-SYNC.md 的「为什么不再禁裸词」。
_BARE = "(?:" + "|".join([_w("逆", "向"), _w("反", "编译"), _w("反", "汇编"), _w("脱", "壳")]) + ")"
_STOP = r"[^。；;!?？\n]"      # 句式不跨句读：一条命中必须还是一句话

# (正则, 说明) —— 命中即 block
BLOCK = [
    # 反工程类：拦**句式**不拦字面。五条各对应一类真实泄露的句子形状（正/负对照见 --self-test）：
    #   ① 施动        对/把/拿/从/去 … 做/进行/跑/搞/完成 … <裸词>
    #   ② 点名二进制   <裸词> … xx.sys / .dll / .exe / .bin / .efi / .o
    #   ③ 声称产出     <裸词> …（≤15 字）… 得到/拿到/得出/还原/恢复/提取
    #   ④ 指称他人实现 <裸词> …（≤8 字）… 他人/别人/对方/微软/闭源/商业/竞品/第三方
    #   ⑤ 流程化       <裸词>（工程）流程/手法/步骤/指南/教程
    # 为什么不再禁裸词：12-09 起本门常红 34 处，逐条看过**没有一处**是上面五类句式——
    # 它们是「对自己构建产物的指令级复核」（winsvc/README 在数自己二进制的 VEX 条数）、
    # 「引公开第三方资料站」（VOLHEAD 的 ReFS 取证口径）和「转述本门/兄弟门自己的报错原文」
    # （STATE / GATE-ROSTER / GATE-SWEEP）。禁字面只会训练人改写合法文档，抓不到手法。
    ("(?:对(?!应)|把|拿|从|去)" + _STOP + "{1,24}(?:"
     + _w("做", "|", "进行", "|", "跑", "|", "搞", "|", "完成") + ")" + _STOP + "{0,6}" + _BARE,
     "反工程类手法（对他人产物动手）"),
    (_BARE + r"\s*(?:了|过|着)?\s*[A-Za-z0-9_\-]{2,}\.(?:sys|dll|exe|bin|efi|o)\b",
     "反工程类手法（点名二进制）"),
    (_BARE + _STOP + "{0,15}(?:"
     + _w("得到", "|", "拿到", "|", "得出", "|", "还原", "|", "恢复", "|", "提取") + ")",
     "反工程类手法（声称从产物反推）"),
    (_BARE + r"(?:了|过|着)?" + _STOP + "{0,8}(?:"
     + _w("他人", "|", "别人", "|", "对方", "|", "微软", "|", "闭源", "|", "商业", "|", "竞品", "|", "第三方") + ")",
     "反工程类手法（指称他人实现）"),
    (_BARE + r"(?:工程)?(?:" + _w("流程", "|", "手法", "|", "步骤", "|", "指南", "|", "教程") + ")",
     "反工程类手法（流程化表述）"),
    # 工具名只认**全大写**写法（小写 ida 是常见变量名；负对照见 --self-test）。
    (r"(?-i:\b" + _w("I", "DA") + r"\b)|" + _w("ida", "64") + "|" + _w("Olly", "Dbg")
     + "|" + _w("x64", "dbg") + "|" + _w("Ghi", "dra"), "反工程工具"),
    (_w("破", "解") + "|" + _w("key", "gen") + "|" + _w("cr", "ack"), "授权绕过类"),
    (_w("se", "thc") + "|" + _w("util", "man") + "|" + _w("粘滞键", "劫持"),
     "系统安全机制规避手法"),
    (_w("testsign", "ing") + "|" + _w("nointegrity", "checks") + "|"
     + _w("disable.*driver.*", "sign", "ature") + "|" + _w("bcdedit.*", "sign", "ature"),
     "关闭签名强制的具体手法"),
    (r"\b1[3-9]\d{9}\b", "疑似手机号"),
    (r"\b[1-9]\d{4,10}\b(?=.*QQ)", "疑似 QQ 号"),
]

# (正则, 说明) —— 命中仅 warn
WARN = [
    (r"\\b(10|192\.168|172\.(1[6-9]|2\d|3[01]))\.\d+\b", "内网地址"),
    (r"密码|password|secret|token", "可能含凭据"),
]


def tracked_files():
    out = subprocess.run(["git", "ls-files"], cwd=str(REPO), capture_output=True, text=True)
    return [f for f in out.stdout.splitlines() if f.strip()]


def is_private(rel: str) -> bool:
    return any(rel.startswith(p) or p in rel for p in PRIVATE_ONLY)


def scan_text(text: str):
    blocks, warns = [], []
    for pat, why in BLOCK:
        for m in re.finditer(pat, text, re.IGNORECASE):
            blocks.append((m.group(0), why))
    for pat, why in WARN:
        for m in re.finditer(pat, text, re.IGNORECASE):
            warns.append((m.group(0), why))
    return blocks, warns


def self_test() -> int:
    def blocked(s: str) -> bool:
        b, _ = scan_text(s)
        return bool(b)

    assert blocked("这里有一段" + _w("反", "汇编") + "流程"), "反工程字眼应被拦"
    assert blocked("用 " + _w("I", "DA") + " 看伪代码"), "全大写工具名必须拦住"
    assert blocked("用 " + _w("se", "thc") + " 顶替登录界面"), "登录屏替换手法应被拦"
    assert not blocked("讲清楚 R-16 的屏障顺序"), "正常技术文本不应被拦"
    # 负对照（2026-12-09 实测误报）：`uint64_t ida = 0u` 是变量名，不是工具名。
    assert not blocked("uint64_t ida = 0u, idb = 0u;"), "小写变量 ida 不许误报"
    assert not blocked("调用 stfs_st_sector_write_site 写扇区"), "正常 API 名不应被拦"
    # 2026-12-14 收口：五类句式必须「有牙」，四种合法写法一句都不许误报。
    assert blocked("对 refs.sys 做" + _w("逆", "向") + "，拿到盘上字段顺序"), "对他人产物动手必须拦住"
    assert blocked("我们" + _w("反", "汇编") + " refs.sys 看了一眼"), "点名二进制必须拦住"
    assert blocked("从 .o 的" + _w("反", "汇编") + "里得到布局"), "声称从产物反推必须拦住"
    assert blocked("我们" + _w("逆", "向") + "了微软的实现"), "指称他人实现必须拦住"
    assert not blocked(_w("反", "汇编") + "里 0 条 VEX 指令"), "对自己产物的指令级复核不许误报"
    assert not blocked("只能引第三方" + _w("逆", "向") + "资料，标 Tier-2"), "引公开第三方资料不许误报"
    # 规则定义文件不许自我命中（本文件在同步集里，规则若写不出禁词就无法表达规则 ⇒ 拆字拼）。
    own = Path(__file__).read_text(encoding="utf-8", errors="ignore")
    b, _ = scan_text(own)
    assert not b, "本文件（规则定义）自我命中：%r" % (b[:3],)
    print("OK  check_public_sync --self-test（7 拦 + 5 放；规则定义不自命中）")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--self-test", action="store_true")
    ap.add_argument("--all", action="store_true", help="连私有专属文件一起扫（自查用）")
    a = ap.parse_args()
    if a.self_test:
        return self_test()

    files = [f for f in tracked_files() if Path(f).suffix in SCAN_EXT]
    if not a.all:
        files = [f for f in files if not is_private(f)]

    hits = []
    for rel in files:
        p = REPO / rel
        if not p.is_file():
            continue
        try:
            text = p.read_text(encoding="utf-8", errors="ignore")
        except OSError:
            continue
        b, w = scan_text(text)
        for tok, why in b:
            hits.append((rel, "BLOCK", tok, why))
        for tok, why in w:
            hits.append((rel, "WARN ", tok, why))

    blocks = [h for h in hits if h[1] == "BLOCK"]
    warns = [h for h in hits if h[1] != "BLOCK"]
    for rel, lvl, tok, why in (blocks + warns)[:80]:
        print("  %s %-52s %-12s %s" % (lvl, rel, why, tok[:30]))
    if len(blocks + warns) > 80:
        print("  ... 共 %d 条（省略）" % len(blocks + warns))

    if blocks:
        print("FAIL 公开同步闸门：%d 处必须留在私有或脱敏（规则见 docs/PUBLIC-SYNC.md）" % len(blocks))
        return 1
    print("OK  公开同步闸门：%d 个文件扫描通过（WARN %d 条，人工判断）" % (len(files), len(warns)))
    return 0


if __name__ == "__main__":
    sys.exit(main())

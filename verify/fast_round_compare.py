#!/usr/bin/env python
# -*- coding: utf-8 -*-
"""verify/fast_round_compare.py —— 两轮/两环境的"键→值"对照（QEMU ↔ VMware 通吃）。

为什么要有它：验证轮的读数散在两种形态里——
  * QEMU：report.json 的 guest_report.pos.diag_final（JSON 字典）；
  * VMware：虚拟串口 com1.log 里的 'DIAG KEY=VALUE' 文本行（驱动直接往串口打）。
手工比对 300~370 个键必漏。本工具把两种形态归一成 {键: 值}，输出同一张对照表。

纪律（这是本工具存在的理由，别削弱）：
  1. **键集合少一个就判"不可比"**。不许"少几个键但看起来都绿"。
  2. 验收键（verify 口径，见 ACCEPT）**逐个比值为准**，不同即列出。
  3. 值天然逐轮/逐环境不同的键（指针、FILETIME、计数）不参与"等价"判定，
     但**照样打印**——跨环境比较时，"哪些值不一样"正是要看的东西。
  4. 跨环境缺键**不等于**驱动没实现该键：QEMU 侧是注册表整份导出，VMware 侧是串口 DIAG，
     串口可能截断、也可能那次脚本没跑到那一步。所以缺键一律列出方向 + 采集路径提示。
  5. **验收键清单不写死**：从构建产物 .sys 抽（驱动把键名当宽字符串编进去），
     再与本次实际出现的键取交集 ⇒ "本次可比键集"。换构建不会出现"清单过期"。
  6. **MountTry=0 是一等公民结论**：那是"上游未发生（一次挂载都没发起）"，
     与"不可比/不一致"分开报（返回码 3）。此时挂载链的键本来就不会被写，
     不能拿它们的缺失去推"驱动没实现"或"采集坏了"。

用法：
  python verify/fast_round_compare.py r217 r221                 # 两轮 QEMU
  python verify/fast_round_compare.py r217 com1.log             # QEMU ↔ VMware 串口
  python verify/fast_round_compare.py com1.log com1.round2.log  # 两个 VMware 块
  python verify/fast_round_compare.py com1.log --list           # 只看文件里有哪些块
  python verify/fast_round_compare.py r217 com1.log --block B=0 --only-diff

--block <A|B>=<序号|last> 选串口日志里的第几份快照（同一文件会被多次追加，
脚本每跑一遍就追加一块 '=== STFS VMWARE DIAG <时间> ==='）。
**注意**：块序号才是唯一的，时间戳会重（实测同一秒下有一块 0 键、一块 61 键）。
返回码：0 = 可比（键集合一致）且无验收键差异；1 = 不可比或验收键/判据块有差异；
        2 = 用法/输入错误；3 = **上游未发生**（MountTry=0，一次挂载都没发起）；
        4 = **挂载状态未采集**（构建里有 MountTry，但这一轮的 dump 没写出它）。
"""
from __future__ import annotations

import argparse
import json
import re
import sys
from pathlib import Path

ROOT = Path(r"F:\Workspace\_vprobe")

# ---- 验收键：**从构建二进制推导**，不再写死 ----
#
# 为什么改（2026-11-27，lead 定位）：写死清单会过期。原清单是 r217 那一版手工整理的 17 个，
# 构建一换（j143→j144 多了 10 个键）清单就跟不上；更糟的是"清单里的键这轮没出现"
# 会被误读成"采集缺失"，其实多数时候是**上游没发生**（MountTry=0 ⇒ 挂载链根本没走
# ⇒ 挂载链那些键自然一个都不会写）。所以：
#   ① 键名从产物 .sys 里抽（驱动把 DIAG 键名当宽字符串编进去）；
#   ② 再与实际出现在 DIAG/JSON 里的键取交集 ⇒ 得到"本次可比的键集"；
#   ③ 构建里根本没有的键，不参与验收（否则永远缺）。
KEYPAT = re.compile(r"^(Cap|Rd|Io|MV|Lvl|If|Via|Mount|Ledger)[A-Za-z0-9_]*$")


def utf16_strings(data: bytes, minlen: int = 4):
    """抠出二进制里的 UTF-16LE 可打印串。

    不用外部 strings.exe -el：本机是 MSYS/PowerShell 混着用，strings 不一定在 PATH 上，
    且 -el 的具体行为各版本有差。这段实现等价、零依赖。
    DIAG 键名在驱动里是宽字符串（注册表值名）；ASCII 侧命中的是导入符号
    （IoCreateDevice 之类），那是噪声，所以只取 UTF-16。
    """
    out, cur, i, n = [], [], 0, len(data)
    while i + 1 < n:
        lo, hi = data[i], data[i + 1]
        if hi == 0 and 32 <= lo < 127:
            cur.append(chr(lo))
            i += 2
            continue
        if len(cur) >= minlen:
            out.append("".join(cur))
        cur = []
        i += 2
    if len(cur) >= minlen:
        out.append("".join(cur))
    return out


def keys_from_binary(path) -> set:
    """从 .sys 里抽出"像验收键"的名字（按 KEYPAT 过滤）。"""
    data = Path(path).read_bytes()
    return {s for s in utf16_strings(data) if KEYPAT.match(s)}


# 内置兜底清单：**只在找不到构建产物时**用，且会大声提示"这是兜底，可能过期"。
ACCEPT = [
    "LedgerParseRc", "Mounted", "MVExit",
    "RdW1", "RdW2",
    "IoFill4", "IoAfterCall4", "IoBounce4",
    "Lvl0First4", "Lvl1First4", "Lvl2First4", "Lvl3First4",
    "IfEnumRc", "IfEnumN", "IfHitLba",
    "ViaDiskSet", "ViaDiskFirst4",
]

# QEMU 轮次 POS 下另外几块进判据的读数（只在两侧都是 QEMU 轮时才比）
POS_BLOCKS = ["disks", "parts", "volfs_early", "enum_storage_volume", "vol_guid_ours",
              "drv_steps", "drvdiag_raw_p8", "drvdiag_raw_p10", "drvdiag_raw_end"]

# 值天然逐轮不同的键：只打印，不判等价。名字命中即算。
VOLATILE_NAME = re.compile(
    r"^(A\d+|Rv\w+|IoBuf\w*|IoSent|.*(Va|Ptr|Addr|Obj|Hex)\w*|"
    r"(Diag|Fsd)Boot(Sec)?|Deep(BuildTag|Deferred)|Cre(Da|St)|WorkerRuns|Uptime|Tick)$")

BLOCK_HDR = re.compile(r"^===\s*STFS VMWARE DIAG\s+(.*?)\s*===\s*$")
BLOCK_END = re.compile(r"^===\s*END\s*===\s*$")


class Side:
    """一侧读数：kind 决定它从哪来，kv 是归一后的 {键: 值字符串}。"""

    def __init__(self, spec: str, kind: str, label: str):
        self.spec = spec
        self.kind = kind          # "qemu" | "vmware"
        self.label = label
        self.kv: dict[str, str] = {}
        self.meta: dict = {}
        self.notes: list[str] = []

    def __repr__(self):
        return "<%s %s n=%d>" % (self.kind, self.label, len(self.kv))


# ---------------------------------------------------------------- 串口日志


def parse_vmware_blocks(path: Path) -> list[dict]:
    """把 com1.log 切成若干块快照。每块 = 一次 '=== STFS VMWARE DIAG <ts> ===' 起的追加段。"""
    blocks: list[dict] = []
    cur = None
    with path.open("r", encoding="utf-8", errors="replace") as fh:
        for lineno, ln in enumerate(fh, 1):
            ln = ln.rstrip("\r\n")
            m = BLOCK_HDR.match(ln)
            if m:
                cur = {"ts": m.group(1), "start": lineno, "end": None,
                       "diag": [], "sections": []}
                blocks.append(cur)
                continue
            if cur is None:
                continue
            if BLOCK_END.match(ln):
                cur["end"] = lineno
                continue
            if ln.startswith("--- ") and ln.rstrip().endswith(" ---"):
                cur["sections"].append(ln.strip("- ").strip())
                continue
            if ln.startswith("DIAG ") and "=" in ln[5:]:
                k, v = ln[5:].split("=", 1)
                cur["diag"].append((k.strip(), v))
    return blocks


def pick_block(blocks: list[dict], sel: str) -> tuple[dict | None, list[str]]:
    """按 last 或序号选块；返回 (块, 备注)。默认 last = 最后一个"有 DIAG 行"的块。"""
    notes: list[str] = []
    if not blocks:
        return None, ["文件里没有 '=== STFS VMWARE DIAG ... ===' 块"]
    if sel in ("", "last"):
        cand = [b for b in blocks if b["diag"]]
        if not cand:
            return blocks[-1], ["所有块都没有 DIAG 行"]
        blk = cand[-1]
        if blk["end"] is None:
            notes.append(
                "选中的是最后一块且**没有 '=== END ==='** ⇒ 可能正在写、或串口截断；"
                "如怀疑截断，用 --block B=<更早的序号> 换一块")
        idx = blocks.index(blk)
        if idx != len(blocks) - 1:
            notes.append("最后一块没有 DIAG 行（多半是刚起的头），已回退到第 %d 块（0 基）" % idx)
        return blk, notes
    try:
        idx = int(sel)
    except ValueError:
        hits = [b for b in blocks if b["ts"].strip() == sel.strip()]
        if len(hits) == 1:
            return hits[0], notes
        if not hits:
            return None, ["没有时间戳为 %r 的块" % sel]
        notes.append("时间戳 %r 命中 %d 块（会重），取第一块；建议改用序号" % (sel, len(hits)))
        return hits[0], notes
    if not (0 <= idx < len(blocks)):
        return None, ["块序号 %d 越界（共 %d 块，0 基）" % (idx, len(blocks))]
    return blocks[idx], notes


def load_side(spec: str, block_sel: str) -> Side:
    p = Path(spec)

    if not p.exists() and re.fullmatch(r"r[\w.\-]+", spec):
        cand = ROOT / (spec + "_report") / "report.json"
        if cand.is_file():
            p = cand

    if not p.exists():
        raise SystemExit("找不到输入 %r（也不是 _vprobe/<名字>_report/report.json）" % spec)

    head = ""
    try:
        with p.open("rb") as fh:
            head = fh.read(4096).decode("utf-8", "replace")
    except OSError as e:
        raise SystemExit("读不了 %s：%s" % (p, e))

    if head.lstrip()[:1] in "{[":
        try:
            j = json.loads(p.read_text(encoding="utf-8", errors="replace"))
        except Exception as e:
            raise SystemExit("%s 不是合法 JSON：%s" % (p, e))
        if "guest_report" in j:
            side = Side(str(p), "qemu", p.parent.name)
            gr = j.get("guest_report") or {}
            pos = gr.get("pos") or {}
            side.kv = {k: _s(v) for k, v in (pos.get("diag_final") or {}).items()}
            side.meta = {"green": j.get("green"), "red": j.get("red"),
                         "when": j.get("when"), "pos": pos, "json": j,
                         "report_dir": p.parent}
            if not side.kv:
                side.notes.append("report.json 里 guest_report.pos.diag_final 为空")
            return side
        pos = j.get("pos") or {}
        side = Side(str(p), "qemu", p.name)
        side.kv = {k: _s(v) for k, v in (pos.get("diag_final") or {}).items()}
        side.meta = {"pos": pos, "json": j}
        return side

    blocks = parse_vmware_blocks(p)
    if not blocks:
        raise SystemExit(
            "%s 既不是 JSON 也没有 '=== STFS VMWARE DIAG ... ===' 块 ⇒ 认不出形态" % p)
    blk, notes = pick_block(blocks, block_sel)
    if blk is None:
        raise SystemExit("；".join(notes))
    side = Side(str(p), "vmware", p.name)
    seen: dict[str, str] = {}
    dups = 0
    for k, v in blk["diag"]:
        if k in seen and seen[k] != v:
            dups += 1
        seen[k] = v
    side.kv = seen
    idx = blocks.index(blk)
    side.meta = {"blocks": len(blocks), "index": idx, "ts": blk["ts"],
                 "ended": blk["end"] is not None, "sections": blk["sections"]}
    side.notes = notes
    if dups:
        side.notes.append("块内同键不同值 %d 处（已取最后一次）" % dups)
    if blk["end"] is None:
        side.notes.append("该块无 '=== END ==='：可能未写完/串口截断")
    return side


def _s(v) -> str:
    if isinstance(v, bool):
        return "True" if v else "False"
    if v is None:
        return ""
    if isinstance(v, (dict, list)):
        return json.dumps(v, ensure_ascii=False, sort_keys=True)
    return str(v)


# ---------------------------------------------------------------- 比较


def _as_int(s: str):
    s = (s or "").strip()
    if not s:
        return None
    try:
        if re.fullmatch(r"-?\d+", s):
            return int(s)
        if re.fullmatch(r"0[xX][0-9a-fA-F]+", s):
            return int(s, 16)
        if re.fullmatch(r"[0-9a-fA-F]{8}", s) and re.search(r"[a-fA-F]", s):
            return int(s, 16)          # 驱动常把 32 位值打成裸 hex
    except ValueError:
        return None
    return None


def same_value(va: str, vb: str) -> tuple[bool, str]:
    """两值是否"其实是同一个值"。返回 (是否相同, 说明)。

    为什么必须做：同一个 32 位值在两套采集路径上写法不同 ——
    QEMU 侧走注册表 JSON（有符号 int，-1），VMware 侧是驱动直接打串口的文本
    （无符号 4294967295）。不做规整的话，跨环境比对会冒出几十个**假差异**，
    而"假差异"比漏比更糟：它会让人去追一个不存在的问题。
    """
    if va == vb:
        return True, ""
    a, b = (va or "").strip(), (vb or "").strip()
    if a.lower() == b.lower():
        return True, "仅大小写不同"
    ia, ib = _as_int(a), _as_int(b)
    if ia is not None and ib is not None:
        if ia == ib:
            return True, "数值相同（进制/前导零不同）"
        for bits in (32, 64):
            mod = 1 << bits
            if (ia % mod) == (ib % mod):
                return True, "同一 %d 位值的符号表示不同（%s vs %s）" % (bits, a, b)
    return False, ""


def resolve_accept(explicit: str, from_paths: list, sides) -> tuple[list, str, list]:
    """决定"本次验收键集"：来源优先级 显式键名 > 显式产物 > 自动找产物 > 内置兜底。

    返回 (键名列表, 来源说明, 提示列表)。
    """
    notes = []
    if explicit:
        ks = [k.strip() for k in explicit.split(",") if k.strip()]
        return ks, "命令行 --accept-keys（%d 个）" % len(ks), notes, False

    cand_paths = [Path(x) for x in from_paths]
    if not cand_paths:
        for s in sides:
            rd = (s.meta or {}).get("report_dir")
            if rd:
                c = Path(rd) / "work" / "serve" / "stfs.sys"
                if c.is_file():
                    cand_paths.append(c)
    ks: set = set()
    used = []
    for c in cand_paths:
        if not c.is_file():
            notes.append("找不到构建产物 %s（跳过）" % c)
            continue
        got = keys_from_binary(c)
        ks |= got
        used.append("%s(%d)" % (c.name + "@" + c.parent.name, len(got)))
        notes.append("从 %s 抽出 %d 个候选验收键" % (c, len(got)))
    if ks:
        return sorted(ks), "构建二进制（%s）" % ", ".join(used), notes, True
    notes.append("**没有可用的构建产物 ⇒ 回退到内置兜底清单（可能已过期，换过构建请给 --accept-from）**")
    return list(ACCEPT), "内置兜底清单（%d 个，可能过期）" % len(ACCEPT), notes, False


def detect_mounttry(sides) -> tuple[str, str]:
    """看 MountTry 判断"上游到底有没有发起过挂载"。

    为什么要单列：MountTry=0 时挂载链上的键（MVExit/IoFill4/Lvl*First4/IfEnum* 等）
    **一个都不会被写**。那是"驱动还没被叫起来干活"，不是"环境坏了"、更不是"驱动少了这些键"。
    把这两种情况混在一张判"不可比"的表里，读的人第一反应会是去查环境，方向就错了。
    """
    vals = []
    for s in sides:
        if "MountTry" in (s.kv or {}):
            vals.append((s.label, str(s.kv["MountTry"]).strip()))
    if not vals:
        return "unknown", "两侧都没有 MountTry 键 ⇒ 无法判断挂载是否被发起"
    def _num(v):
        try:
            return int(str(v).strip())
        except ValueError:
            return None
    nums = [(_num(v), lab, v) for lab, v in vals]
    if len({n for n, _, _ in nums}) > 1:
        return "conflict", "MountTry 两侧不同：%s" % ", ".join("%s=%s" % (l, v) for l, v in vals)
    n, lab, raw = nums[0]
    if n == 0:
        return "zero", "MountTry=0（%s）⇒ **上游未发生：一次挂载尝试都没发起**" % ", ".join(
            "%s=%s" % (l, v) for l, v in vals)
    return "nonzero", "MountTry=%s ⇒ 挂载确被发起过" % ", ".join(v for _, v in vals)


def is_volatile(key: str, va: str, vb: str) -> bool:
    """值天然逐轮不同？先看键名，再看形态（指针/FILETIME）。"""
    if VOLATILE_NAME.match(key):
        return True
    pat = re.compile(r"\b(obj|ptr)=ffff|t=1\d{17}")
    return bool(pat.search(va) or pat.search(vb))


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(
        description="跨形态（QEMU JSON ↔ VMware 串口 DIAG）键→值对照；缺键即判不可比。")
    ap.add_argument("a", help="左侧：rNNN | report.json | guest-drv-e2e | com1.log")
    ap.add_argument("b", nargs="?", help="右侧：同上")
    ap.add_argument("--block", action="append", default=[], metavar="A|B=序号|last",
                    help="串口日志选哪一块快照（默认 last）")
    ap.add_argument("--list", action="store_true", help="只列出串口日志里的块，不做比较")
    ap.add_argument("--only-diff", action="store_true", help="对照表只打印有差异/缺失的行")
    ap.add_argument("--hide-missing", action="store_true",
                    help="对照表只打两侧都有的键的差异（缺键仍在上方键集合摘要与判定里，不隐藏）")
    ap.add_argument("--accept-from", action="append", default=[], metavar="PATH",
                    help="从构建产物 .sys 抽验收键名（可给多次）；默认自动找 <report-dir>/work/serve/stfs.sys")
    ap.add_argument("--accept-keys", default="", metavar="K1,K2,...",
                    help="直接指定验收键名（优先于 --accept-from）")
    ap.add_argument("--accept-list", action="store_true",
                    help="只把'本次验收键集'列出来（构建有 ∩ 本次出现过），不做比较")
    ap.add_argument("--max-rows", type=int, default=200, help="差异表最多打印多少行（默认 200）")
    ap.add_argument("--strict", action="store_true",
                    help="把非验收键的值差异也算失败（默认只打印、不判失败）")
    args = ap.parse_args(argv)

    sel = {"A": "last", "B": "last"}
    for item in args.block:
        if "=" not in item:
            ap.error("--block 需要形如 A=2 或 B=last")
        k, v = item.split("=", 1)
        k = k.strip().upper()
        if k not in ("A", "B"):
            ap.error("--block 的侧别只能是 A 或 B")
        sel[k] = v.strip()

    if args.list:
        for tag, spec in (("A", args.a), ("B", args.b)):
            if spec is None:
                continue
            p = Path(spec)
            if not p.exists() and re.fullmatch(r"r[\w.\-]+", spec):
                p = ROOT / (spec + "_report") / "report.json"
            if not p.is_file():
                print("%s: 找不到 %r" % (tag, spec))
                continue
            with p.open("rb") as fh:
                if fh.read(1) in (b"{", b"["):
                    print("%s: %s 是 JSON（不分块）" % (tag, p.name))
                    continue
            blocks = parse_vmware_blocks(p)
            print("%s: %s 共 %d 块" % (tag, p.name, len(blocks)))
            for i, blk in enumerate(blocks):
                print("   [%d] ts=%-20s DIAG=%-4d ended=%-5s sections=%s"
                      % (i, blk["ts"], len(blk["diag"]), blk["end"] is not None,
                         ",".join(blk["sections"][:4])))
        return 0

    if args.b is None:
        ap.error("需要两个输入（或用 --list 只看块）")

    A = load_side(args.a, sel["A"])
    B = load_side(args.b, sel["B"])

    print("=" * 78)
    for tag, s in (("A", A), ("B", B)):
        extra = ""
        if s.kind == "qemu":
            j = s.meta.get("json") or {}
            if j.get("green") is not None:
                extra = "  green=%s red=%s when=%s" % (j.get("green"), j.get("red"), j.get("when"))
        else:
            extra = ("  块[%d] ts=%s ended=%s"
                     % (s.meta.get("index"), s.meta.get("ts"), s.meta.get("ended")))
        print("%s: %-9s %-34s 键=%d%s" % (tag, s.kind, s.label[:34], len(s.kv), extra))
    for tag, s in (("A", A), ("B", B)):
        for n in s.notes:
            print("   [%s 提示] %s" % (tag, n))
    print("=" * 78)

    # --accept-list：只报"本次验收键集"，不做比较（要放在对照表之前，否则会先打一整张表）
    if args.accept_list:
        accept_set0, accept_src0, accept_notes0, _ = resolve_accept(
            args.accept_keys, args.accept_from, [A, B])
        present0 = set(A.kv) | set(B.kv)
        cmp0 = [k for k in accept_set0 if k in present0]
        print("验收键来源：%s" % accept_src0)
        for n in accept_notes0:
            print("   · %s" % n)
        print("构建里 %d 个 / 本次实际出现 %d 个：" % (len(accept_set0), len(cmp0)))
        for k in cmp0:
            print("   %s" % k)
        absent0 = [k for k in accept_set0 if k not in present0]
        if absent0:
            print("构建里有但本次两侧都没出现（%d）：%s" % (len(absent0), _clip(absent0, 20)))
        return 0

    ka, kb = set(A.kv), set(B.kv)
    miss_a, miss_b = sorted(kb - ka), sorted(ka - kb)
    both = sorted(ka & kb)

    print("键集合：A=%d  B=%d  交集=%d" % (len(ka), len(kb), len(both)))
    if miss_a:
        print("  **A 缺 %d 个**（B 有 A 没有）：%s" % (len(miss_a), _clip(miss_a)))
    if miss_b:
        print("  **B 缺 %d 个**（A 有 B 没有）：%s" % (len(miss_b), _clip(miss_b)))
    if not miss_a and not miss_b:
        print("  键集合完全一致（缺 0 个）")
    if (A.kind != B.kind) and (miss_a or miss_b):
        print("  注：跨环境缺键**不等于**驱动没实现——两边采集路径不同：")
        print("      QEMU 侧 = 注册表整份导出；VMware 侧 = 驱动直接打串口（可能截断/那次没跑到那步）。")
        print("      要区分'没实现'和'没采到'，请在**同一环境**里再比一次，或用 --block 换一块。")

    rows = []
    n_norm = 0
    for k in both:
        va, vb = A.kv[k], B.kv[k]
        eq, why = same_value(va, vb)
        if eq:
            if why:
                n_norm += 1
            if not args.only_diff:
                rows.append((k, va, vb, "同" if not why else "同≈", False))
        else:
            rows.append((k, va, vb, "异", is_volatile(k, va, vb)))
    if not args.hide_missing:
        for k in miss_b:
            rows.append((k, A.kv[k], "<缺>", "缺(B)", False))
        for k in miss_a:
            rows.append((k, "<缺>", B.kv[k], "缺(A)", False))

    shown = [r for r in rows if (not args.only_diff) or r[3] != "同"]
    n_diff = sum(1 for r in rows if r[3] == "异")
    n_vol = sum(1 for r in rows if r[3] == "异" and r[4])
    print()
    print("对照表（%d 行%s）：" % (min(len(shown), args.max_rows),
                              "，值不同 %d 个（其中天然易变 %d）" % (n_diff, n_vol) if n_diff else ""))
    if shown:
        w = min(max(len(r[0]) for r in shown), 28)
        print("  %-*s | %-30s | %-30s | %s" % (w, "键", "A", "B", "判定"))
        print("  " + "-" * (w + 70))
        for k, va, vb, tag, vol in shown[:args.max_rows]:
            mark = tag + ("*" if (tag == "异" and vol) else "")
            print("  %-*s | %-30s | %-30s | %s"
                  % (w, k[:w], _clip1(va, 30), _clip1(vb, 30), mark))
        if len(shown) > args.max_rows:
            print("  …还有 %d 行未打印（用 --max-rows 放大）" % (len(shown) - args.max_rows))
        if n_vol:
            print("  '异*' = 值不同但属天然易变（指针/FILETIME/计数），不作为等价判据。")
        if n_norm:
            print("  '同≈' = 字面不同但实为同一值（如 -1 vs 4294967295、进制/大小写不同），已规整。")
    else:
        print("  （无差异）")

    # ---- 验收键集：从构建推导，再与本次实际出现的键取交集 ----
    accept_set, accept_src, accept_notes, accept_from_bin = resolve_accept(
        args.accept_keys, args.accept_from, [A, B])
    present = set(A.kv) | set(B.kv)
    accept_cmp = [k for k in accept_set if k in present]
    accept_absent = [k for k in accept_set if k not in present]

    print()
    print("验收键来源：%s" % accept_src)
    if accept_notes:
        for n in accept_notes:
            print("   · %s" % n)
    print("  构建里 %d 个 / 本次实际出现 %d 个 ⇒ **本次可比 %d 个**"
          % (len(accept_set), len(accept_cmp), len(accept_cmp)))
    if accept_absent:
        print("  构建里有、但本次两侧都没出现 %d 个：%s"
              % (len(accept_absent), _clip(accept_absent, 10)))

    print()
    print("验收键（逐个比）：")
    # 分两类，别混：
    #   bad_accept    = 两侧**不一致**（一侧有一侧没有，或值不同）⇒ A/B 差异
    #   absent_accept = 两侧都没有 ⇒ 不是 A/B 差异，是"键没被写出来"
    #                   （MountTry=0 时这是**预期内的**，见下面的上游判定）
    bad_accept = []
    absent_accept = []
    for k in accept_cmp:
        va, vb = A.kv.get(k), B.kv.get(k)
        if va is None and vb is None:
            print("   %-16s 两边都缺（本轮采集未覆盖）" % k)
            absent_accept.append(k)
        elif va is None:
            print("   %-16s A 缺 / B=%-12s" % (k, _clip1(vb, 12)))
            bad_accept.append(k)
        elif vb is None:
            print("   %-16s A=%-12s / B 缺" % (k, _clip1(va, 12)))
            bad_accept.append(k)
        elif not same_value(va, vb)[0]:
            print("   %-16s %-12s -> %-12s  **不同**" % (k, _clip1(va, 12), _clip1(vb, 12)))
            bad_accept.append(k)
        elif same_value(va, vb)[1]:
            print("   %-16s %-12s ≈ %-12s（%s）"
                  % (k, _clip1(va, 12), _clip1(vb, 12), same_value(va, vb)[1]))
        else:
            print("   %-16s %s" % (k, _clip1(va, 20)))
    if not accept_cmp:
        print("   （本次可比验收键为 0：构建没抽到键名或两侧都没写过 —— 见上面的来源说明）")

    pos_diff = 0
    if A.kind == "qemu" and B.kind == "qemu":
        pa, pb = A.meta.get("pos") or {}, B.meta.get("pos") or {}
        print()
        print("POS 判据块（整块 JSON 比）：")
        for blk in POS_BLOCKS:
            va, vb = pa.get(blk), pb.get(blk)
            if va == vb:
                print("   OK   %-22s 相同" % blk)
            else:
                pos_diff += 1
                print("   DIFF %-22s %s -> %s" % (blk, _clip1(_s(va), 34), _clip1(_s(vb), 34)))

    # ---- 上游状态：MountTry 是"挂载到底有没有被发起"的一等公民判据 ----
    mt_status, mt_detail = detect_mounttry([A, B])
    # "MountTry 在构建里存在、但本次两侧都没写" ⇒ 这一轮的 dump 没覆盖挂载状态。
    # 这和 MountTry=0 是两件事：0 是"发了 0 次尝试"，缺键是"没采到"。混为一谈就会把
    # "这一块回答不了挂载问题"读成"驱动没发起挂载"。
    mt_not_collected = (mt_status == "unknown") and accept_from_bin and ("MountTry" in set(accept_set))
    print()
    print("上游状态：%s" % mt_detail)
    if mt_not_collected:
        print("  ⇒ 构建里有 MountTry，但**本次两侧都没写出它** ⇒ 这一轮的采集没覆盖挂载状态。")
        print("     这份读数回答不了'挂载有没有被发起/成败如何'，别拿它下挂载结论。")
    # 介质指纹：跨环境时 RdLba / CapacitySectorsLo 的差异**多半只是介质不同**，
    # 不先亮出来就会被当成驱动回归去追（跨环境比对最容易踩的坑）。
    _media_keys = ("CapacitySectorsLo", "SectorSize", "ClusterSize", "ClusterCountLo")
    if A.kind != B.kind:
        rows_m = ["%s: A=%s B=%s" % (k, A.kv.get(k, "<缺>"), B.kv.get(k, "<缺>"))
                  for k in _media_keys if (k in A.kv or k in B.kv)]
        if rows_m:
            print("介质指纹（跨环境先看这条）：%s" % " | ".join(rows_m))
            diffk = [k for k in _media_keys
                     if A.kv.get(k) is not None and B.kv.get(k) is not None
                     and not same_value(A.kv[k], B.kv[k])[0]]
            if diffk:
                print("  ⇒ %s 两侧不同：**先确认两边用的是不是同一块介质/同一几何**；"
                      % ", ".join(diffk))
                print("     不同的话 RdLba / CapacitySectorsLo 这类读数本来就会不同，那不是驱动回归。")

    # 挂载结果硬读数：把"两侧一致"和"挂上了没有"彻底分开。
    # 因为"可比且一致"只说明两边读到同一个值；那个值可能是 Mounted=0 / MountFail=1。
    _mo = [(s.label, s.kv["Mounted"]) for s in (A, B) if "Mounted" in s.kv]
    _mf = [(s.label, s.kv["MountFail"]) for s in (A, B) if "MountFail" in s.kv]
    _lp = [(s.label, s.kv["LedgerParseRc"]) for s in (A, B) if "LedgerParseRc" in s.kv]
    if _mo or _mf or _lp:
        print("挂载结果（硬读数，与'一致与否'是两件事）：%s%s%s"
              % ("  Mounted=" + ",".join(v for _, v in _mo) if _mo else "",
                 "  MountFail=" + ",".join(v for _, v in _mf) if _mf else "",
                 "  LedgerParseRc=" + ",".join(v for _, v in _lp) if _lp else ""))
        if _mo and all(str(v).strip() == "0" for _, v in _mo):
            print("  ⇒ Mounted=0：**没挂上**。'可比且一致'只表示两侧读到同一个值，不代表挂载成功。")

    if mt_status == "zero":
        print("  ⇒ 本轮**不许**把'键缺失'推成'驱动没实现'或'采集坏了'：挂载一次都没发起，")
        print("     挂载链上的键（MVExit / IoFill4 / Lvl*First4 / IfEnum* / ViaDisk* …）")
        print("     本来就一个都不会被写。先后顺序是：让 MountTry>0，这些键才有讨论的前提。")

    print()
    comparable = not miss_a and not miss_b
    strict_fail = args.strict and (n_diff > n_vol or bool(absent_accept))
    if absent_accept:
        print("注意：有 %d 个验收键**两侧都没有**（%s…）—— 这是采集没覆盖，不是 A/B 差异；"
              "但读数不完整，--strict 下算失败。"
              % (len(absent_accept), ", ".join(absent_accept[:6])))
    ok = comparable and not bad_accept and pos_diff == 0 and not strict_fail
    if mt_not_collected:
        print("判定：**挂载状态未采集** —— 这不是'不可比'，也不是'不一致'，返回码 4。")
        print("      本块只有服务/驱动/重启相关的键；要判挂载，先让 dump 把 MountTry/Mounted/")
        print("      LedgerParseRc 这几个键带出来（那一块的键数通常是 250+，不是 61）。")
        if bad_accept or pos_diff:
            print("      另：已写出的键里仍有 %d 个验收键不同 / POS 块不同 %d 个。"
                  % (len(bad_accept), pos_diff))
        return 4
    if mt_status == "zero":
        print("判定：**上游未发生（未发起挂载）** —— 这不是'不可比'，也不是'不一致'，返回码 3。")
        print("      本轮读数只能回答'服务/驱动有没有被叫起来'，回答不了'挂载做没做对'。")
        if bad_accept or pos_diff:
            print("      另：已经写出来的键里仍有 %d 个验收键不同 / POS 块不同 %d 个（见上表）。"
                  % (len(bad_accept), pos_diff))
        return 3
    if not comparable:
        print("判定：**不可比** —— 键集合不一致（A 缺 %d / B 缺 %d）。"
              % (len(miss_a), len(miss_b)))
        print("      先弄清是'驱动没实现'还是'这次没采到'，再谈读数差异。")
    elif bad_accept or pos_diff or strict_fail:
        print("判定：**可比，但有差异** —— 验收键不同 %d 个%s%s。"
              % (len(bad_accept),
                 "，POS 块不同 %d 个" % pos_diff if pos_diff else "",
                 "，非验收键实质差异（--strict）" if strict_fail else ""))
    else:
        print("判定：**可比且一致** —— 键集合相同、验收键逐个同值。")
        if n_diff:
            print("      （另有 %d 个非验收键值不同，其中天然易变 %d 个；已列在上表）"
                  % (n_diff, n_vol))
    return 0 if ok else 1


def _clip(lst, n=12):
    s = ", ".join(lst[:n])
    return s + (" …(+%d)" % (len(lst) - n) if len(lst) > n else "")


def _clip1(s, n):
    s = "" if s is None else str(s)
    return s if len(s) <= n else s[:n - 1] + "…"


if __name__ == "__main__":
    sys.exit(main())

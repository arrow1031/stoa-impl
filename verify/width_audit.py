#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""width_audit.py — B3 位宽统一判据（唯一机器实现点：R1 / R2 / R3）

口径（只此一套，不发明第二套；出处 = fs-api-design/stfs.h §2「基础类型」与
.tools/B3-位宽统一方案.md ②）：
  · 身份 128 = uint8_t[16]（UUID / GUID 一类）
  · 地址  64 = stfs_cluster_t（**绝对簇号**；u64）
  · 计数  32 = uint32_t（簇数 / 字节长度 / 下标）
  · 局部  16 = uint16_t（簇内区间偏移一类的窄量）
  · 枚举   8 = uint8_t（**本判据不判枚举宽度**：38 处属格式面，须人类先裁定是否落盘）

三类可静态判定的判据：
  **R1 地址域**：结构体字段 / 函数形参的名字是「簇号·地址」语义，类型却是
     uint32_t/uint16_t ⇒ 红。函数内**局部变量**另记 R1l（只列不判红）——局部变量的
     语义可能是「对象内簇下标＝局部/计数域」，须人类裁定，不该产生噪声红。
  **R2 同名两宽 + 收窄写**：
     R2a 同一地址语义字段一处宽（u64/stfs_cluster_t）、另一处窄（u32/u16）⇒ 红（标在窄侧）；
     R2b 用类型解析（全局结构体字段宽度表 + 同文件变量→类型表）判 X->f = Y->f; 左窄右宽
         ⇒ 红（这是**运行时截断点**）；两侧不可解析则记 R2u，不判红。
  **R3 地址哨兵**：地址语义标识与 u32 哨兵字面量（0xFFFFFFFF[u] / UINT32_MAX）同处一行
     ⇒ 红；源码自身登记的 u32 哨兵宏（如旧 STFS_JOURNAL_NO_INDEX）落在地址语义标识上
     ⇒ 红。规范形 ((stfs_cluster_t)UINT64_MAX) 绿。

**牙**（与 quality_scan.py / api_coverage.py 同风格）：--self-test 先喂合成**违规**
样本必须**全红**（逐类逐站点，一条不漏），再喂**合规基线**样本（B7 已宽化段 / 计数域 /
局部域 / 规范哨兵 / 注释里的旧哨兵 / MBR 的 32 位 LBA / 779 个 u32 头字段）必须**零报**；
自检不过 ⇒ 退出码 1 且**不许**宣布全仓结论。只有自检双向都过，扫出的红才是门禁红。

用法：
    python verify/width_audit.py --self-test
    python verify/width_audit.py                 # 扫全仓（判红范围：产品 + 夹具）
    python verify/width_audit.py --all           # 判红范围含 test/ 与 tools/（口径不扩大时不用）
    python verify/width_audit.py --show-local    # 另列局部变量（R1l）与不可解析赋值（R2u）

纪律：本脚本**只读**源树（不写任何文件）；宽度语义一律引自 stfs.h §2，此处只做形态
      匹配 + 类型解析，不新造常量、不新增第二权威。

判红范围（默认）：产品包（NN-* / A0 / B0 / D0）+ verify/fixtures/。
**不计红**（另记）：*/test/、tools/、verify/joint/ —— 自测/探针/联合夹具代码，
同类命中只作提示，避免拿噪声红冒充门禁红（口径与 B3 方案一致）。
fs-api-design/（设计子模块，宽度的唯一真源）与 windows-driver/ 默认不扫（另有开关）。
"""

import argparse
import bisect
import os
import re
import shutil
import sys
import tempfile
# 临时目录统一走 verify/_tmpdir.py（0700 在受限令牌下不可用；见 verify/check_selftest_tmp.py）
# **自举**（统一写法，2026-11-13 Lead 派单）：`import _tmpdir` 只在"脚本目录恰好在 sys.path[0]"
# 时成立；被 `runpy`/别的包装器从别处调用就会 `ModuleNotFoundError`（drv-win 已经被咬过一次）。
# 这类"只在某种跑法下才炸"的缺陷靠人记不住 ⇒ 由 `check_selftest_tmp.py` 扫全仓强制。
import sys as _sys
import pathlib as _pl
_sys.path.insert(0, str(_pl.Path(__file__).resolve().parent))
import _tmpdir

try:
    sys.stdout.reconfigure(encoding="utf-8")
except Exception:
    pass

# ---------------------------------------------------------------- 口径

NARROW_TYPES = ("uint32_t", "uint16_t")
WIDE_TYPES = ("stfs_cluster_t", "uint64_t")

# 「簇号·地址」语义的词根（B3 方案 ② 原文：cluster | blk | root_ | checkpoint_）
ADDR_SUBSTR = ("cluster", "checkpoint", "root_")
ADDR_WORDS = ("blk",)

# **不属于地址域**的语义（保持原宽是正确形态，不是遗漏；理由逐组写在 WHITELIST 里）：
#   · lba / sector：硬件给定的扇区号（§H.5：512 B 扇区、MBR/GPT 的 32 位 LBA 一律不动）
#   · index / slot / seq / off / offset / len：下标 / 槽号 / 局部偏移 / 计数（派生索引域）
NON_ADDR_SUBSTR = ("lba", "sector", "index", "indices", "offset", "off_", "_off", "_len",
                   "_seq", "slot", "_id", "_n", "count", "size", "bytes", "len")

U32_SENTINEL_RE = re.compile(r"UINT32_MAX|\b0x[Ff]{8}[uU]?(?![0-9A-Za-z_])")
UINT64_WRAP_RE = re.compile(r"UINT64_C\s*\([^)]*\)")
DEFINE_RE = re.compile(r"^\s*#\s*define\s+(?P<name>[A-Za-z_]\w*)\b(?P<rest>[^\n]*)")

# 计数域 / 局部域 / 派生索引域的正确形态（**不是**地址，故不判红）。
# 每条都要能说出「为什么它不是簇号」——注释即理由，删条目＝放宽判据，须在报告里登记。
WHITELIST = [re.compile(p) for p in (
    # —— 计数 / 长度 / 字节数（B7 §1 明列：*_clusters / cluster_count / count / length_clusters）
    r".*_clusters", r".*_count", r".*_counts", r".*_size", r".*_bytes", r".*_len",
    r"^clusters$", r"^cluster_count$", r"^cluster_size$", r"^cluster_scratch_bytes$",
    r"^count$", r"^counts$", r"^size$", r"^bytes$", r"^len$",
    r".*_allocated", r".*_skips", r".*_touched", r".*_done", r".*_shared", r".*_copied",
    r".*_retired", r".*_orphan.*", r".*_deferred", r".*_converted", r".*_sectors",
    r".*_blocks", r".*_sum", r"^block_bytes$", r"^block_size$", r"^block_kind$",
    r"^sectors_per_block$", r"^per_cluster$",
    # —— 区内偏移 / 簇内偏移（局部域：data_cluster = 日志区内簇偏移，普查 §2.3 已确认）
    r"^data_cluster$", r"^data_clusters$", r"^entry_area_clusters$", r"^in_cluster$",
    r".*_in_cluster$", r"^log_clusters$",
    # —— 派生索引 / 槽号 / 序号（B7 §1：shard_index、节点 id 一类）
    r".*_index$", r".*_indices$", r"^shard_index$", r".*_slot$", r".*_seq$", r".*_id$",
    # —— 谓词（is_* 恒为 0/1）
    r"^is_.*",
)]

# 已登记的**范围排除**（不是白名单：只在精确的 (文件, 函数, 形参名) 上生效，且必须在报告里
# 逐条写明理由；--self-test 会证明「同一形态换个函数就照样判红」——排除不了任何真违规）。
EXEMPTIONS = [
    {
        "path": "40-元数据引擎/file.c",
        "func": "file_blockhead_put",
        "name": "next_blk",
        "why": "v1 块头（16 B，含 next）属**已退役的内嵌链表示**的遗留布局："
               "40/FREEZE.md §7 / §8.5 裁定「块头未变、next 历来恒写 0，故未加宽」"
               "⇒ 加宽它会改掉一个已定稿的盘上块头布局，属 B8/块头面，不在 B7 地址宽度批内。",
    },
    {
        "path": "40-元数据引擎/file.c",
        "func": "file_block_read_hdr",
        "name": "next_blk",
        "why": "同上：v1 块头的解出侧（调用 file_blockhead_get 读 16 B 块头里的 next）。",
    },
    {
        "path": "40-元数据引擎/file.c",
        "func": "file_blockhead_get",
        "name": "next_blk",
        "why": "同上（v1 块头解出侧，与写侧同一份布局）。",
    },
    # 2026-12-16（gate 清账）：下面 6 处形参名叫 cluster，**语义是簇大小（字节）不是簇号**：
    #   STFS_STORAGE_CLUSTER_PAYLOAD_BYTES(cluster) / ctx->storage.safe.cluster_size = cluster /
    #   vh_cluster_ok 的三档比较（4096/16384/65536）/ d0_format_check_options 的 *out_cluster = cluster。
    #   它们属「计数 32」域（字节长度），uint32_t 是正确宽度；加宽反而错。判据按名字启发式命中，
    #   属误报 ⇒ 逐站点登记排除（判据本身写：只在精确 (文件,函数,形参) 生效，换函数照样红）。
    {
        "path": "05-API装配层/assembly.c",
        "func": "ea_rs_need_bytes",
        "name": "cluster",
        "why": "形参是**簇大小**（字节，4096/16384/65536），用在 STFS_STORAGE_CLUSTER_PAYLOAD_BYTES(cluster) 与 (uint64_t)cluster 加偏移 —— 计数 32 域，uint32_t 正确宽度。",
    },
    {
        "path": "05-API装配层/assembly.c",
        "func": "ea_rs_ctx_setup",
        "name": "cluster",
        "why": "同上：簇大小（字节），写进 ctx->storage.safe.cluster_size 与 payload 计算。",
    },
    {
        "path": "05-API装配层/assembly.c",
        "func": "ea_rs_init_journal",
        "name": "cluster",
        "why": "同上：簇大小（字节），传给 journal 打开选项。",
    },
    {
        "path": "20-兼容层与安全路径/stfs_volhead.c",
        "func": "vh_cluster_ok",
        "name": "cluster",
        "why": "簇大小三档比较（STFS_VOLHEAD_CLUSTER_MIN/MID/MAX = 4096/16384/65536）—— 是字节宽度不是簇号。",
    },
    {
        "path": "D0-卷与分区管理/d0_format.c",
        "func": "d0_format_check_options",
        "name": "out_cluster",
        "why": "出参是**选定的簇大小**（字节）；与同函数 out_why 同属计数 32 域。",
    },
    {
        "path": "D0-卷与分区管理/d0_format.h",
        "func": "d0_format_check_options",
        "name": "out_cluster",
        "why": "同上（头里的声明）。",
    },
]

ANY_TYPE = (r"(?:const\s+)?(?:unsigned\s+long\s+long|unsigned\s+int|uint64_t|uint32_t|uint16_t|"
            r"uint8_t|int64_t|int32_t|int16_t|int8_t|size_t|stfs_cluster_t|[A-Za-z_]\w*_t)")
FIELD_RE = re.compile(r"\b(?P<ty>" + ANY_TYPE + r")\s+(?P<star>\*+)?\s*(?P<name>[A-Za-z_]\w*)"
                      r"\s*(?:\[[^\]]*\])?\s*;")
DECL_RE = re.compile(r"\b(?P<ty>" + ANY_TYPE + r")\s+(?P<star>\*+)?\s*(?P<name>[A-Za-z_]\w*)"
                     r"\s*(?:\[[^\]]*\])?\s*(?=[;,)=])")
STRUCT_HEAD_RE = re.compile(r"\b(?:typedef\s+)?(struct|union|enum)\b")
STRUCT_TAG_RE = re.compile(r"(?:typedef\s+)?(?:struct|union)\s+([A-Za-z_]\w*)")
STRUCT_ALIAS_RE = re.compile(r"\}\s*(?:STFS_ALIGN\d+\s+)?([A-Za-z_]\w*)\s*;")
TYPEDEF_ALIAS_RE = re.compile(r"\btypedef\s+(?P<src>[A-Za-z_]\w*_t)\s+(?P<dst>[A-Za-z_]\w*_t)\s*;")
ASSIGN_RE = re.compile(r"\b(?P<L>[A-Za-z_]\w*)\s*(?:->|\.)\s*(?P<f>[A-Za-z_]\w*)\s*=\s*"
                       r"(?P<R>[A-Za-z_]\w*)\s*(?:->|\.)\s*(?P=f)\s*;")
IDENT_RE = re.compile(r"[A-Za-z_]\w*")


def norm_type(ty):
    """类型名归一：去掉 const/多余空白（否则 `const stfs_x_t` 与 `stfs_x_t` 会被当成两个类型）"""
    return re.sub(r"\s+", " ", ty.replace("const", "").strip())


def _tokens(name):
    return [t for t in re.split(r"[^a-z0-9]+", name.lower()) if t]


def _whitelisted(name):
    return any(w.fullmatch(name) for w in WHITELIST)


#: **尺寸词**（Lead 2026-11-13 裁定）：名字里带这些词 ⇒ 判**尺寸**，不是地址。
#: 为什么要这一层：`cluster_payload` 的注释原文是"每簇可用载荷字节（由 30 给）" ⇒ 它是**尺寸**，
#: 上界 65528 ⇒ u32 完全够且语义正确；旧实现按"名字含 cluster"判地址 ⇒ **撞名误判**。
#: ⚠️ 不许写成"含 payload 就放过"：必须**先判尺寸词、再判地址词**，两者冲突时尺寸优先并**打印理由**，
#: 否则哪天出现 `payload_cluster`（真地址）会被误放。
#: ⚠️ **不含 `free`**（Lead 2026-11-13 抓到假绿）：`free` 是多义词 —— `g_free_fail_cluster` 里是「空闲」，
#: 不是「尺寸」。真尺寸场景已有 `remain` / `*_bytes` 这类更明确的词；有歧义时按总则「判不了默认红」。
SIZE_WORDS = ("payload", "bytes", "byte", "length", "size", "count", "counts", "capacity",
              "total", "used", "remain", "len", "cap", "num")

#: 判为尺寸的名字（供运行末尾**打印**，让判据的推断过程可见；不判红）。
SIZE_NOTES: list[tuple[str, str]] = []


def name_semantic(name: str) -> tuple[bool, str]:
    """返回 `(是否地址语义, 判定理由)`。**先尺寸词、再地址词**；冲突时尺寸优先。

    ★ 2026-11-13 追加一条词法规则：**复数 = 计数，单数 = 地址**。
      实测踩到：`clusters_pending` / `clusters_released` 被 `cluster` 子串判成地址语义 ⇒ 假红；
      而它们的语义明明是「**有多少个簇**」（计数），不是「某一个簇号」（地址）。
      这条规则不是为放过特例：`cluster`（单数）就是地址、`clusters`（复数）就是计数 ——
      与本仓的命名事实一致（`stfs_cluster_t cluster` 是地址；`clusters` 永远是数量）。
      仍要求**尾段词优先**：`cluster_payload` 走尺寸词、`clusters_total` 走尺寸词，都不受影响。
    """
    low = name.lower()
    if _whitelisted(name):
        return False, "白名单（计数/局部域/派生索引）"
    tokens = _tokens(low)
    # **按词根的尾段判**，不是"名字里含"（Lead 2026-11-13）：
    #   `cluster_payload` 尾段=payload ⇒ 尺寸；`clusters_total` 尾段=total ⇒ 尺寸；
    #   `g_free_fail_cluster` 尾段=cluster ⇒ **地址**（"含 free 就算尺寸"会把它误放）。
    # 复数词根 = 计数（见 docstring 的 2026-11-13 规则）
    plural_addr = next((t for t in tokens if t.endswith("s") and t[:-1] in ADDR_WORDS + ADDR_SUBSTR), None)
    if plural_addr is not None:
        return False, (f"判为尺寸：复数词根 `{plural_addr}`（{plural_addr[:-1]} 是地址、复数表示计数）")
    size_hit = tokens[-1] if tokens and tokens[-1] in SIZE_WORDS else None
    addr_hit = next((s for s in ADDR_SUBSTR if s in low), None)
    if addr_hit is None:
        addr_hit = next((t for t in tokens if t in ADDR_WORDS), None)
    if size_hit and addr_hit:
        return False, f"判为尺寸：词根尾段 `{size_hit}`（与地址词 `{addr_hit}` 冲突，尺寸优先）"
    if any(s in low for s in NON_ADDR_SUBSTR):
        # 带非地址后缀的 cluster 家族（out_cluster_index / cluster_sectors 一类）不是簇号
        return False, "非地址后缀（lba/sector/index/offset…）"
    if addr_hit:
        return True, f"地址词 `{addr_hit}`"
    return False, "无地址词"


def is_addr_name(name):
    """地址语义判名（口径见 `name_semantic()`）。判成尺寸的会记进 `SIZE_NOTES` 供末尾打印。"""
    addr, why = name_semantic(name)
    if not addr and why.startswith("判为尺寸"):
        item = (name, why)
        if item not in SIZE_NOTES:
            SIZE_NOTES.append(item)
    return addr


def has_u32_sentinel(line):
    """u32 哨兵字面量：0xFFFFFFFF[u] / UINT32_MAX；UINT64_C(0xFFFFFFFF) 不算。"""
    return bool(U32_SENTINEL_RE.search(UINT64_WRAP_RE.sub("", line)))


def collect_sentinel_defs(text):
    """从源码自身登记 u32 哨兵宏（不硬编码宏名，避免第二套口径）。"""
    defs = {}
    for ln, line in enumerate(text.split("\n"), 1):
        m = DEFINE_RE.match(line)
        if m and has_u32_sentinel(m.group("rest")):
            defs.setdefault(m.group("name"), ln)
    return defs


def strip_comments(text):
    """注释/字符串 → 等长空格（行号与列偏移不变；避免注释里的 0xFFFFFFFF 误报）。"""
    out = list(text)
    i, n = 0, len(text)
    while i < n:
        c = text[i]
        if c == "/" and i + 1 < n and text[i + 1] == "/":
            j = text.find("\n", i)
            j = n if j < 0 else j
            for k in range(i, j):
                out[k] = " "
            i = j
        elif c == "/" and i + 1 < n and text[i + 1] == "*":
            j = text.find("*/", i + 2)
            j = n if j < 0 else j + 2
            for k in range(i, j):
                if text[k] != "\n":
                    out[k] = " "
            i = j
        elif c in "\"'":
            q, j = c, i + 1
            while j < n and text[j] != q:
                j += 2 if text[j] == "\\" else 1
            for k in range(i, min(j + 1, n)):
                if text[k] != "\n":
                    out[k] = " "
            i = j + 1
        else:
            i += 1
    return "".join(out)


def match_brace(text, i):
    """text[i] == '{' ⇒ 配对 '}' 的下标；找不到 −1。"""
    depth = 0
    for j in range(i, len(text)):
        if text[j] == "{":
            depth += 1
        elif text[j] == "}":
            depth -= 1
            if depth == 0:
                return j
    return -1


def func_of(clean, open_paren):
    """由形参所在的最内层 '(' 反查函数名（static void foo( / foo(）。"""
    if open_paren < 0:
        return None
    j = open_paren - 1
    while j >= 0 and clean[j] in " \t\r\n":
        j -= 1
    if j < 0 or clean[j] == "*":
        return None
    m = re.search(r"([A-Za-z_]\w*)$", clean[max(0, j - 64):j + 1])
    return m.group(1) if m else None


def scan_file(rel, text, sentinel_macros=None):
    """扫一个文件 ⇒ dict(findings, structs, vars, assigns, alias_chain)。偏移来自等长 clean 文本。"""
    sentinel_macros = sentinel_macros or {}
    clean = strip_comments(text)
    linestarts = [0] + [i + 1 for i, c in enumerate(clean) if c == "\n"]

    def line_of(off):
        return bisect.bisect_right(linestarts, off)

    findings, structs, fields = [], {}, []
    # ---- ① 结构体字段（enum 体只用于跳过：枚举宽度本判据不判）
    covered = []
    for m in STRUCT_HEAD_RE.finditer(clean):
        b = clean.find("{", m.end())
        if b < 0 or ";" in clean[m.end():b]:
            continue                      # 前置声明 / 无体
        if re.search(r"=\s*$", clean[m.end():b]):
            continue                      # 变量初始化里的花括号（struct X x = {...}）
        e = match_brace(clean, b)
        if e < 0:
            continue
        covered.append((b, e))
        if m.group(1) == "enum":
            continue
        am = STRUCT_ALIAS_RE.match(clean, e)
        tm = STRUCT_TAG_RE.match(clean, m.start())
        name = (am.group(1) if am else None) or (tm.group(1) if tm else None)
        flds = {}
        for fm in FIELD_RE.finditer(clean, b + 1, e):
            nm, ty = fm.group("name"), norm_type(fm.group("ty"))
            fl = line_of(fm.start())
            flds[nm] = (ty, fl)
            fields.append((name, nm, ty, fl))
            if is_addr_name(nm) and ty in NARROW_TYPES:
                findings.append(dict(rule="R1", sub="field", path=rel, line=fl, name=nm, ty=ty,
                                     where="结构体 %s" % (name or "(匿名)"),
                                     detail="结构体 %s 字段 %s 是地址语义却用 %s"
                                            % (name or "(匿名)", nm, ty)))
        if name:
            structs.setdefault(name, {}).update({n: t for n, (t, _l) in flds.items()})

    def in_struct(off):
        return any(s <= off < t for s, t in covered)

    # ---- ② 顶层块：结构体体 / 函数体 / 初始化花括号 ⇒ 函数「声明区」= 签名 + 体
    #        形参在签名里（体花括号之前），局部变量在体里 ⇒ 用体起点一刀切开，比"括号深度"稳。
    func_regions = []            # (区起点, 体 '{' 位置, 区终点)
    prev_bound = 0
    i = 0
    while i < len(clean):
        c = clean[i]
        if c == ";":
            prev_bound = i + 1
            i += 1
            continue
        if c == "{":
            e = match_brace(clean, i)
            if e < 0:
                break
            head = clean[max(prev_bound, i - 240):i]
            if not in_struct(i) and not re.search(r"=\s*$", head) and head.rstrip().endswith(")"):
                func_regions.append((prev_bound, i, e + 1))
            i = e + 1
            prev_bound = i
            continue
        i += 1

    def scope_of(off):
        best = (0, 0, len(clean))
        for s, bs, e in func_regions:
            if s <= off < e and s >= best[0]:
                best = (s, bs, e)
        return best

    # ---- ③ 每个偏移所在的最内层 '('（形参名反查函数名用）
    innermost_paren = [-1] * (len(clean) + 1)
    stack = []
    for i, c in enumerate(clean):
        if c == "(":
            stack.append(i)
        innermost_paren[i + 1] = stack[-1] if stack else -1
        if c == ")" and stack:
            stack.pop()

    # ---- ④ 声明：形参 / 局部 / 文件域（带作用域 ⇒ 同名形参跨函数不会互相串味）
    vars_, decls = {}, []
    for m in DECL_RE.finditer(clean):
        off, nm, ty = m.start(), m.group("name"), norm_type(m.group("ty"))
        if in_struct(off) or ty in ("struct", "union", "enum"):
            continue
        vars_.setdefault(nm, ty)
        sc_s, sc_bs, sc_e = scope_of(off)
        decls.append(dict(name=nm, ty=ty, off=off, start=sc_s, end=sc_e))
        in_body = any(s <= off < e and off >= bs for s, bs, e in func_regions)
        is_param = innermost_paren[off] >= 0 and not in_body
        if not is_addr_name(nm) or ty not in NARROW_TYPES:
            continue
        if is_param:
            lpar = innermost_paren[off]
            if lpar < 0:
                lpar = clean.find("(", sc_s)
            fname = func_of(clean, lpar)
            exempt = any(e["path"] == rel and e["func"] == fname and e["name"] == nm
                         for e in EXEMPTIONS)
            findings.append(dict(rule="R1", sub="param", path=rel, line=line_of(off), name=nm,
                                 ty=ty, where="函数 %s" % (fname or "(?)"), exempt=exempt,
                                 detail="函数 %s 形参 %s 是地址语义却用 %s"
                                        % (fname or "?", nm, ty)))
        else:
            findings.append(dict(rule="R1l", sub="local", path=rel, line=line_of(off), name=nm,
                                 ty=ty, where="局部",
                                 detail="局部变量 %s 是地址语义却用 %s（只列不判红）" % (nm, ty)))

    # ---- ⑤ R3 哨兵（逐行：字面量 + 源码登记宏）
    lines = clean.split("\n")
    for ln, line in enumerate(lines, 1):
        if not has_u32_sentinel(line):
            continue
        toks = [t for t in IDENT_RE.findall(line) if is_addr_name(t)]
        if toks:
            findings.append(dict(rule="R3", sub="literal", path=rel, line=ln, name=toks[0],
                                 ty="u32-sentinel", where="字面量",
                                 detail="地址语义标识 %s 与 u32 哨兵字面量同处一行" % toks[0]))
    for ln, line in enumerate(lines, 1):
        for mac in sentinel_macros:
            if mac in line:
                toks = [t for t in IDENT_RE.findall(line) if is_addr_name(t)]
                if toks:
                    findings.append(dict(rule="R3", sub="macro", path=rel, line=ln, name=toks[0],
                                         ty=mac, where="宏",
                                         detail="u32 哨兵宏 %s 落在地址语义标识 %s 上"
                                                % (mac, toks[0])))
                    break

    # ---- ⑥ R2b 收窄写（同名跨界赋值）
    assigns = []
    off_base = 0
    for ln, line in enumerate(lines, 1):
        am = ASSIGN_RE.search(line)
        if am and is_addr_name(am.group("f")):
            assigns.append((ln, off_base + am.start(), am.group("L"), am.group("R"),
                            am.group("f"), line.strip()))
        off_base += len(line) + 1

    alias_chain = {}
    for m in TYPEDEF_ALIAS_RE.finditer(clean):
        alias_chain[m.group("dst")] = m.group("src")
    return dict(findings=findings, structs=structs, fields=fields, vars=vars_,
                decls=decls, assigns=assigns, alias_chain=alias_chain)


def scan_root(root, skip_dirs):
    files = []
    for dirpath, dirnames, filenames in os.walk(root):
        dirnames[:] = sorted(dirs for dirs in dirnames if dirs not in skip_dirs)
        for fn in sorted(filenames):
            if fn.endswith((".c", ".h")):
                files.append(os.path.join(dirpath, fn))
    texts = {}
    for p in files:
        try:
            with open(p, "r", encoding="utf-8", errors="replace") as fh:
                texts[os.path.relpath(p, root).replace("\\", "/")] = fh.read()
        except OSError:
            continue
    sentinel_macros = {}
    for rel, t in texts.items():
        for mac in collect_sentinel_defs(t):
            sentinel_macros.setdefault(mac, rel)
    per_file, findings = {}, []
    for rel, t in texts.items():
        r = scan_file(rel, t, sentinel_macros)
        per_file[rel] = r
        findings.extend(r["findings"])

    struct_map, chain = {}, {}
    for _rel, r in per_file.items():
        for alias, flds in r["structs"].items():
            struct_map.setdefault(alias, {}).update(flds)
        chain.update(r["alias_chain"])
    for _ in range(4):        # typedef 链：typedef stfs_disk_ledger_t stfs_meta_ledger_view_t;
        for dst, src in chain.items():
            if src in struct_map:
                struct_map.setdefault(dst, {}).update(struct_map[src])

    fdecls = [(rel, alias, nm, ty, fl) for rel, r in per_file.items()
              for alias, nm, ty, fl in r["fields"]]
    wide = {n for _f, _a, n, t, _l in fdecls if t in WIDE_TYPES and is_addr_name(n)}
    narrow = {n for _f, _a, n, t, _l in fdecls if t in NARROW_TYPES and is_addr_name(n)}
    two = wide & narrow
    for rel, alias, nm, ty, fl in fdecls:
        if nm in two and ty in NARROW_TYPES:
            sites = sorted({"%s:%s" % (f2, a2) for f2, a2, n2, t2, _l in fdecls
                            if n2 == nm and t2 in WIDE_TYPES})
            findings.append(dict(rule="R2", sub="two-width", path=rel, line=fl, name=nm, ty=ty,
                                 where="结构体 %s" % alias,
                                 detail="同名两宽：%s 在 %s 里是 %s，另有宽声明于 %s"
                                        % (nm, alias, ty, "、".join(sites))))
    def resolve(r, name, off):
        """按作用域解析变量类型：优先包含该偏移的最内层声明，退回文件级同名声明。"""
        cand = [x for x in r["decls"] if x["name"] == name and x["start"] <= off < x["end"]]
        if cand:
            return max(cand, key=lambda x: (x["start"], x["off"]))["ty"]
        return r["vars"].get(name)

    for rel, r in per_file.items():
        for ln, aoff, L, R, fld, src in r["assigns"]:
            lt, rt = resolve(r, L, aoff), resolve(r, R, aoff)
            lw = struct_map.get(lt, {}).get(fld) if lt else None
            rw = struct_map.get(rt, {}).get(fld) if rt else None
            if lw and rw:
                if lw != rw and lw in NARROW_TYPES and rw in WIDE_TYPES:
                    findings.append(dict(rule="R2", sub="narrow-assign", path=rel, line=ln,
                                         name=fld, ty="%s<-%s" % (lw, rw), where="%s<-%s" % (L, R),
                                         detail="截断发生点：%s（%s.%s=%s）← %s（%s.%s=%s）｜%s"
                                                % (L, lt, fld, lw, R, rt, fld, rw, src)))
            elif fld in two:
                findings.append(dict(rule="R2u", sub="unresolved", path=rel, line=ln, name=fld,
                                     ty="?", where="%s<-%s" % (L, R),
                                     detail="同名跨界赋值但两侧类型不可解析（须人工看）：%s" % src))
    uniq, seen = [], set()
    for d in findings:
        key = (d["rule"], d["sub"], d["path"], d["line"], d.get("name"))
        if key not in seen:
            seen.add(key)
            uniq.append(d)
    return uniq, len(texts), sorted(two)


# ---------------------------------------------------------------- 判红范围

def is_gating_scope(rel):
    """判红范围 = 产品代码 + 判据夹具（verify/fixtures/ 是判据牙齿，必须一起红）。
    test/、tools/、verify/joint/ 是自测/探针/联合夹具代码 ⇒ 同类命中只作另记。"""
    if rel.startswith("verify/fixtures/"):
        return True
    if rel.startswith("verify/"):
        return False
    return not ("/test/" in rel or rel.startswith("test/") or rel.startswith("tools/"))


def report(findings, nfiles, two, show_local=False, gate_all=False, quiet=False):
    gated, info, exempted = [], [], []
    for d in findings:
        if d["rule"] in ("R1l", "R2u"):
            continue
        if not (gate_all or is_gating_scope(d["path"])):
            info.append(d)
        elif d.get("exempt"):
            exempted.append(d)
        else:
            gated.append(d)
    sites = {(d["path"], d["line"]) for d in gated}
    per = {}
    for d in gated:
        per[(d["rule"], d["sub"])] = per.get((d["rule"], d["sub"]), 0) + 1
    if not quiet:
        for d in sorted(gated, key=lambda x: (x["path"], x["line"], x["rule"])):
            print("%s:%s: %s[%s] %s" % (d["path"], d["line"], d["rule"], d["sub"], d["detail"]))
    scope = "全仓（含 test/tools）" if gate_all else "产品+夹具（test/tools 另记）"
    print("扫描 %d 个文件（判红范围：%s）：规则命中 %d 条 ⇒ **去重站点 %d 处**｜R1=%d"
          "（字段 %d + 形参 %d）｜R2 同名两宽=%d｜R2 收窄写=%d｜R3=%d"
          % (nfiles, scope, len(gated), len(sites),
             per.get(("R1", "field"), 0) + per.get(("R1", "param"), 0),
             per.get(("R1", "field"), 0), per.get(("R1", "param"), 0),
             per.get(("R2", "two-width"), 0), per.get(("R2", "narrow-assign"), 0),
             per.get(("R3", "literal"), 0) + per.get(("R3", "macro"), 0)))
    print("另记：test/tools/joint 同类命中 %d 条（不计红）" % len(info))
    if exempted:
        print("已登记范围排除 %d 处（逐条理由见本文件 EXEMPTIONS）：" % len(exempted))
        for d in sorted(exempted, key=lambda x: (x["path"], x["line"])):
            print("  豁免 %s:%s %s（%s）" % (d["path"], d["line"], d["name"], d["where"]))
    print("同名两宽字段（地址语义）共 %d 个：%s"
          % (len(two), "、".join(two) if two else "无"))
    for tag, label in (("R1l", "局部变量"), ("R2u", "赋值点不可解析")):
        sub = [d for d in findings if d["rule"] == tag]
        print("另记（不判红）%s %d 处%s"
              % (label, len(sub), "" if show_local else "（--show-local 可列）"))
        if show_local:
            for d in sorted(sub, key=lambda x: (x["path"], x["line"])):
                print("  %s:%s %s" % (d["path"], d["line"], d["detail"]))
    # **判据的推断过程必须可见**（Lead 2026-11-13）：名字里既有尺寸词又有地址词时，
    # 判据按"尺寸优先"放过 —— 这里把放过谁、为什么放过打出来，人可以复核判据自己的判断。
    if SIZE_NOTES:
        print("另记（判为尺寸，不判红）%d 个：" % len(SIZE_NOTES))
        for nm, why in SIZE_NOTES:
            print("  %s —— %s" % (nm, why))
    return 1 if sites else 0


# ---------------------------------------------------------------- 牙

def _write(d, name, text):
    p = os.path.join(d, name)
    if os.path.dirname(p):
        os.makedirs(os.path.dirname(p), exist_ok=True)
    with open(p, "w", encoding="utf-8", newline="\n") as fh:
        fh.write(text)
    return p


# 合成违规清单：每条都写明「期望哪个规则在哪个站点抓到」。少一条 = 判据没牙。
BAD_SAMPLES = {
    "r1_field.h": ("typedef struct S { uint32_t root_log_cluster; } S;\n",
                   [("R1", "field", "root_log_cluster")]),
    "r1_param.h": ("void f(uint32_t cluster);\n",
                   [("R1", "param", "cluster")]),
    "r1_wrapped.h": ("stfs_status_t g(uint32_t volume,\n"
                     "                   uint32_t checkpoint_cluster);\n",
                     [("R1", "param", "checkpoint_cluster")]),
    "two_width.h": ("typedef struct stfs_a { stfs_cluster_t checkpoint_cluster; } stfs_a_t;\n"
                    "typedef struct stfs_b { uint32_t checkpoint_cluster; } stfs_b_t;\n",
                    [("R1", "field", "checkpoint_cluster"),
                     ("R2", "two-width", "checkpoint_cluster")]),
    "assign.c": ("typedef struct stfs_wa { stfs_cluster_t checkpoint_cluster; } stfs_wa_t;\n"
                 "typedef struct stfs_na { uint32_t checkpoint_cluster; } stfs_na_t;\n"
                 "void c(stfs_wa_t *a, stfs_na_t *b) { b->checkpoint_cluster = a->checkpoint_cluster; }\n"
                 "void ok(stfs_wa_t *a, stfs_wa_t *a2) { a2->checkpoint_cluster = a->checkpoint_cluster; }\n",
                 [("R2", "narrow-assign", "checkpoint_cluster")]),
    "r3_sentinel.c": ("int g(void) {\n    stfs_cluster_t bad_cluster = 0;\n"
                      "    return bad_cluster == 0xFFFFFFFFu;\n}\n",
                      [("R3", "literal", "bad_cluster")]),
    "r3_macro.c": ("#define STFS_X_NO_INDEX 0xFFFFFFFFu\n"
                   "int h(const uint8_t *rec) {\n    return rec->bad_cluster != STFS_X_NO_INDEX;\n}\n",
                   [("R3", "macro", "bad_cluster")]),
}

# 合规基线：B7 已宽化段 / 计数域 / 局部域 / 规范哨兵 / 注释旧哨兵 / MBR 32 位 LBA / 大量 u32 头字段
GOOD_SAMPLES = {
    "b7_ok.h": ("typedef struct L {\n    stfs_cluster_t checkpoint_cluster;\n"
                "    stfs_cluster_t root_log_cluster;\n    stfs_cluster_t crossfile_start_cluster;\n"
                "    uint32_t crossfile_clusters;\n    uint32_t cluster_size;\n"
                "    uint8_t kind;\n    uint8_t uuid[16];\n} L;\n"),
    "counts_ok.c": ("int g(uint64_t need) {\n    uint32_t clusters = 0u;\n"
                    "    uint32_t bad_cluster_skips = 0u;\n    uint32_t block_bytes = 0u;\n"
                    "    uint32_t clusters_allocated = 0u;\n    uint32_t cluster_count = 0u;\n"
                    "    uint16_t local_off = 0u;\n    uint32_t cluster_index = 0u;\n"
                    "    (void)clusters; (void)bad_cluster_skips; (void)block_bytes;\n"
                    "    (void)clusters_allocated; (void)cluster_count; (void)local_off;\n"
                    "    (void)cluster_index;\n"
                    "    if (need > (uint64_t)0xFFFFFFFFu) { return 1; }\n    return 0;\n}\n"),
    "local_ok.h": ("typedef struct J {\n    uint32_t data_cluster;\n    uint32_t entry_area_clusters;\n"
                   "    uint32_t log_clusters;\n    uint32_t shard_index;\n    uint32_t parent_seq;\n"
                   "    uint8_t state;\n} J;\n"),
    "sentinel_ok.h": ("#define STFS_ST_CLUSTER_NONE ((stfs_cluster_t)UINT64_MAX)\n"
                      "int f(stfs_cluster_t cluster) { return cluster == STFS_ST_CLUSTER_NONE; }\n"),
    "comment_ok.c": ("/* 旧值 0xFFFFFFFF 在 64 位地址下不再安全："
                     "((uint32_t)UINT64_MAX == 0xFFFFFFFF) */\nint f(void) { return 0; }\n"),
    "mbr_ok.h": ("/* §H.5：MBR/GPT 的 32 位 LBA 是硬件给定，本批不动 */\n"
                 "#define D0_MBR_LBA_MAX 0xFFFFFFFFu\n"
                 "typedef struct d0_mbr_entry { uint32_t start_lba; uint32_t sectors; } d0_mbr_entry_t;\n"),
    "alias_ok.c": ("typedef struct stfs_w { stfs_cluster_t checkpoint_cluster; } stfs_w_t;\n"
                   "typedef stfs_w_t stfs_view_t;\n"
                   "void m(stfs_view_t *v, stfs_w_t *w) { v->checkpoint_cluster = w->checkpoint_cluster; }\n"),
}

# 误报陷阱：名字里带 block/lba/cluster 却**不是**地址域 ⇒ 一律不得判红
FP_SAMPLES = {
    "fp_ok.c": ("typedef struct stfs_p { uint32_t unwritten_fallback_zero; } stfs_p_t;\n"
                "int q(uint32_t nblocks) {\n    uint64_t blocks64 = (uint64_t)nblocks;\n"
                "    if (blocks64 > 0xFFFFFFFFu) { return 1; }\n    return 0;\n}\n"),
    "fp_lba.c": ("int r(uint64_t lba) {\n    uint32_t region_lba = (uint32_t)(lba & 0xFFu);\n"
                 "    uint32_t shard = (uint32_t)(lba / 1024u);\n"
                 "    (void)region_lba; (void)shard; return 0;\n}\n"),
}


def registry_has_width_rule():
    """口径登记：rule_registry.py 里必须有 WIDTH-ADDR-U64（判据不许「无主」）。"""
    try:
        import rule_registry
    except Exception:
        try:
            sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
            import rule_registry  # noqa: F811
        except Exception:
            return False
    return any(r.get("id") == "WIDTH-ADDR-U64" for r in getattr(rule_registry, "RULES", []))


def self_test():
    ok = []
    tmp = _tmpdir.mk_tmpdir(prefix="width_audit_st_")
    try:
        # ---- ① 合成违规：必须**全红**（逐类逐站点，一条不漏）
        bad = os.path.join(tmp, "bad")
        os.makedirs(bad)
        for name, (text, _exp) in BAD_SAMPLES.items():
            _write(bad, name, text)
        f, _n, two = scan_root(bad, skip_dirs=set())
        allowed = {(r, s, nm) for _t, exps in BAD_SAMPLES.values() for r, s, nm in exps}
        got = {(d["rule"], d["sub"], d["name"]) for d in f}
        missing = []
        for sname, (_txt, exps) in BAD_SAMPLES.items():
            for r, s, nm in exps:
                if (r, s, nm) not in got:
                    missing.append("%s:%s[%s]%s" % (sname, r, s, nm))
        extra = ["%s:%s:%s[%s]%s" % (d["path"], d["line"], d["rule"], d["sub"], d["name"])
                 for d in f if d["rule"] not in ("R1l", "R2u")
                 and (d["rule"], d["sub"], d["name"]) not in allowed]
        ok.append(("合成违规**全红**：R1 字段/形参（含跨行）、R2 同名两宽、R2 收窄写、"
                   "R3 字面量/宏 —— 期望站点一条不漏",
                   not missing, "漏报：" + "、".join(missing)))
        ok.append(("合成违规**不误报**：样本里没有第 7 个站点（判据不是「见谁都红」）",
                   not extra, "多报：" + "、".join(extra)))
        ok.append(("同名两宽字段识别 = {checkpoint_cluster}",
                   two == ["checkpoint_cluster"], str(two)))
        narrow_assigns = [d for d in f if d["sub"] == "narrow-assign"]
        ok.append(("好方向不误报：宽←宽、同宽自拷贝**不**追加第 2 个截断点"
                   "（assign.c 里只有 1 处收窄写，另一个方向是宽←宽）",
                   len(narrow_assigns) == 1, "narrow-assign=%d" % len(narrow_assigns)))

        # ---- ② 合规基线：必须**零报**（B3 方案「合规基线」那批）
        good = os.path.join(tmp, "good")
        os.makedirs(good)
        for name, text in GOOD_SAMPLES.items():
            _write(good, name, text)
        # 779 个 u32 头字段：真实基线里「头文件 u32 字段 779」这类**非地址**字段不得被误判
        fields = "".join("    uint32_t meta_%04d_value;\n" % i for i in range(779))
        _write(good, "bulk779.h", "typedef struct bulk {\n" + fields + "} bulk_t;\n")
        gf, _gn, gtwo = scan_root(good, skip_dirs=set())
        ok.append(("合规基线**零报**（%d 个样本 + 779 个 u32 头字段：B7 已宽化段/计数域/"
                   "局部域/规范哨兵/注释旧哨兵/MBR 32 位 LBA）" % len(GOOD_SAMPLES),
                   len(gf) == 0 and gtwo == [],
                   str(["%s %s:%s %s" % (d["rule"], d["path"], d["line"], d["detail"])
                        for d in gf])))

        # ---- ③ 误报陷阱：名字带 block/lba 但不是地址域
        fp = os.path.join(tmp, "fp")
        os.makedirs(fp)
        for name, text in FP_SAMPLES.items():
            _write(fp, name, text)
        ff, _fn, ftwo = scan_root(fp, skip_dirs=set())
        ok.append(("误报陷阱零报：nblocks / blocks64 / region_lba 一类计数与硬件域不得判红",
                   len(ff) == 0 and ftwo == [],
                   str(["%s %s:%s %s" % (d["rule"], d["path"], d["line"], d["detail"])
                        for d in ff])))

        # ---- ④ 排除是「窄的」：同一形态换个函数照样红
        ex = os.path.join(tmp, "ex")
        _write(ex, "40-元数据引擎/file.c",
               "static void file_blockhead_put(uint8_t *b, uint32_t next_blk, uint32_t used)\n"
               "{\n    (void)b; (void)next_blk; (void)used;\n}\n"
               "static void other_put(uint8_t *b, uint32_t next_blk)\n"
               "{\n    (void)b; (void)next_blk;\n}\n")
        ef, _en, _etwo = scan_root(ex, skip_dirs=set())
        ex_hits = [d for d in ef if d["rule"] == "R1" and d.get("exempt")]
        other = [d for d in ef if d["rule"] == "R1" and not d.get("exempt")]
        ok.append(("EXEMPTIONS 是**窄的**：登记函数里的 next_blk 记豁免，"
                   "同形态换到别的函数仍判红（排除不了任何真违规）",
                   len(ex_hits) == 1 and len(other) == 1,
                   "豁免 %d / 判红 %d" % (len(ex_hits), len(other))))

        # ---- ⑤ 判红范围：产品/夹具计红，test/tools/joint 不计红（口径不扩大）
        ok.append(("判红范围：产品/夹具计红，test/tools/joint 不计红",
                   is_gating_scope("40-元数据引擎/meta.h")
                   and is_gating_scope("verify/fixtures/stfs_fixture.h")
                   and not is_gating_scope("40-元数据引擎/test/test_main.c")
                   and not is_gating_scope("tools/d0_mkfs.c")
                   and not is_gating_scope("verify/joint/joint_main.c"), ""))

        # ---- ⑥ 口径登记
        ok.append(("verify/rule_registry.py 已登记 WIDTH-ADDR-U64（判据不无主）",
                   registry_has_width_rule(), "缺登记行（或 rule_registry 不可导入）"))
        # ---- ⑦ 尺寸词 vs 地址词（Lead 2026-11-13 裁定；**先尺寸、后地址，冲突时尺寸优先**）----
        sz = os.path.join(tmp, "size")
        _write(sz, "size_words.h",
               "typedef struct S1 { uint32_t cluster_payload; } S1;\n"
               "typedef struct S2 { uint64_t cluster_payload; } S2;\n"
               "typedef struct S3 { uint32_t cluster; } S3;\n"
               "typedef struct S4 { uint32_t obj_cluster; } S4;\n"
               "typedef struct S5 { uint32_t free_cluster; } S5;\n")
        sf, _sn, _stwo = scan_root(sz, skip_dirs=set())
        size_hits = [d for d in sf if "cluster_payload" in d.get("detail", "")]
        # 从 detail 里取字段名：`结构体 X 字段 NAME 是地址语义却用 T` / `函数 f 形参 NAME …`
        addr_names = {m.group(1) for d in sf if d["rule"] == "R1"
                      for m in [re.search(r"(?:字段|形参)\s+([A-Za-z_]\w*)\s+是地址语义",
                                          d.get("detail", ""))] if m}
        ok.append(("尺寸词豁免（正例）：`uint32_t cluster_payload` 与 `uint64_t cluster_payload` "
                   "⇒ **都不红**（判为尺寸，不是地址）", len(size_hits) == 0,
                   str(["%s:%s %s" % (d["path"], d["line"], d["detail"]) for d in size_hits])))
        ok.append(("地址词仍红（负例①②）：`uint32_t cluster` 与 `uint32_t obj_cluster` ⇒ **仍红**",
                   {"cluster", "obj_cluster"} <= addr_names, "判红字段=%r" % (sorted(addr_names),)))
        # 负例③（Lead 2026-11-13 抓到的假绿形态）：`free` 是「空闲」不是「尺寸」⇒ 尾段 cluster ⇒ 必须红
        ok.append(("多义词不豁免（负例③）：`uint32_t free_cluster` ⇒ **仍红**",
                   "free_cluster" in addr_names, "判红字段=%r" % (sorted(addr_names),)))
        ok.append(("判为尺寸的理由可打印（`判为尺寸：名字含 payload`）",
                   any("判为尺寸" in why and "payload" in why for _n, why in SIZE_NOTES),
                   str(SIZE_NOTES[:3])))
    finally:
        shutil.rmtree(tmp, ignore_errors=True)
    bad_n = 0
    for label, cond, detail in ok:
        print(("OK  " + label) if cond else ("FAIL " + label + "  ← " + detail))
        bad_n += 0 if cond else 1
    print("自检：%d 项，失败 %d 项" % (len(ok), bad_n))
    return 1 if bad_n else 0


def main():
    ap = argparse.ArgumentParser(description="B3 位宽统一判据（只读；R1/R2/R3）")
    ap.add_argument("--self-test", action="store_true",
                    help="先证明检测器有牙（合成违规全红 / 合规零报）")
    ap.add_argument("--root", default=os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
    ap.add_argument("--include-design", action="store_true", help="连 fs-api-design 子模块一起扫")
    ap.add_argument("--include-windows-driver", action="store_true", help="连 windows-driver 一起扫")
    ap.add_argument("--all", action="store_true", help="判红范围含 test/ 与 tools/")
    ap.add_argument("--show-local", action="store_true")
    ap.add_argument("--quiet", action="store_true")
    a = ap.parse_args()
    if a.self_test:
        return self_test()
    # 构建产物目录（build/、zig 缓存）里会出现**生成的** hdr_check.c 一类探针文件：
    # 扫它们等于把构建产物当源码判红（且构建前后文件数会漂）⇒ 一律不扫。
    skip = {".git", "node_modules", "vm", "__pycache__", ".build", "build", "zig-cache",
            ".zig-cache", "zig-out"}
    if not a.include_design:
        skip.add("fs-api-design")
    if not a.include_windows_driver:
        skip.add("windows-driver")
    findings, nfiles, two = scan_root(a.root, skip_dirs=skip)
    return report(findings, nfiles, two, show_local=a.show_local, gate_all=a.all, quiet=a.quiet)


if __name__ == "__main__":
    sys.exit(main())
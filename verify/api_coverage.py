#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""api_coverage.py — 铁则 §17「API ↔ 实现 **双向完备**」的机器判据。

规范本体：meta 仓 `StFS开发包/10-公共约定.md` **§17**（2026-09-27 上级明令"写作一条铁则"）。
本脚本是它的**唯一实现点**，由 `verify/gate_all.py` 每次门禁调用。

四条判据（§17.3 逐条对应）
--------------------------
① **覆盖完备（上→下登记）**：`stfs.h` 里出现的每个对外面
   （操作码 / 函数表成员 / 格式版本常量）必须在 `verify/api-coverage.md` 有且只有一行；
   **新增对外面而没登记 ⇒ 判红**（这就是"上边有的下边得对得上"的登记面）。
② **归属可验（上→下对得上）**：登记了「实现符号」的行，该符号必须**真的出现在**「归属包」
   的源码里；状态为「已具备」的行还必须在**该包 `test/`** 下找到**取证标记**。
   任何一条对不上 ⇒ 判红（防"纸面已具备"）。
③ **无主即红（下→上）**：各包 `build.py` 的 `includes` / `link_only` 里出现的**跨包边**，
   必须在登记表「跨包面」小节里被分类（`API 提供` 或 `就近内部面`，且写明所有者）。
   出现未分类的跨包边 ⇒ 判红（防"实现里有、API 没有"的私有契约）。
④ **缺口只减不增（棘轮）**：状态既非「已具备」、也非「明确排除/延后」的行数
   **不得超过** `verify/api-coverage-baseline.txt`（「明确排除/延后」是判据 (a) 承认的终态）；
⑤ **排除/延后须签字（②c）**：标了「明确排除」或「延后」的行，其「取证/批次」列**必须写明
   理由**（非空、非占位）—— 否则判红。排除/延后不是免死金牌，是要写理由的登记。

（下列为原始四条判据的说明）
   的基线；要上调必须**同一次提交**里带 `COORDINATION.md` 的裁定行（与 §14.3 同一条纪律）。

用法
----
    python verify/api_coverage.py --emit         # 生成登记表骨架（机械建议，人工再修）
    python verify/api_coverage.py --self-test    # 判据自检（伪造违规必须红）
    python verify/api_coverage.py                # 正式判定（门禁用）
"""

from __future__ import annotations

import argparse
import re
import sys
# 临时目录统一走 verify/_tmpdir.py（0700 在受限令牌下不可用；见 verify/check_selftest_tmp.py）
# **自举**（统一写法，2026-11-13 Lead 派单）：`import _tmpdir` 只在"脚本目录恰好在 sys.path[0]"
# 时成立；被 `runpy`/别的包装器从别处调用就会 `ModuleNotFoundError`（drv-win 已经被咬过一次）。
# 这类"只在某种跑法下才炸"的缺陷靠人记不住 ⇒ 由 `check_selftest_tmp.py` 扫全仓强制。
import sys as _sys
import pathlib as _pl
_sys.path.insert(0, str(_pl.Path(__file__).resolve().parent))
import _tmpdir

# 控制台编码自适应：判定输出含「↔」等字符，Windows GBK 控制台会 UnicodeEncodeError 崩在汇总行**之前**
# （诚实要求：判据必须能把结论打出来）。只改输出编码，不动判定逻辑。
try:
    sys.stdout.reconfigure(encoding="utf-8")
except Exception:
    pass
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
API_H = REPO / "fs-api-design" / "stfs.h"
REGISTRY = REPO / "verify" / "api-coverage.md"
BASELINE = REPO / "verify" / "api-coverage-baseline.txt"

PKG_RE = re.compile(r"^(\d\d-|[ABD]0-)")

#: 状态词汇（六种）。前四态之外新增两态是**上级判据 (a) 的原文要求**：
#: 「每条对外面要么有实现、要么**显式登记"明确排除/延后"**」。
#: 两态**不计入缺口**，但必须写明理由 —— 由判据②c 把关（见下）。
ST_OK = "已具备"
ST_NO_ENGINE = "未具备"          # 引擎都没有
ST_NO_ASSEMBLE = "未装配"        # 引擎有、对外表没接（E1/E2 批次）
ST_NO_ALIGN = "未对齐"           # 两侧都有、名字/取值还没对齐（批 2）

GAP_STATES = (ST_NO_ENGINE, ST_NO_ASSEMBLE, ST_NO_ALIGN)

#: 「显式排除 / 显式延后」：**终态**，与缺口区分（判据 (a) 原文允许）。
#: 二者必须写明理由（判据②c），否则判红。
ST_EXCLUDED = "明确排除"          # 一期范围外（如：实机 EFI 引导已移出验收）
ST_DEFERRED = "延后"              # 在计划内但不在本批（如：需 API MINOR、批 2 别名对齐）
EXEMPT_STATES = (ST_EXCLUDED, ST_DEFERRED)

#: 跨包边的**就近归属与依据**（§17.2 就近原则；12 条全部人工核过）。
#: 依据摘要见 `交接报告/API缺口审计与裁定.md` §1.2 与 `COORDINATION.md` §7 #106。
EDGE_OWNER: dict[tuple[str, str], str] = {
    ("30-存储抽象层", "20-兼容层与安全路径"): "包 20 `safepath.h` / `stfs_disk_layout.h`（L0/L1 原语唯一所有者）",
    ("40-元数据引擎", "20-兼容层与安全路径"): "包 20（L1 原语与 `stfs_safe_*` 结构）",
    ("40-元数据引擎", "30-存储抽象层"): "包 30 `stfs_storage_layout.h`（簇头 / 几何 / 位图）",
    ("50-日志体系与恢复", "20-兼容层与安全路径"): "包 20（L1 原语）",
    ("50-日志体系与恢复", "30-存储抽象层"): "包 30（几何 / 区域划分 `stfs_st_zone_plan`，`W2` 裁定归 30）",
    ("50-日志体系与恢复", "40-元数据引擎"): "包 40 `meta.h` / `stfs_meta_layout.h`（元数据对象与表）",
    ("50-日志体系与恢复", "70-文件块与分配"): "包 70 `stfs_block_alloc.h`（块分配与回收）",
    ("90-程序文件夹优化", "70-文件块与分配"): "包 70（跨包方向 `90 → 70`；`COORDINATION.md` §7 #106 已裁定）",
    ("05-API装配层", "80-翻译层与热缓存"): "包 80 stfs_translate.h（per-volume 实例：热缓存 / 世代映射 / 数据面 ring）。方向 05 -> 80：05 在 volume_open 里把 80 的实例绑到调用方存储的 aux 段（紧邻主段，见 assembly.c 的 EA_MAIN_BYTES / EA_AUX_BYTES），供 subject_invalidate 转调。2026-11-12 引入（接 subject_invalidate 时新增的边），80 的 5 个源因此进了 05 的 sources 与内核 libsrc.manifest（批次 8）",
    ("A0-Windows集成层", "05-API装配层"): "包 05 的装配面是 `stfs.h` 对外面的**唯一装配者**；A0 只经装配面取表并按闭包链接，不重写实现（`A0-Windows集成层/build.py` 照抄包 05 的 `SPEC`）。该边由 `c40eb0f`（T14 `C-44`）引入时漏登记，2026-10-01 按就近原则补登记。",
    ("B0-EFI只读驱动", "20-兼容层与安全路径"): "包 20（L4 安全路径面 `stfs_safepath_v1_t`）",
    ("B0-EFI只读驱动", "70-文件块与分配"): "包 70（`AC-B0.12` 用真 `defrag` 作器具，不进交付面）",
    ("D0-卷与分区管理", "20-兼容层与安全路径"): "包 20（卷定位 / 引导表）",
    ("D0-卷与分区管理", "30-存储抽象层"): "包 30（几何 / 扇区单位 `STFS_ST_SECTOR_BYTES`）",
    ("D0-卷与分区管理", "40-元数据引擎"): "包 40（`stfs_meta_ledger_format` 格式化入口）",
    ("D0-卷与分区管理", "50-日志体系与恢复"): "包 50（日志区布局与初始化：格式化**必须**按 50 的布局写日志区头，"
                                     "不得自建第二份；D0 的 `stale_tokens` 已把 `journal.h` / "
                                     "`stfs_journal_layout.h` 列为禁区，见 `AC-D0.23`）",
    # —— W3（父日志条目布局 → 80/90 接线）新增 6 条，2026-10-06 按 §17.2 就近原则登记 ——
    ("80-翻译层与热缓存", "50-日志体系与恢复"): "包 50 `stfs_journal_layout.h`（父日志条目布局唯一所有者："
                                     "偏移 `child_cluster`(+0) 与类型标记 `type`(+11) 同簇，`AC-80.12` 的判据来源）。"
                                     "80 只 `#include` 该公开头、**不复制布局数字、不链接 50 的实现**（单一真源）。",
    ("80-翻译层与热缓存", "20-兼容层与安全路径"): "包 20（L0/L1 原语与盘上布局头 `stfs_disk_layout.h`："
                                     "80 的布局断言需要盘上记录的固定宽度/对齐口径）",
    ("80-翻译层与热缓存", "30-存储抽象层"): "包 30 `stfs_storage_layout.h`（簇头与几何：簇载荷字节数是"
                                     "「同簇容量」推导的输入，`AC-80.12` 三档 4/16/64 KiB 复算据此）",
    ("90-程序文件夹优化", "50-日志体系与恢复"): "包 50 `stfs_journal_layout.h`（父日志条目 `type` 字节三值域 + "
                                     "起始簇/簇数：`AC-90.1~.5` 的落盘侧、`AC-90.12` 的长期稳定区落盘均按 50 的布局；"
                                     "90 只 `#include`、不复制、不链接实现）",
    ("90-程序文件夹优化", "20-兼容层与安全路径"): "包 20（L1 原语与盘上布局口径；90 落盘读回需要同一份固定宽度）",
    ("90-程序文件夹优化", "30-存储抽象层"): "包 30（几何 / 扇区与簇单位：稳定区的簇数与字节换算）",
}

#: **语义等价映射**：机械检索找不到同名符号、但引擎确实在别处的那些面 —— **每条都人工核过**。
#: 依据：`交接报告/API缺口审计与裁定.md` §1.2/§5.3。
SYN: dict[str, tuple[str, str]] = {
    "safepath": ("20-兼容层与安全路径", "（get_safepath_v1）"),
    "safe_verify": ("20-兼容层与安全路径", "（verify_crc32c）"),
    "boot_table": ("20-兼容层与安全路径", "（boot_table_parse）"),
    "ledger_parse": ("20-兼容层与安全路径", "（ledger_parse）"),
    "kernel_read": ("20-兼容层与安全路径", "（kernel_read）"),
    "event_append": ("20-兼容层与安全路径", "（event_append）"),
    "subject_gen_map": ("80-翻译层与热缓存", "（gen_map_current）"),
    "subject_invalidate": ("80-翻译层与热缓存", "（subject_invalidate）"),
    "dir_set_program_folder": ("90-程序文件夹优化", "（prog_mark_set）"),
    "device_health": ("30-存储抽象层", "（st_device_health）"),
    "bad_sector_report": ("30-存储抽象层", "（st_bad_sector_report）"),
}

#: **就近原则的所有者优先表**（按 token 子串匹配，先匹配先生效）。
#: 依据：meta 仓 `10-公共约定.md` §17.2 + `交接报告/API缺口审计与裁定.md` §5.3。
#: 为什么需要它：全局"第一个命中"会把**消费者**当所有者（实测 `file_read` 会命中
#: `B0` 的 `stfs_b0_file_read`，而所有者是 `40`）。
PREF: tuple[tuple[str, str], ...] = (    ("volume_format", "D0-卷与分区管理"),
    ("format_version", "20-兼容层与安全路径"),
    ("info", "A0-Windows集成层"),                  # 库信息 = 装配层（E1）
    ("volume_", "40-元数据引擎"),
    ("txn_", "40-元数据引擎"),
    ("snapshot_", "40-元数据引擎"),
    ("subvol_", "40-元数据引擎"),
    ("subject_invalidate", "80-翻译层与热缓存"),
    ("subject_gen_map", "80-翻译层与热缓存"),
    ("subject_", "40-元数据引擎"),
    ("file_", "40-元数据引擎"),
    ("dir_", "40-元数据引擎"),
    ("fs_check", "40-元数据引擎"),
    ("progress", "40-元数据引擎"),
    ("checkpoint", "50-日志体系与恢复"),
    ("window_", "50-日志体系与恢复"),
    ("event_append", "20-兼容层与安全路径"),
    ("event_", "50-日志体系与恢复"),
    ("defrag", "70-文件块与分配"),
    ("compact", "70-文件块与分配"),
    ("reclaim", "70-文件块与分配"),
    ("alloc", "70-文件块与分配"),
    ("bad_sector", "30-存储抽象层"),
    ("device_health", "30-存储抽象层"),
    ("boot_table", "20-兼容层与安全路径"),
    ("boot_", "B0-EFI只读驱动"),
    ("safe_", "20-兼容层与安全路径"),
    ("sector_", "20-兼容层与安全路径"),
    ("ledger_", "20-兼容层与安全路径"),
    ("kernel_read", "20-兼容层与安全路径"),
    ("safepath", "20-兼容层与安全路径"),
    ("batch", "80-翻译层与热缓存"),
    ("ring", "80-翻译层与热缓存"),
    ("prog", "90-程序文件夹优化"),
)

PASS = 0
FAIL = 0


def check(cond: bool, label: str, detail: str = "") -> None:
    global PASS, FAIL
    if cond:
        PASS += 1
        print(f"  OK    {label}")
    else:
        FAIL += 1
        print(f"  FAIL  {label}" + (f"  —— {detail}" if detail else ""))


# ---------------------------------------------------------------- 读取两侧事实

def _api_table_body(t: str) -> str:
    """截出 `typedef struct stfs_api_v1 { … }` 的**结构体体**（花括号配对，不看缩进）。

    为什么要截（2026-11-12 实测）：`函数表成员` 原来是对**整个 stfs.h** 跑
    `\\(\\*\\s*(name)\\s*\\)` 正则 ⇒ 把 `stfs_kernel_v1_t`（内核子表 **27** 个成员：
    `slots_attach` / `name_fold_eq` / `blk_alloc_*` / `journal_*_ex` / `smart_poll` …）
    和 `stfs_safepath_v1_t`（L4 安全路径子表）的成员**全都算成了"对外面"**。

    它们不是"上边有的"：**只能经 `kernel()` / `safepath()` 取到**，逐条登记表分别在
    `05-API装配层/verify/kernel-coverage.md` 与包 20 的覆盖登记里。混进来之后，判据①
    就再也答不出它存在的唯一问题 —— "**新增对外面有没有人管**"（缺口里混着 27 条子表成员，
    60 里只数得出 33 条真面）。

    找不到该结构体（自检夹具、老版本头）时**退回整份文本**：宁可按旧口径判，也不要静默空集
    （空集会让判据①恒绿 —— 那是最坏的失败方式）。
    """
    m = re.search(r"typedef\s+struct\s+stfs_api_v1\b[^{]*\{", t)
    if not m:
        return t
    depth = 0
    for i in range(m.end() - 1, len(t)):
        if t[i] == "{":
            depth += 1
        elif t[i] == "}":
            depth -= 1
            if depth == 0:
                return t[m.end():i]
    return t[m.end():]


def read_api_faces() -> dict[str, list[str]]:
    """从 `stfs.h` 抽四类对外面（这正是"上边有的"）。

    ⚠️ `函数表成员` **只在 `stfs_api_v1_t` 结构体内抽**（见 `_api_table_body`）：
    内核子表与安全路径子表的成员不在此列，它们各自的覆盖登记表负责。
    """
    t = API_H.read_text(encoding="utf-8", errors="replace")
    body = _api_table_body(t)
    return {
        "操作码": sorted(set(re.findall(r"(?m)^\s*(STFS_OP_[A-Z0-9_]+)\s*=", t))),
        "函数表成员": sorted(set(re.findall(r"\(\*\s*([a-z_][A-Za-z0-9_]*)\s*\)", body))),
        "格式版本常量": sorted(set(re.findall(r"(?m)^#define\s+(STFS_FORMAT_VERSION_[A-Z0-9_]+)", t))),
        "能力位（族）": ["STFS_CAP_*"],
        "卷属性位（族）": ["STFS_VOLATTR_*"],
        "特性位（族）": ["STFS_FEATURE_*"],
        "格式化标志位（族）": ["STFS_FORMAT_*"],
    }


def pkg_dirs() -> list[Path]:
    return sorted(p for p in REPO.iterdir() if p.is_dir() and PKG_RE.match(p.name))


def strip_comments(t: str) -> str:
    """去掉 `/* */` 与 `//`：**注释里提到某个名字不算实现**（否则判据②会被糊弄）。"""
    t = re.sub(r"/\*.*?\*/", " ", t, flags=re.S)
    return re.sub(r"(?m)//.*$", " ", t)


def pkg_sources(pkg: Path) -> str:
    out = []
    for pat in ("*.c", "*.h"):
        for f in sorted(pkg.glob(pat)):
            out.append(strip_comments(f.read_text(encoding="utf-8", errors="replace")))
    return "\n".join(out)


def pkg_tests(pkg: Path) -> str:
    d = pkg / "test"
    if not d.is_dir():
        return ""
    out = []
    for pat in ("*.c", "*.py"):
        for f in sorted(d.rglob(pat)):
            out.append(f.read_text(encoding="utf-8", errors="replace"))
    return "\n".join(out)


def cross_pkg_edges() -> set[tuple[str, str]]:
    """各包 build.py 里的**跨包**边：`(消费者包, 提供者包)`。

    `includes` / `link_only` 里常写的是 **目录常量**（`_SAFEPATH_DIR` 之类），
    所以必须先把 build.py 里 `_XXX_DIR = "…"` 的映射解出来再判，否则边全被漏掉
    （漏掉的后果是"无主即红"这条判据形同虚设 —— 门禁自检会抓这个）。
    """
    edges: set[tuple[str, str]] = set()
    names = {p.name for p in pkg_dirs()}
    for p in pkg_dirs():
        b = p / "build.py"
        if not b.exists():
            continue
        t = b.read_text(encoding="utf-8", errors="replace")
        consts = dict(re.findall(r'(?m)^(_[A-Z][A-Z0-9_]*)\s*=\s*"([^"]+)"', t))
        for m in re.finditer(r"(includes|link_only)\s*=\s*\[(.*?)\]", t, re.S):
            body = m.group(2)
            for raw in re.findall(r'"[^"]*"|[A-Za-z_][\w.]*', body):
                tok = raw.strip('"')
                tok = consts.get(tok, tok)
                for n in names:
                    if n != p.name and (tok == n or tok.startswith(n + "/")):
                        edges.add((p.name, n))
    return edges


# ---------------------------------------------------------------- 登记表解析

def parse_registry() -> tuple[dict[str, dict], list[tuple[str, str, str, str]]]:
    """返回 `{面: 行}` 与跨包面 `[(消费者, 提供者, 分类, 所有者)]`。"""
    rows: dict[str, dict] = {}
    edges: list[tuple[str, str, str, str]] = []
    if not REGISTRY.exists():
        return rows, edges
    section = ""
    for line in REGISTRY.read_text(encoding="utf-8", errors="replace").splitlines():
        if line.startswith("## "):
            section = line[3:].strip()
            continue
        if not line.startswith("|"):
            continue
        cells = [c.strip().strip("`") for c in line.strip("|").split("|")]
        # A 段 6 列、B 段 4 列；表头与分隔行（`---`）一律跳过。
        if len(cells) < 4 or set(cells[0]) <= set(":- ") or cells[0] in ("面", "消费者包"):
            continue
        if section.startswith("A"):
            if len(cells) < 5:
                continue
            rows[cells[0]] = {"类别": cells[1], "归属包": cells[2],
                              "实现符号": cells[3], "状态": cells[4],
                              "取证": cells[5] if len(cells) > 5 else ""}
        elif section.startswith("B"):
            if len(cells) < 4:
                continue
            edges.append((cells[0], cells[1], cells[2], cells[3]))
    return rows, edges


def parse_baseline_entries() -> dict[str, dict]:
    """解析基线文件里的**具名缺口**：每行 `- <面> | 类=… | owner=… | 时点=… | 理由=…`。

    为什么不用"一个数字"（2026-11-12 改口径）：数字吸收的是**任意**未装配行 ⇒ 将来
    任何新面都会被旧数字吞掉，棘轮就退化成"**把缺口冻结成绿**"。具名条目只吸收
    **点名的那几条**，新面照样红 —— 这才是棘轮的本意（只减不增，且减的是**已知**的）。
    """
    out: dict[str, dict] = {}
    if not BASELINE.exists():
        return out
    for line in BASELINE.read_text(encoding="utf-8", errors="replace").splitlines():
        s = line.strip()
        if not s.startswith("- "):
            continue
        parts = [p.strip() for p in s[2:].split("|")]
        name = parts[0].strip("` ")
        if not name:
            continue
        rec: dict[str, str] = {}
        for p in parts[1:]:
            if "=" in p:
                k, v = p.split("=", 1)
                rec[k.strip()] = v.strip()
        out[name] = rec
    return out


# ---------------------------------------------------------------- --emit

def emit() -> int:
    faces = read_api_faces()
    pkgs = pkg_dirs()
    src = {p.name: pkg_sources(p) for p in pkgs}
    lines = [
        "# API ↔ 实现 覆盖登记表（铁则 §17 的机器判据输入）",
        "",
        "> **本表由 `verify/api_coverage.py` 判定**（`gate_all.py` 每次门禁调用）。",
        "> 状态词汇只允许四种：`已具备` / `未具备` / `未装配` / `未对齐`；",
        "> 除 `已具备` 与「明确排除/延后」外都算缺口，进棘轮计数；后两态须写理由（判据②c）。",
        "> **新增对外面必须在此登记**，否则门禁判红（§17.3 判据①）。",
        "",
        "## A. 对外面登记（上 → 下）",
        "",
        "| 面 | 类别 | 归属包 | 实现符号 | 状态 | 取证/批次 |",
        "| :--- | :--- | :--- | :--- | :--- | :--- |",
    ]

    def find(token: str) -> tuple[str, str]:
        """按**就近原则**先定所有者（规则在谁手里），再在该包里找实现符号。

        为什么不能"全局搜索第一个命中"：那会把**消费者**当所有者
        （实测：`file_read` 会命中 `B0` 的 `stfs_b0_file_read`，而所有者是 `40`）。
        找不到精确符号时记 `（待接线）` 占位 —— 判据②**不校验占位符**，但它计入缺口棘轮。
        """
        if not token:
            return "—", "—"
        if token in SYN:
            return SYN[token]
        owner = next((o for sub, o in PREF if sub in token), None)
        if owner is None or owner not in src:
            owner = next((p.name for p in pkgs if re.search(rf"_{re.escape(token)}\b", src[p.name])),
                         "—")
        if owner == "—":
            return "—", "—"
        if re.search(rf"_{re.escape(token)}\b", src[owner]):
            return owner, f"（{token}）"
        last = token.split("_")[-1]
        if len(last) >= 4 and re.search(rf"_{re.escape(last)}\b", src[owner]):
            return owner, f"（{last}）"
        # 前缀命中（如 safepath → _safepath_v1）：要求**足够长的词**，否则 `check`/`read`
        # 这类通用词会把"没实现"糊成"已具备"（判据②的牙齿就没了）。
        if len(last) >= 6 and re.search(rf"_{re.escape(last)}", src[owner]):
            return owner, f"（{last}*）"
        return owner, "（待接线）"

    for cat in ("操作码", "函数表成员", "格式版本常量",
                "能力位（族）", "卷属性位（族）", "特性位（族）", "格式化标志位（族）"):
        for face in faces[cat]:
            if cat == "操作码":
                token = face[len("STFS_OP_"):].lower()
            elif cat == "函数表成员":
                token = face
            elif cat == "格式版本常量":
                token = ""
            else:
                lines.append(f"| `{face}` | {cat} | （家族，见判据①计数） | — | "
                             f"{ST_NO_ASSEMBLE} | E1 装配 |")
                continue
            owner, sym = find(token)
            real = sym not in ("—", "（待接线）")
            if face == "STFS_OP_NONE":
                st, owner, sym = ST_OK, "—", "—"          # 哨兵：无操作，无需实现
            elif cat == "函数表成员":
                # 铁则要求"端到端对得上"；**整张函数表尚未装配** ⇒ 每个成员都是缺口（E1）。
                st = ST_NO_ASSEMBLE
            elif cat == "格式版本常量":
                st, owner, sym = ST_NO_ALIGN, "20/30/40/50 各一份", "（待别名对齐，批 2）"
            else:
                # 操作码：引擎找到 ⇒ 只差装配（E1）；没找到 ⇒ 要新写实现（E2）。
                st = ST_NO_ASSEMBLE if real else ST_NO_ENGINE
            batch = "E1 装配" if st == ST_NO_ASSEMBLE else (
                "E2 补实现" if st == ST_NO_ENGINE else ("批 2 别名对齐" if st == ST_NO_ALIGN else "—"))
            lines.append(f"| `{face}` | {cat} | {owner} | {sym} | {st} | {batch} |")

    lines += [
        "",
        "## B. 跨包面（下 → 上）",
        "",
        "> 每个跨包边必须分类：`API 提供`（走 `stfs.h` 的对外面）或 `就近内部面`（规则归属唯一，"
        "调用方只调用不重写）。**未分类的跨包边 ⇒ 门禁判红**（§17.3 判据③）。",
        "",
        "| 消费者包 | 提供者包 | 分类 | 所有者/依据 |",
        "| :--- | :--- | :--- | :--- |",
    ]
    for a, b in sorted(cross_pkg_edges()):
        lines.append(f"| {a} | {b} | 就近内部面 | "
                     f"{EDGE_OWNER.get((a, b), '（待填：提供者公开头 + 依据）')} |")

    lines += ["", "## C. 缺口棘轮", "",
              "基线见 `verify/api-coverage-baseline.txt`；缺口数只减不增（§17.3 判据④）。", ""]
    REGISTRY.write_text("\n".join(lines), encoding="utf-8")
    print(f"已生成 {REGISTRY}（{len(faces['操作码'])} 操作码 + {len(faces['函数表成员'])} 成员 "
          f"+ {len(faces['格式版本常量'])} 格式版本常量 + 4 个族行）")
    return 0


# ---------------------------------------------------------------- 判定

def judge(emit_hint: bool = False) -> int:
    print("=== 铁则 §17：API ↔ 实现 双向完备 ===")
    if not API_H.exists():
        print("  FAIL  找不到 fs-api-design/stfs.h（子模块未就位）")
        return 1
    faces = read_api_faces()
    rows, reg_edges = parse_registry()
    pkgs = pkg_dirs()
    src = {p.name: pkg_sources(p) for p in pkgs}
    tst = {p.name: pkg_tests(p) for p in pkgs}

    # ① 覆盖完备
    missing = []
    for cat, items in faces.items():
        for face in items:
            if face not in rows:
                missing.append(f"{cat}:{face}")
    check(not missing, "① 覆盖完备：stfs.h 的每个对外面都在登记表里有一行",
          f"缺 {len(missing)} 项：{', '.join(missing[:6])}{' …' if len(missing) > 6 else ''}")

    # ② 归属可验
    bad_sym, bad_ev, ok_rows = [], [], 0
    for face, r in rows.items():
        sym = r["实现符号"]
        if sym in ("—", "") or sym.startswith("（待"):
            continue
        token = re.sub(r"[（）()*\s]", "", sym)
        owner = r["归属包"]
        for cand in (owner, *[p.name for p in pkgs]):
            if cand in src and cand != "—" and token and re.search(
                    rf"_{re.escape(token)}", src[cand]):
                break
        else:
            bad_sym.append(f"{face}→{owner}/{sym}")
            continue
        if r["状态"] == ST_OK:
            ok_rows += 1
            mark = re.sub(r"^.*?→", "", face) or face
            if token and token not in tst.get(owner, ""):
                bad_ev.append(f"{face}({owner})")
    check(not bad_sym, "②a 归属可验：登记的实现符号真的出现在归属包里",
          f"{len(bad_sym)} 条对不上：{', '.join(bad_sym[:5])}")
    check(not bad_ev, "②b 取证可验：标「已具备」的行在归属包 test/ 下有取证标记",
          f"{len(bad_ev)} 条缺取证：{', '.join(bad_ev[:5])}")

    # ②c 排除/延后须签字（新增牙：新增状态不能成为免死金牌）
    bad_sig = []
    for face, r in rows.items():
        if r["状态"] not in EXEMPT_STATES:
            continue
        note = (r.get("取证") or "").strip()   # 行字典的第 6 列键名是「取证」
        if (not note) or note in ("—", "-") or note.startswith("（待"):
            bad_sig.append(f"{face}({r['状态']})")
    check(not bad_sig,
          "②c 排除/延后须签字：标「明确排除/延后」的行必须写明理由",
          f"{len(bad_sig)} 条未写理由：{', '.join(bad_sig[:5])}")

    # ③ 无主即红
    derived = cross_pkg_edges()
    registered = {(a, b) for a, b, _c, _o in reg_edges}
    unclassified = sorted(derived - registered)
    check(not unclassified, "③ 无主即红：跨包边全部已分类（API 提供 / 就近内部面）",
          f"未分类 {len(unclassified)} 条：{['→'.join(u) for u in unclassified[:5]]}")
    unknown_owner = [f"{a}→{b}" for a, b, c, o in reg_edges if not o or o.startswith("（待填")]
    check(not unknown_owner, "③b 跨包边的「所有者/依据」不许留空",
          f"{len(unknown_owner)} 条待填：{', '.join(unknown_owner[:5])}")

    # ④ 缺口棘轮：只吸收**具名**缺口（数字口径会吞掉新面 ⇒ "把缺口冻结成绿"）
    gaps = [f for f, r in rows.items()
            if r["状态"] != ST_OK and r["状态"] not in EXEMPT_STATES]
    known = parse_baseline_entries()
    unlisted = [g for g in gaps if g not in known]
    check(not unlisted,
          "④ 缺口棘轮：未具名的新缺口为零（基线只吸收**点名**的条目，不是'任何未装配'）",
          f"新增 {len(unlisted)} 条：{', '.join(unlisted[:6])}")
    stale = [k for k in known if k not in gaps]
    check(not stale,
          "④b 基线必须跟着收口：已经不再是缺口的条目要从基线删掉"
          "（否则白名单将来会把**回归**吞掉）",
          f"过期 {len(stale)} 条：{', '.join(stale[:6])}")
    base = 0
    if BASELINE.exists():
        nums = re.findall(r"(?m)^\s*(\d+)\s*$", BASELINE.read_text(encoding="utf-8"))
        base = int(nums[-1]) if nums else 0
    # **必须打印**（Lead 2026-11-12 硬约束①）：抬基线 != 把缺口藏起来，区别就在这一行。
    cnt: dict[str, int] = {}
    for g in gaps:
        if g in known:
            k = known[g].get("类", "?")
            cnt[k] = cnt.get(k, 0) + 1
    print(f"  —— 已知缺口 {len(gaps)}（A 类 {cnt.get('A', 0)} / B 类 {cnt.get('B', 0)}"
          f" / 操作码 {cnt.get('OP', 0)}）")

    print(f"  —— 登记行 {len(rows)}：已具备 {ok_rows}、缺口 {len(gaps)}（具名 {len(known)}）；"
          f"跨包边 {len(derived)} 条；基线数字 {base}（仅供参考，判定用**具名白名单**）")
    return 0 if FAIL == 0 else 1


def self_test() -> int:
    """判据自检：**真的调用 `judge()`**。

    旧实现（2026-11-11 前）把四条判据**手抄了一遍**作用在合成 dict 上，还带一条
    `check(3 > 2, …)` 的字面量断言 —— 改坏 `judge()` 自检照样打印「通过 7，失败 0」，
    等于没有牙。现在把 `API_H` / `REGISTRY` / `BASELINE` 指到临时夹具，
    **直接跑正式判据 `judge()`** 并断言它的结论：负例必须红、正例必须绿。
    """
    import contextlib
    import io
    import tempfile

    global API_H, REGISTRY, BASELINE, PASS, FAIL
    saved = (API_H, REGISTRY, BASELINE)
    real = REGISTRY.read_text(encoding="utf-8", errors="replace") if REGISTRY.exists() else ""
    # **正例必须带真基线**（2026-11-13 修）：④ 的棘轮是"**具名**缺口为零"，不是"缺口数为 0"。
    # 旧正例用 `base_text="0"` ⇒ 只要真登记表里还有被基线**点名吸收**的未具备行，正例就红 ——
    # 于是这条自检在"缺口从 0 变成 >0"的那一天**静默变红**，而它本该证明"判据不误伤真登记表"。
    real_base = (BASELINE.read_text(encoding="utf-8", errors="replace")
                 if BASELINE.exists() else "")

    def run_judge(api_text: str, reg_text: str, base_text: str = "0") -> tuple[int, str]:
        # **必须 global**：judge() 读的是模块级 API_H/REGISTRY/BASELINE；少了这句
        # 只会改 run_judge 的局部名 ⇒ judge() 照旧扫真仓 ⇒ 负例全绿（这个坑真踩过一次）。
        global API_H, REGISTRY, BASELINE, PASS, FAIL
        with _tmpdir.tmpdir() as td:
            d = Path(td)
            (d / "stfs.h").write_text(api_text, encoding="utf-8")
            (d / "reg.md").write_text(reg_text, encoding="utf-8")
            (d / "base.txt").write_text(base_text, encoding="utf-8")
            API_H, REGISTRY, BASELINE = d / "stfs.h", d / "reg.md", d / "base.txt"
            PASS = FAIL = 0
            buf = io.StringIO()
            try:
                with contextlib.redirect_stdout(buf):
                    rc = judge()
            finally:
                API_H, REGISTRY, BASELINE = saved
        return rc, buf.getvalue()

    print("=== 判据自检（真调 judge()：伪造违规必须红）===")
    # 自检自己的计数**不能**用模块级 PASS/FAIL：judge() 每跑一次都会重置并累加它们。
    mine: list[tuple[str, bool, str]] = []

    def want(cond: bool, label: str, detail: str = "") -> None:
        # 形参顺序必须是 (cond, label)：反过来会让"传进来的字符串"当条件 ⇒ 恒真（自己踩过）
        mine.append((label, cond, detail))
        print(f"  {'OK  ' if cond else 'FAIL'} {label}" + (f"  —— {detail}" if detail and not cond else ""))

    # 正例锚点取**真实已登记**的操作码：正例必须走真登记表，否则判据③的跨包边对不上。
    rows, _e = parse_registry()
    op = next((k for k in rows if k.startswith("STFS_OP_")), None)
    if op is None:
        want(False, "夹具准备：登记表里能找到 STFS_OP_* 行", "登记表为空？")
        return 1
    # 判据③需要真实跨包边分类 ⇒ 把真表的 B 段接到每个假 A 段后面
    bpart = real[real.find("## B"):] if "## B" in real else ""

    # ① 负例：未登记的对外面 ⇒ 判据①必须红
    rc, out = run_judge(f"{op} = 1,\nSTFS_OP_UNREGISTERED_FAKE = 2,\n", real)
    want(rc == 1 and "① 覆盖完备" in out and "FAIL" in out,
          "自检①：未登记的对外面 ⇒ judge() 判红（真走了判据①）", f"rc={rc}")

    # ② 负例：标「已具备」但归属包里没有该实现符号 ⇒ 判据②a 必须红
    bad_reg = ("## A 对外面登记\n\n| 面 | 类别 | 归属包 | 实现符号 | 状态 | 取证 |\n"
               "| :-- | :-- | :-- | :-- | :-- | :-- |\n"
               f"| `{op}` | 操作码 | 20-兼容层与安全路径 | （no_such_symbol_xyz） | 已具备 | — |\n")
    rc, out = run_judge(f"{op} = 1,\n", bad_reg + "\n" + bpart)
    want(rc == 1 and "②a 归属可验" in out and "FAIL" in out,
          "自检②：归属包里找不到实现符号 ⇒ judge() 判红（防纸面已具备）", f"rc={rc}")

    # ④ 负例：缺口行数超过基线 ⇒ 棘轮必须红（旧实现在这里是字面量 check(3 > 2, …)）
    gap_reg = ("## A 对外面登记\n\n| 面 | 类别 | 归属包 | 实现符号 | 状态 | 取证 |\n"
               "| :-- | :-- | :-- | :-- | :-- | :-- |\n"
               f"| `{op}` | 操作码 | 20-兼容层与安全路径 | （sp_crc32c） | 未具备 | — |\n")
    rc, out = run_judge(f"{op} = 1,\n", gap_reg + "\n" + bpart, base_text="0")
    want(rc == 1 and "④ 缺口棘轮" in out and "FAIL" in out,
          "自检④：缺口数超过基线 ⇒ judge() 判红（棘轮有牙）", f"rc={rc}")

    # ②c 负例：标「明确排除」却不写理由 ⇒ 必须红
    ex_reg = ("## A 对外面登记\n\n| 面 | 类别 | 归属包 | 实现符号 | 状态 | 取证 |\n"
              "| :-- | :-- | :-- | :-- | :-- | :-- |\n"
              f"| `{op}` | 操作码 | — | — | {ST_EXCLUDED} |  |\n")
    rc, out = run_judge(f"{op} = 1,\n", ex_reg + "\n" + bpart)
    want(rc == 1 and "②c 排除/延后须签字" in out and "FAIL" in out,
          "自检②c：标「明确排除」却没写理由 ⇒ judge() 判红", f"rc={rc}")

    # 正例：真登记表 + 真基线 + 只声明已登记的对外面 ⇒ 必须绿（防把判据修成恒红）。
    # 注意：基线必须是**真**的那份（见上面 real_base 的说明），否则这条正例会在缺口>0 时误红。
    rc, out = run_judge(f"{op} = 1,\n", real, base_text=real_base)
    want(rc == 0, "自检正例：真登记表+真基线+已登记的对外面 ⇒ judge() 判绿（不误伤）", f"rc={rc}")

    bad = [m for m in mine if not m[1]]
    print(f"  —— 自检通过 {len(mine) - len(bad)}，失败 {len(bad)}")
    return 0 if not bad else 1


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--emit", action="store_true", help="生成登记表骨架")
    ap.add_argument("--self-test", action="store_true", help="判据自检")
    a = ap.parse_args()
    if a.emit:
        return emit()
    if a.self_test:
        return self_test()
    rc = judge()
    print(f"\n==== api_coverage：通过 {PASS} 项，失败 {FAIL} 项 ====")
    return rc


if __name__ == "__main__":
    sys.exit(main())
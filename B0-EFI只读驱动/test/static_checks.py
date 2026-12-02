#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
static_checks.py — B0 的三条**静态**机器判据（AC-B0.4 / AC-B0.6 / AC-B0.13）
============================================================================
归属：开发包 `B0-EFI只读驱动`（`test/` 下的验收器具）。

为什么不塞进 `build.py`：`build.py` 只是 `verify/stfs_pkg.py` 六阶段的**适配器**，
本包不改共享库；这三条又都需要"阶段一调用图/行数"这类**本包特有**的判据，
故独立成脚本，并**带着自己的自检**（每条判据都喂一份已知坏样本，必须被抓到）。

判据
----
`AC-B0.4` 引导路径**不调用任何用户态恢复流程**（调用图检查）：
    · 本包声明的实现源/头里不得出现恢复类模块符号（重放/检查点/跨文件区/日志写路径）；
    · `link_only` 闭包**只允许**包 20 的源（阶段一只用到主总账 → 引导表 → 内核文件）；
    · `includes` **只允许**包 20 的目录。
`AC-B0.6` 无运行期断言；所有分支有错误返回：
    · 大小写敏感地扫 `assert`（与 `build.py` 阶段 5 同一口径，注释里出现也算）；
    · 不得出现 `abort(` / `exit(` / `panic` / `longjmp` / `_Exit`（无返回路径的终止）。
`AC-B0.13` 新代码量**显著小于** 1300 行（说明职责已划清：1300 行是包 20 的基线）
——**协调裁定 1（2026-09-26）双度量 + 上限，三条都判**：
    · **② 主判据** = 本包**自有实现源**（`SPEC.sources`）的非空、非注释行 `L_impl`
      ≤ `build.py` 的 `CODE_BUDGET`（= 1300 × 2/3 = 866；阈值只此一处，本脚本从
      `build.py` 读，防漂移）；
    · **③ 防作弊上限** = 实现源 + 本包自有头 `L_total` ≤ `build.py` 的 `TOTAL_CAP`
      （= 1200）——防"把函数体挪进头里"让 `L_impl` 变小而固件编进去的代码一行没少；
    · **① 首批登记口径**（实现源 + 自有头 < 1300）**继续保留并判定**（沿用首批判据，未改）；
    · 另加**定性**防作弊面：头里不得有**实现**（`static inline` / 函数体）——与 ③ 的
      定量上限成对。

用法：
    python B0-EFI只读驱动/test/static_checks.py
"""

from __future__ import annotations

import re
import sys
from pathlib import Path

PKG = Path(__file__).resolve().parent.parent
REPO = PKG.parent
sys.path.insert(0, str(REPO / "verify"))

_build = PKG / "build.py"
_ns: dict = {"__name__": "_spec_only", "__file__": str(_build)}
exec(compile(_build.read_text(encoding="utf-8"), str(_build), "exec"), _ns)
SPEC = _ns["SPEC"]

#: 恢复类模块的符号前缀/关键词：阶段一**一个都不许出现**（开发包 §12.4 硬约束）
FORBIDDEN = (
    "stfs_st_",      # 30 存储抽象层（簇/几何/位图）
    "stfs_meta_",    # 40 元数据引擎（CoW/快照/子卷）
    "stfs_rv_",      # 恢复流程（若将来有此前缀）
    "stfs_journal_", # 50 日志体系
    "recover",       # 重放/恢复
    "replay",
    "checkpoint",
    "crossfile",
    "defrag",
    "snapshot",
)
#: 无返回路径的终止（INV：所有错误都要有返回路径）
TERMINATORS = ("abort(", "exit(", "_Exit(", "longjmp(", "panic", "assert")

#: 阶段一（**固件交付面**）的 link_only 只允许引用这个包
FIRMWARE_LINK_PKG = "20-兼容层与安全路径"
#: **仅测试侧**允许额外引用的源（`AC-B0.12` 的用具）。
#: 理由：`AC-B0.12` 要"跑 defrag 后比对 LBA"，而块级整理的**唯一实现点在包 70**
#: （10-公共约定 §14.4 / F 段：规则重复机器强制）⇒ 测试必须真链它；
#: 但**驱动实现源一个 70 符号都不许碰**——这一条由下方 `FORBIDDEN`（含 `defrag`）
#: 在"去注释后的实现源/头"上机器强制，两者互为对照。
TEST_ONLY_LINK = ("70-文件块与分配/defrag.c",)
#: 允许被 include 的目录：20（冻结头）、70（**只给测试**用 defrag 的声明）、
#: `verify/fixtures`（**卷参数唯一来源**，只读引用，不自建第二份）
ALLOWED_INCLUDE = ("20-兼容层与安全路径", "70-文件块与分配", "verify/fixtures")
#: AC-B0.13 的上界（1300 = 包 20 的既有基线；本包是它之上的一层适配）
MAX_LINES = 1300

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


def scan_tokens(text: str, tokens) -> list[str]:
    """逐行大小写敏感地找 token；返回 `行号:行` 列表（一行只记一次）。"""
    hits = []
    for lineno, line in enumerate(text.splitlines(), 1):
        for t in tokens:
            if t in line:
                hits.append(f"{lineno}:{line.strip()[:70]}")
                break
    return hits


def strip_comments(text: str) -> str:
    """去掉 `/* ... */` 与 `// ...`（保留行号：注释内容换成空行）。

    为什么 `AC-B0.4`（调用图）必须**去注释后再扫**：文档里正当地提到
    "`70` 的 `defrag` 必须把 `allow_kernel_file_move` 强制为 0"（INV-6 的约定），
    那是**注释**而不是调用；若把注释也算违规，就逼着人把不变量说明删掉。
    反之 `AC-B0.6`（断言）**必须扫注释**（`build.py` 阶段 5 就是那个口径）。
    """
    out: list[str] = []
    in_block = False
    for raw in text.splitlines():
        line = raw
        res = []
        i = 0
        while i < len(line):
            if in_block:
                j = line.find("*/", i)
                if j < 0:
                    i = len(line)
                    break
                in_block = False
                i = j + 2
                continue
            j = line.find("/*", i)
            k = line.find("//", i)
            if k >= 0 and (j < 0 or k < j):
                break                      # 行注释：其后全部丢掉
            if j < 0:
                res.append(line[i:])
                break
            res.append(line[i:j])
            in_block = True
            i = j + 2
        out.append("".join(res))
    return "\n".join(out)


def counted_lines(text: str) -> int:
    """非空、非整行注释的物理行数（块注释按行内 `/*` `*/` 粗判，够用且稳定）。"""
    n = 0
    in_block = False
    for raw in text.splitlines():
        line = raw.strip()
        if in_block:
            if "*/" in line:
                in_block = False
            continue
        if line.startswith("/*"):
            if "*/" not in line:
                in_block = True
            continue
        if not line or line.startswith("//") or line.startswith("*"):
            continue
        n += 1
    return n


def header_impl_hits(name: str, text: str) -> list[str]:
    """头文件里的**实现**痕迹（`static inline`，或 `)` 紧跟 `{` 的函数体）。

    为什么必须有这条：`AC-B0.13` 的主口径只数 `.c`；若不拦住"把头当 .c 用"，
    口径就能被搬代码糊弄——把函数体挪进头里，`L_impl` 变小，而固件实际编译进去的
    代码一行没少。故"只数 .c"与"头内无实现"必须成对出现（互为对照）。
    """
    code = strip_comments(text)
    hits = []
    for pat, why in ((r"static\s+inline", "static inline"), (r"\)\s*\{", "函数体")):
        for m in re.finditer(pat, code):
            hits.append(f"{name}:{code[:m.start()].count(chr(10)) + 1}:{why}")
    return hits


def main() -> int:
    print("=== B0 静态核验（AC-B0.4 / AC-B0.6 / AC-B0.13）===")

    src_texts = {s: (PKG / s).read_text(encoding="utf-8") for s in SPEC.sources}
    hdr_texts = {h: (PKG / h).read_text(encoding="utf-8") for h in SPEC.headers}
    all_texts = {**src_texts, **hdr_texts}

    # ---------------------------------------------------------------- AC-B0.4
    print("\n-- AC-B0.4 引导路径零恢复依赖（调用图）--")
    bad = []
    code_texts = {name: strip_comments(text) for name, text in all_texts.items()}
    for name, text in code_texts.items():
        for hit in scan_tokens(text, FORBIDDEN):
            bad.append(f"{name}:{hit}")
    check(not bad, "实现源/头里无恢复类模块符号（重放/检查点/跨文件区/日志/CoW）",
          "; ".join(bad))

    link_pkgs = sorted({p.split("/", 1)[0] for p in SPEC.link_only if "/" in p})
    check(link_pkgs[0] == FIRMWARE_LINK_PKG and
          set(link_pkgs) <= {FIRMWARE_LINK_PKG, "70-文件块与分配"},
          f"link_only 的包目录 ⊆ {{{FIRMWARE_LINK_PKG}, 70（仅测试侧）}}",
          "实得：" + "、".join(link_pkgs))
    # 驱动交付面必须**只**靠 20 的源：20 的三个源一个都不能少
    need20 = {f"{FIRMWARE_LINK_PKG}/{n}" for n in
              ("safepath.c", "safepath_crc32c.c", "safepath_platform_uefi.c")}
    check(need20 <= set(SPEC.link_only), "包 20 的三个源仍在 link_only 里（驱动只调用它们）",
          "缺：" + "、".join(sorted(need20 - set(SPEC.link_only))))
    # 测试侧专用源必须白名单化，且不得被实现源引用（后者由 FORBIDDEN 的 `defrag` 段把住）
    extra = sorted(set(SPEC.link_only) - need20)
    check(set(extra) <= set(TEST_ONLY_LINK),
          "link_only 里超出包 20 的源只有已白名单的测试侧用具",
          "实得：" + "、".join(extra))
    for t in TEST_ONLY_LINK:
        token = Path(t).stem                                # 例如 defrag
        check(all(token not in text for text in code_texts.values()),
              f"实现源/头不引用测试侧用具 `{token}`（70 的符号一个都不碰）")
    inc_pkgs = sorted({p for p in SPEC.includes})
    check(set(inc_pkgs) <= set(ALLOWED_INCLUDE),
          "includes ⊆ {20, 70（仅测试）, verify/fixtures}", "实得：" + "、".join(inc_pkgs))
    check(len(SPEC.uefi_sources) == len(SPEC.sources),
          "三个实现源都能 freestanding 编 UEFI（阶段一不引入宿主专用代码）")

    # 自检（有牙 + 不误报）：同一个扫描器，代码里的恢复类符号必须红、注释里的不许红
    fake_bad = "int x = stfs_meta_object_load();\n"
    fake_doc = "/* 约定：70 的 defrag 不得迁移内核文件 */\n"
    check(len(scan_tokens(strip_comments(fake_bad), FORBIDDEN)) == 1,
          "自检：代码里出现恢复类模块符号 → 报红（有牙）")
    check(len(scan_tokens(strip_comments(fake_doc), FORBIDDEN)) == 0,
          "自检：注释里提到同一符号 → 不报红（口径不误报，才允许写不变量说明）")
    # 自检（AC-B0.12 的白名单不是空的）：70 的用具必须**真的**被测试用上
    # ——否则"只被 test/ 引用"这句话没有任何内容，白名单就成了摆设。
    for t in TEST_ONLY_LINK:
        token = Path(t).stem
        used = any(token in (PKG / src).read_text(encoding="utf-8")
                   for src in SPEC.tests)
        check(used, f"自检：测试侧用具 `{token}` 真被 SPEC.tests 里的用例引用")
    check(len(scan_tokens(strip_comments(fake_bad), FORBIDDEN)) == 1 and
          scan_tokens(strip_comments("stfs_defrag_block(&r, &res);\n"), FORBIDDEN) != [],
          "自检：实现源若调用 70 的 defrag → 报红（测试侧用具不得进交付面）")

    # ------------------------------------------ C-44：独立实现的接线面（可验断言）
    # B0 是 freestanding UEFI 固件：它**必须**直接消费包 20 的 freestanding 入口
    # `stfs_sp_get_safepath_v1()`（与 05 装配表 `.safepath` 成员**同一个就近所有者**），
    # 而**不得**引用 05 的宿主侧装配面（`stfs_query_interface`/`stfs_ea_*`）——后者需
    # 40/30/50/70/D0 的宿主链接闭包，固件里无法链接。这不是"绕过 05 自建第二份实现"
    # （那才是 C-44 的懒政），而是"走同一就近所有者"。出处与权衡见 `stfs_efi.c` 文件头。
    print("\n-- C-44：B0 独立实现的接线面（freestanding，不绕 05 装配面）--")
    uses_safepath = [n for n, t in code_texts.items() if "stfs_sp_get_safepath_v1(" in t]
    check("stfs_efi.c" in uses_safepath,
          "实现源真的调用 `stfs_sp_get_safepath_v1(`（就近所有者的 freestanding 入口）",
          "实得：" + ("、".join(uses_safepath) if uses_safepath else "一处都没有"))
    asm_hits = []
    for name, text in code_texts.items():
        for tok in ("stfs_query_interface", "stfs_ea_", "stfs_api_v1_t", "stfs_ea_table"):
            if tok in text:
                asm_hits.append(f"{name}:{tok}")
    check(not asm_hits,
          "实现源/头不引用 05 装配面（宿主侧入口在固件里不可链接）",
          "; ".join(asm_hits))
    # 自检（两个方向都要有牙）：注释里提到 05 装配面 → 去注释后不算（允许写不变量说明）
    check("stfs_sp_get_safepath_v1(" in strip_comments("stfs_sp_get_safepath_v1(&sp);\n"),
          "自检：就近所有者入口被调用 → 认得到（有牙）")
    check("stfs_query_interface" in strip_comments("stfs_query_interface(1, 0, &t);\n"),
          "自检：实现源若引用 05 装配面 → 报红（有牙）")
    check("stfs_query_interface" not in strip_comments(
              "/* 本包不走 stfs_query_interface（宿主侧），只走 stfs_sp_get_safepath_v1 */\n"),
          "自检：注释里提到 05 装配面 → 去注释后不误报（口径不误伤）")

    # ---------------------------------------------------------------- AC-B0.6
    print("\n-- AC-B0.6 无运行期断言 / 所有分支有错误返回 --")
    bad = []
    for name, text in all_texts.items():
        for hit in scan_tokens(text, ("assert",)):      # 大小写敏感（注释里出现也算）
            bad.append(f"{name}:{hit}")
    check(not bad, "实现源/头无小写 assert（含注释；编译期断言用 STFS_STATIC_ASSERT）",
          "; ".join(bad))

    bad = []
    for name, text in src_texts.items():
        for hit in scan_tokens(text, TERMINATORS[0:5]):
            bad.append(f"{name}:{hit}")
    check(not bad, "无 abort/exit/_Exit/longjmp/panic（每个错误都有返回路径）", "; ".join(bad))

    # 自检（有牙）：喂一条含 assert 的行，必须被抓到
    check(len(scan_tokens("    assert(x);\n", ("assert",))) == 1,
          "自检：断言扫描器对已知坏样本报红（有牙）")
    check(len(scan_tokens("    STFS_STATIC_ASSERT(1, \"x\");\n", ("assert",))) == 0,
          "自检：编译期断言不算（口径正确，不误报）")

    # ------------------------------------------- AC-B0.8 / .9 / .10 交接的静态面
    print("\n-- AC-B0.8 / .9 / .10 阶段交接的静态面（单实现点 / 枚举值域 / 世代唯一递增点）--")

    def defines(code: str, fn: str) -> bool:
        """`fn` 的**定义体**是否在这个源里（`fn(...)` 之后先遇到 `{` 而不是 `;`）。

        为什么必须区分"定义"与"调用/声明"：交接的三条判据（只推进 / 必填作废位 /
        世代只涨一次）必须只有**一处**实现；协议入口只许转调。若某天有人在
        `stfs_efi.c` 里"顺手再实现一遍"，判据就出现第二个来源（本项目的老坑）。
        """
        for m in re.finditer(rf"\b{re.escape(fn)}\s*\(", code):
            j = code.find("{", m.end())
            k = code.find(";", m.end())
            if j != -1 and (k == -1 or j < k):
                return True
        return False

    handover_defs = sorted(n for n, t in code_texts.items() if defines(t, "stfs_b0_boot_handover"))
    check(handover_defs == ["stfs_efi_boot.c"],
          "交接判据的**定义体**只在 stfs_efi_boot.c 一处（协议入口只转调，不复制判据）",
          "实得：" + "、".join(handover_defs) if handover_defs else "实得：一处都没有")
    check(defines("int f(void)\n{\n    return 0;\n}\n", "f") and
          not defines("int f(void);\nint g(void) { return f(); }\n", "f"),
          "自检：`defines()` 认定义、不认声明与调用（判据本身有牙且不误报）")

    # 阶段号必须取自 stfs.h 的冻结枚举（AC-B0.8 的"值域"面）：实现源里不许写数字。
    bad = []
    for name, text in code_texts.items():
        for m in re.finditer(r"\bstage\s*={2,3}\s*[0-9]", text):
            bad.append(f"{name}:{text[:m.start()].count(chr(10)) + 1}:{m.group(0)}")
    check(not bad, "实现源里 stage 的赋值/比较不写字面量（一律取 STFS_BOOT_STAGE_* 枚举）",
          "; ".join(bad))
    check(bool(re.search(r"\bstage\s*=\s*1", "v->stage = 1;")),
          "自检：`stage = 1` 会被抓到（有牙）")
    check(not re.search(r"\bstage\s*=\s*[0-9]",
                        "v->stage = (uint32_t)STFS_BOOT_STAGE_KERNEL_INIT;"),
          "自检：取自枚举的赋值不误报（口径不误伤）")

    # AC-B0.10：世代"只涨一次"⇒ 递增点必须**唯一**（两处能涨 = 两处判据）。
    inc = {n: len(re.findall(r"volume_gen\s*(?:\+=\s*1u?|\+\+)", t))
           for n, t in code_texts.items()}
    inc = {n: c for n, c in inc.items() if c}
    check(inc == {"stfs_efi_boot.c": 1},
          "卷级世代的递增点全仓只有一处（stfs_efi_boot.c）",
          f"实得：{inc}")
    check(len(re.findall(r"volume_gen\s*\+=", "a->volume_gen += 1u; b->volume_gen += 1u;")) == 2,
          "自检：两处递增会被数成 2（判据有牙）")

    # AC-B0.9 的落地形态：作废位必须被**判定**，不能只写在注释里。
    boot_code = code_texts.get("stfs_efi_boot.c", "")
    check("STFS_BOOT_HANDOVER_INVALIDATE_EFI_CACHE" in boot_code,
          "交接实现里**真的**判定了 INVALIDATE_EFI_CACHE（不是只写在注释里）")
    check("STFS_BOOT_HANDOVER_INVALIDATE_EFI_CACHE" not in strip_comments(
              "/* 必须带 STFS_BOOT_HANDOVER_INVALIDATE_EFI_CACHE */\n"),
          "自检：只出现在注释里 ⇒ 不算（去注释后为空，口径不误报）")

    # 旧的"未具备"占位不许悄悄复活（AC-B0.8~.11 已落地）。
    ns_hits = scan_tokens(boot_code, ("NOT_SUPPORTED",))
    check(not ns_hits, "交接实现里不再出现 NOT_SUPPORTED（旧的『未具备』占位不许复活）",
          "; ".join(ns_hits))

    # ---------------------------------------------------------------- AC-B0.13
    print("\n-- AC-B0.13 新代码量显著小于 1300 行（协调裁定 1：双度量 + 上限）--")
    budget = int(_ns["CODE_BUDGET"])     # 阈值只有一个来源（build.py），两处不许各写一个
    cap = int(_ns["TOTAL_CAP"])          # 同上：防作弊上限也只从 build.py 读
    for name, text in src_texts.items():
        print(f"        [实现源] {name}: {counted_lines(text)} 行（非空非注释）")
    for name, text in hdr_texts.items():
        print(f"        [头文件] {name}: {counted_lines(text)} 行（非空非注释）")
    impl = sum(counted_lines(t) for t in src_texts.values())
    hdr = sum(counted_lines(t) for t in hdr_texts.values())
    print(f"        —— ② 主判据 L_impl = {impl} 行（预算 {budget} = {MAX_LINES} × 2/3）")
    print(f"        —— ③ 防作弊上限 L_total = {impl + hdr} 行（上限 {cap}）")
    # ① 首批登记的机器判据：**沿用，未改**（实现源 + 自有头 < 1300）。
    check(impl + hdr < MAX_LINES,
          f"① 首批登记口径（实现源 + 自有头）= {impl + hdr} 行 < {MAX_LINES} 行（沿用首批判据，未改）",
          f"实得 {impl + hdr}")
    # ② 主判据（裁定 1）：只数"实现逻辑行"（自有实现源 .c）。
    check(impl <= budget,
          f"② 主判据 L_impl（自有实现源）= {impl} 行 ≤ {budget} 行（= {MAX_LINES} × 2/3）",
          f"实得 L_impl {impl}")
    # ③ 防作弊上限（裁定 1）：含头总行数封顶 —— 与下方"头内无实现"成对。
    check(impl + hdr <= cap,
          f"③ 防作弊上限 L_total（实现源 + 自有头）= {impl + hdr} 行 ≤ {cap} 行",
          f"实得 L_total {impl + hdr}")
    # 主口径的防作弊面（成对判据）：头里不得藏实现
    bad = []
    for name, text in hdr_texts.items():
        bad += header_impl_hits(name, text)
    check(not bad, "头内无实现（无 static inline、无函数体）⇒ 主口径不可被搬代码糊弄",
          "; ".join(bad))
    if FAIL == 0:
        print(f"        AC-B0.13 [x] 达标（协调裁定 1：①{impl + hdr} < {MAX_LINES}、"
              f"②{impl} ≤ {budget}、③{impl + hdr} ≤ {cap} 三条全过；见 FREEZE.md §8.2）")
    # 自检（有牙 + 不误报）：同一个扫描器
    check(header_impl_hits("fake.h", "static inline int stfs_f(void) { return 1; }\n") != [],
          "自检：头里出现 `static inline` 实现 → 报红（有牙）")
    check(header_impl_hits("fake.h", "int stfs_g(void)\n{\n    return 1;\n}\n") != [],
          "自检：头里出现函数体（`)` 紧跟 `{`）→ 报红（有牙）")
    check(header_impl_hits("fake.h", "typedef struct { int a; } t;\nvoid (*cb)(void);\n") == [],
          "自检：纯声明（结构体 / 函数指针成员）→ 不报红（口径不误报）")

    print(f"\n==== B0 静态核验：通过 {PASS} 项，失败 {FAIL} 项 ====")
    return 0 if FAIL == 0 else 1


if __name__ == "__main__":
    sys.exit(main())

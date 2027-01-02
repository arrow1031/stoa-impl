#!/usr/bin/env python3
"""abi_baseline.py — 驱动「绕过公开 ABI」的**可数基线**（判据，不是印象）。

数什么：`windows-driver/stfs_win.c` 里**对包根符号的直接调用**（`stfs_*` 后紧跟 `(`），
排除注释行与**声明行**。这些调用是「驱动绕过公开 ABI」的**唯一可数代理**：搬到
`api->kernel` 之后它们应当逐个消失。

⚠️ 声明行为什么不算调用点：`extern uint32_t stfs_sp_crc32c(...)` 是**原型**，C 里不可能
产生调用。2026-12-14 复测发现旧版把它数成了 1 处债务（`--explain` 里 `stfs_sp_crc32c` 的
2 处里 1 处是这条声明）——同一个符号"声明一次 + 调用一次"被数了两遍，是**假阳性**。
声明行**不静默丢弃**：它们由 `--explain` 的「包根符号的声明面」一栏单独列出（不进调用点
基线，但同属"直连面"，WP2.4 改 ABI 时要一并收）。

为什么需要它：迁移判据一直是"grep 归零"，但没人写下**基线数字**，于是
"还剩几处"只能靠印象。2026-11-12 首次量出：**32 符号 / 58 调用点**。

用法：
    python windows-driver/abi_baseline.py                # 打印当前基线
    python windows-driver/abi_baseline.py --expect-max 1 # 门禁：超过 1 就红（2026-12-14 实测值）
    python windows-driver/abi_baseline.py --expect-max 1 --explain

**2026-11-13 曾清零；2026-12-14 复测 = 1**（不是 2，理由见上面的"假阳性"）。
剩下的唯一一处是 `stfs_sp_crc32c`：唯一调用点在 `StfsWinCrc32c()`，而它只被**认盘闸门**
（`StfsWinClaimGate` / `StfsWinLayoutResolve`，校验 VBR / 超级块 / 总账的 CRC32C）使用。
搬不掉的依据是**时序**，不是"懒得搬"：
    · 内核子表只在 `StfsWinOpenVolumeBody` 里取（`stfs_query_interface` → `api->kernel()`）；
    · 那一步在 `IRP_MN_MOUNT_VOLUME` 派发里发生在**闸门之后**（先判"这盘是不是我们的"，
      判过了才去 open）；闸门里连 `STFS_WIN_DEV` 都还没分配 ⇒ 没有任何地方能拿到 `d->ktbl`；
    · 另一条"不直连"的写法只有一种：驱动自己再实现一份 CRC32C —— 那正是 2026-12-14 之前的
      状态（位级循环），已判定违反「驱动不复刻库」：两份实现一旦漂移，盘上算的校验与读回来
      的校验会互相不认，现象是"盘坏了"而不是"代码分叉了"。commit 7850207 把它换成调库。
⇒ 这一处**合法且必要**：它没有绕过"用库"，只绕过了"用表"，而表在这条路径上物理不存在。
   所以门禁值从 0 上调到 **1**，并把它登记进 `KNOWN_UNMOVABLE`；门禁会**核对符号**：
   出现表里没有的直连符号 ⇒ 直接红（不看总数），"换个符号再直连、总数却不变"躲不过。

⚠️ 门禁纪律不变：`--expect-max` 只能按**实测**下调；上调必须同时给出
（a）这一处为什么搬不掉、（b）登记进 `KNOWN_UNMOVABLE`。这次上调的依据是 `--explain`
打出的「绕过公开 ABI : 1」+ 上面那段时序，不是"改大一点就能过"。
"""

import argparse
import collections
import pathlib
import re
import sys

SRC = pathlib.Path(__file__).resolve().parent / "stfs_win.c"
# ⚠️ 2026-11-12 修盲点：原来只数 stfs_(meta|journal|blk_alloc|st|tl)_* —— **漏了 stfs_sp_***
#   （实测漏掉 stfs_sp_crc32c ×1：卷序列号用 20 的唯一 CRC32C 实现）。
#   ⇒ 改成数**全部** stfs_* 调用，再按"是不是绕过公开 ABI"分类。
PAT = re.compile(r"\b(stfs_[a-z0-9_]+)\s*\(")

# 声明行（`extern ...`）：C 里不可能产生调用 ⇒ 不算调用点。
# 数据符号的 extern 也落在这一类（`extern int stfs_meta_dbg_blockio_n;`）：
# 它们不产生调用，但**是**对包根符号的伸手 ⇒ 由 decl_surface() 单独列出，不静默吞掉。
DECL_LINE = re.compile(r"^\s*extern\b")
# 2026-12-16: `typedef stfs_status_t (*FN)(...)` 是函数指针类型声明，不是调用点
#   （旧实现把 typedef 行里的 `stfs_status_t (` 数成一次直连 ⇒ 假阳性 2 处）。
TYPEDEF_LINE = re.compile(r"^\s*typedef\b")
DECL_SYM = re.compile(r"\b(stfs_[a-z0-9_]+)\b")

# 不算债务的直连（三类，都是设计使然）：
#   1) A0 的 Windows 语义纯函数（stfs_win_*）：A0 的头是**公开**的，且 A0 已编进内核闭包；
#   2) 公开 ABI 取表入口本身（stfs_query_interface）：它就在 stfs.h 里；
#   3) 驱动**自有头**里的 static inline（★2026-12-16，task-189 顺带修的一处假阳性）：
#      它就在本包目录里、随驱动一起编译，与包根无关。缘起：vol_access_state.h:17 的
#      stfs_vol_transition_allowed 被数成一笔债 ⇒ --expect-max 1 在**改动前的主树上就已**
#      经红（实测 b64c302 = 2 笔：stfs_sp_crc32c + 它）。认定方式机械化：扫
#      windows-driver/*.h 的 static inline 定义，不按名字前缀拍脑袋。
ALLOWED_PREFIXES = ("stfs_win_",)
ALLOWED_EXACT = {"stfs_query_interface"}
OWN_HEADER_GLOB = "*.h"
OWN_INLINE = re.compile(
    r"static\s+inline\s+[A-Za-z_][A-Za-z0-9_\s\*]*?\b(stfs_[a-z0-9_]+)\s*\(")


def own_inline_symbols() -> dict:
    """驱动自有头里定义的 stfs_*（函数名 -> 头文件名）。设计上不算「伸手进包根」。"""
    out = {}
    for h in sorted(SRC.parent.glob(OWN_HEADER_GLOB)):
        try:
            text = h.read_text(encoding="utf-8", errors="replace")
        except OSError:
            continue
        for m in OWN_INLINE.finditer(text):
            out.setdefault(m.group(1), h.name)
    return out


def is_allowed(name: str, own=None) -> bool:
    if name in ALLOWED_EXACT or name.startswith(ALLOWED_PREFIXES):
        return True
    return bool(own) and name in own

# 已确认「搬不掉」的站点。**2026-11-13 曾是空表**：那 5 处不是「缺成员」，是**分错层**
# （40↔50 的 bind + 提交点钩子已收进 stfs_journal_open_ex 内部）⇒ 驱动侧**删掉**了，
# 不是搬进表。留这张表是为了让 --explain 能把「已知例外」和「意外残留」分开算账。
# 本表同时是**门禁白名单**：表里没有的直连符号 ⇒ 直接红（不看总数），
# 所以「换个符号再直连、总数却不变」躲不过。
KNOWN_UNMOVABLE = {
    # b257（2026-12-27）：旧直连（30 包位图读取）；先登记，不计为 b252 新引入。
    'stfs_st_bad_cluster_bitset': '驱动挂载期读坏簇位图的 30 包根直连，旧债（b257 前已在，待单独搬表）',
    'stfs_ea_dispatch': 'b253p D1-O2：驱动经 05 的 74 行操作码派发表调用同一内部函数；单入口直连，待搬内核表',
    # 符号 -> 为什么现在还搬不掉。
    # ★ 2026-11-13：replay -> journal_replay 成员；crc32c -> crc32c 成员，两条一起销账。
    # ★ 2026-12-14：stfs_sp_crc32c 回到账上，但**不是**回退成「驱动自己实现」——是 7850207
    #   把位级循环删掉、改成调库（库的唯一实现），搬不掉的原因是时序（见文件头）。
    # ★ 2026-12-16（task-189）：它**搬掉了** —— 认领闸门第三段改走内核表的 ledger_parse 之后，
    #   驱动里再没有任何 CRC32C 计算点（那是手解总账才需要的）。直连面实测 **0**，表因此清空。
    #   gate_all 传的 --expect-max 1 仍绿；**可以下调到 0**（全局门禁参数归统筹，不在驱动流改）。
    #   将来若又要直连某个包根符号：先登记进这张表 + 写清「为什么搬不掉」，再上调 --expect-max。
}


def _code_lines():
    """逐行产出 (行号, 去注释后的行)。注释行（* / /* / // 开头）不算代码。"""
    text = SRC.read_text(encoding="utf-8")
    for no, line in enumerate(text.split("\n"), 1):
        s = line.strip()
        if s.startswith("*") or s.startswith("/*") or s.startswith("//"):
            continue
        yield no, line


def count_calls():
    calls = collections.Counter()
    for _no, line in _code_lines():
        if DECL_LINE.match(line) or TYPEDEF_LINE.match(line):
            continue
        for m in PAT.finditer(line):
            calls[m.group(1)] += 1
    return calls


def decl_surface():
    """包根符号的**声明面**：extern 行里出现的 stfs_* 名字（原型 + 数据）。

    不算调用点（不产生调用），但也不该消失：它是"驱动伸手进包根"的另一半证据。"""
    decls = collections.Counter()
    for _no, line in _code_lines():
        if not DECL_LINE.match(line) or TYPEDEF_LINE.match(line):
            continue
        for m in DECL_SYM.finditer(line):
            decls[m.group(1)] += 1
    return decls


def main():
    ap = argparse.ArgumentParser(description="驱动直连包根符号的可数基线")
    ap.add_argument("--expect-max", type=int, default=None,
                    help="总调用点上限；超过即退出码 1（迁移后当门禁用）")
    ap.add_argument("--explain", action="store_true",
                    help="按符号打印，并标出已知搬不掉的几处")
    ap.add_argument("--quiet", action="store_true")
    a = ap.parse_args()

    if not SRC.exists():
        print("找不到源文件: %s" % SRC)
        return 2
    calls = count_calls()
    decls = decl_surface()
    own = own_inline_symbols()
    total = sum(calls.values())
    allowed = {k: v for k, v in calls.items() if is_allowed(k, own)}
    debt = {k: v for k, v in calls.items() if not is_allowed(k, own)}
    n_allowed = sum(allowed.values())
    n_debt = sum(debt.values())

    if not a.quiet:
        print("源文件   : %s" % SRC)
        print("stfs_* 直连调用点 : %d（%d 个符号）" % (total, len(calls)))
        print("  其中设计允许    : %d（stfs_win_* + stfs_query_interface + 自有头 static inline）" % n_allowed)
        print("  **绕过公开 ABI** : %d" % n_debt)
        if a.explain:
            print("\n按符号（[债] = 绕过公开 ABI；[允许] = 设计使然）：")
            for k, v in sorted(calls.items(), key=lambda kv: (-kv[1], kv[0])):
                tag = "[允许]" if is_allowed(k, own) else "[债]  "
                extra = ""
                if k in KNOWN_UNMOVABLE:
                    extra = "  <-- 已知搬不掉（%s）" % KNOWN_UNMOVABLE[k]
                elif k in own:
                    extra = "  <-- 自有头 %s 的 static inline（不是包根符号）" % own[k]
                print("%4d  %s %s%s" % (v, tag, k, extra))
            if decls:
                print("\n包根符号的声明面（extern；**不算调用点**，但同属直连面）：")
                for k, v in sorted(decls.items()):
                    print("%4d  [声明] %s" % (v, k))

    # 门禁两条，缺一不可：
    #   ① 总数不超过 --expect-max（防"一处变多处"）；
    #   ② **符号**必须都登记在 KNOWN_UNMOVABLE 里（防"换个符号再直连、总数却不变"）。
    #      2026-12-14 加②是因为 WP2.4 要动 ABI：**新的**直连符号才是真风险。
    if a.expect_max is not None:
        unknown = {k: v for k, v in debt.items() if k not in KNOWN_UNMOVABLE}
        if unknown:
            print("\nFAIL: 出现 KNOWN_UNMOVABLE 之外的直连符号（新直连不许进基线，必须改走 kernel table / 公开面）")
            for k, v in sorted(unknown.items()):
                print("  %d 处  %s" % (v, k))
            return 1
        if n_debt > a.expect_max:
            print("\nFAIL: 绕过公开 ABI 的调用点 %d > 上限 %d" % (n_debt, a.expect_max))
            return 1
        if not a.quiet:
            print("\nPASS: 绕过公开 ABI 的调用点 %d <= 上限 %d（已知例外表 %d 笔）"
                  % (n_debt, a.expect_max, len(KNOWN_UNMOVABLE)))
    return 0


if __name__ == "__main__":
    sys.exit(main())

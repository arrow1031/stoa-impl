#!/usr/bin/env python3
"""abi_baseline.py — 驱动「绕过公开 ABI」的**可数基线**（判据，不是印象）。

数什么：`windows-driver/stfs_win.c` 里**对包根符号的直接调用**（`stfs_meta_*` /
`stfs_journal_*` / `stfs_blk_alloc_*` / `stfs_st_*` / `stfs_tl_*` 后紧跟 `(`），
排除注释行。这些调用是「驱动绕过公开 ABI」的**唯一可数代理**：搬到 `api->kernel` 之后
它们应当逐个消失。

为什么需要它：迁移判据一直是"grep 归零"，但没人写下**基线数字**，于是
"还剩几处"只能靠印象。2026-11-12 首次量出：**32 符号 / 58 调用点**。

用法：
    python windows-driver/abi_baseline.py                # 打印当前基线
    python windows-driver/abi_baseline.py --expect-max 0 # 门禁：超过 0 就红（2026-11-13 实测值）
    python windows-driver/abi_baseline.py --expect-max 0 --explain

**2026-11-13 已清零**。最后一笔 `stfs_journal_replay_timed` 原来搬不掉的原因不是"缺函数"，
是**缺类型**：内核表里只给 `_ex` 函数、不给出参类型 ⇒ 驱动仍要 `#include "journal.h"` 才能
声明出参，B5 就永远是 1 不是 0。v1.24.0 把出参做成 ABI 布局镜像
`stfs_kernel_journal_replay_diag_t` + 表成员 `journal_replay(void *jctx_mem, uint32_t jctx_bytes, ...)`
（第二参由**分配那块内存的调用方**给，本层不重算）。同批 `stfs_sp_crc32c` 也早已走表成员
`crc32c` ⇒ 两条"已知例外"**一起销账**。

⚠️ 门禁纪律不变：`--expect-max` 只能按**实测**下调。这次下调的依据是
`--explain` 打出的「绕过公开 ABI : 0」，不是"改小一点就能过"。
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

# 不算债务的直连（两类，都是设计使然）：
#   1) A0 的 Windows 语义纯函数（stfs_win_*）：A0 的头是**公开**的，且 A0 已编进内核闭包；
#   2) 公开 ABI 取表入口本身（stfs_query_interface）：它就在 stfs.h 里。
ALLOWED_PREFIXES = ("stfs_win_",)
ALLOWED_EXACT = {"stfs_query_interface"}


def is_allowed(name: str) -> bool:
    return name in ALLOWED_EXACT or name.startswith(ALLOWED_PREFIXES)

# 已确认"搬不掉"的站点。**2026-11-12 已清零**：那 5 处不是"缺成员"，是**分错层**
# （40↔50 的 bind + 提交点钩子已收进 stfs_journal_open_ex 内部）⇒ 驱动侧**删掉**了，
# 不是搬进表。留这张表是为了让 --explain 能把"已知例外"和"意外残留"分开算账。
KNOWN_UNMOVABLE = {
    # 符号 -> 为什么现在还搬不掉。
    # ★ 2026-11-13：**空表**。原来那两条都已进表（replay -> journal_replay 成员；
    #   crc32c -> crc32c 成员），留着它们就是"已修但还记着"的假账。
    #   本表继续存在，是为了让 --explain 能把"已知例外"与"意外残留"分开算账。
}


def count_calls():
    calls = collections.Counter()
    text = SRC.read_text(encoding="utf-8")
    for line in text.split("\n"):
        s = line.strip()
        if s.startswith("*") or s.startswith("/*") or s.startswith("//"):
            continue
        for m in PAT.finditer(line):
            calls[m.group(1)] += 1
    return calls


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
    total = sum(calls.values())
    allowed = {k: v for k, v in calls.items() if is_allowed(k)}
    debt = {k: v for k, v in calls.items() if not is_allowed(k)}
    n_allowed = sum(allowed.values())
    n_debt = sum(debt.values())

    if not a.quiet:
        print("源文件   : %s" % SRC)
        print("stfs_* 直连调用点 : %d（%d 个符号）" % (total, len(calls)))
        print("  其中设计允许    : %d（A0 的 stfs_win_* + 公开入口 stfs_query_interface）" % n_allowed)
        print("  **绕过公开 ABI** : %d" % n_debt)
        if a.explain:
            print("\n按符号（[债] = 绕过公开 ABI；[允许] = 设计使然）：")
            for k, v in sorted(calls.items(), key=lambda kv: (-kv[1], kv[0])):
                tag = "[允许]" if is_allowed(k) else "[债]  "
                extra = ""
                if k in KNOWN_UNMOVABLE:
                    extra = "  <-- 已知搬不掉（%s）" % KNOWN_UNMOVABLE[k]
                print("%4d  %s %s%s" % (v, tag, k, extra))

    # 门禁只看"绕过公开 ABI"的调用点（允许的那部分不该被算进债务）
    if a.expect_max is not None and n_debt > a.expect_max:
        print("\nFAIL: 绕过公开 ABI 的调用点 %d > 上限 %d" % (n_debt, a.expect_max))
        return 1
    if a.expect_max is not None and not a.quiet:
        print("\nPASS: 绕过公开 ABI 的调用点 %d <= 上限 %d" % (n_debt, a.expect_max))
    return 0


if __name__ == "__main__":
    sys.exit(main())

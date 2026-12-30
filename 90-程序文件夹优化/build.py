#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
build.py — 开发包 `90-程序文件夹优化` 构建/验收适配器
（批 90-A 三层类型识别 + 批 90-B 程序标记 + 批 90-C 放置策略）
============================================================================
本文件只是**适配器**：六阶段构建与静态检查的实现在共享库 `verify/stfs_pkg.py`
（实现仓基础设施，所有实现包复用）。**新包不写构建逻辑。**

本包范围与窗口：
    批 90-A —— `AC-90.9` / `AC-90.10` / `AC-90.11`（三层文件类型识别，纯函数）。
    批 90-B —— `AC-90.1` ~ `AC-90.5`（程序标记：继承 / 可覆盖 / 三态 / 主体归属，纯逻辑）。
    批 90-C —— `AC-90.6` / `.7` / `.8` / `.12`（放置策略：程序区紧凑 / 写区预留 /
               >64 MB 独立成块且连续 / 内核长期稳定连续区）。**这是本包第一次跨包**：
               它**向上消费**包 `70` 的公开面（簇状态判定 + 整理闸门），方向合规（90 在 70 上方）。
    窗口仍取 `[9, 11]`：区间内**逐条**必须 `[x]`（框架防"挑着标 [x]"）。
    批 90-B / 90-C **都不扩窗**：`.1`~`.8` 与 `.12` 全部落在窗口**之外**
    （`.1`~`.8` 小于 `ac_first`、`.12` 大于 `ac_last`）⇒ 一律**窗口外单独登记**
    （与包 `80` 的批 80-B/80-C、`B0` 的 `.12`/`.13`、包 `A0` 的批 A0-B/A0-C 同一处理方式）。
    把 `ac_first` 下探到 1 或把 `ac_last` 推到 12 就等于用**假标记**过门禁
    —— `AC-90.7` 的"间隔"语义与 `AC-90.6` 的"紧凑"要在**同一张簇状态表**上同时成立，
    而 `AC-90.12` 的"稳定"判据**不在本包**（它是包 `70` 的 `INV-6` 闸门）。

用法：
    python 90-程序文件夹优化/build.py
    python 90-程序文件夹优化/build.py --clean
    python 90-程序文件夹优化/build.py --skip-tests
"""

import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "verify"))
import stfs_pkg as pkg  # noqa: E402

# 跨包消费包 70 的**公开面**（`10-公共约定` §14.1/§14.2）：
#   · `includes`  —— 让本包能 `#include "stfs_block_alloc.h"`（70 的公开头）；
#   · `link_only` —— 只参与**测试链接**的 70 源，**不进**本包的 `sources`
#                    （因此不会被当成第二份实现，也不进本包的 freestanding 扫描清单）。
# 取这两份源是因为它们各自只 include 70 的公开头、无跨文件依赖：
#   `alloc.c`  —— `stfs_alloc_cluster_usable()`（"只有空闲可被占用"的**唯一实现点**）
#   `defrag.c` —— `stfs_defrag_block()`（`INV-6`「可引导卷内核文件豁免迁移」的**唯一执行点**）
_BLOCK_DIR = "70-文件块与分配"

# 批 W3：**只读引用**包 50 的父日志条目布局（程序标记 1 B 字段 + 长期稳定区指针）。
#   · `includes` —— 让本包能 `#include "stfs_journal_layout.h"`；
#   · **不**进 `link_only`：本包只消费它的**布局常量与字段偏移**，不调用它的实现
#     （父日志条目的字节编码/解码归 50；本包不把别包的实现链进自己的测试）。
# 该头自身 `#include` 包 20 的 `safepath.h`（CRC32C 实现点）与包 30 的
# `stfs_storage_layout.h`（簇载荷宽度）⇒ 两个目录也要进 `-I`。
_JOURNAL_DIR = "50-日志体系与恢复"
_SAFEPATH_DIR = "20-兼容层与安全路径"
_STORAGE_DIR = "30-存储抽象层"

SPEC = pkg.PackageSpec(
    name="90-程序文件夹优化",
    sources=["detect.c", "mark.c", "layout.c"],
    headers=["stfs_progdetect.h", "stfs_proglayout.h",
             # 2026-11-13 表面收窄：`stfs_prog_mark_entry_type()` 的声明挪进包内 SPI。
             # 列在这里是为了照常过阶段 6 的 C11/C++17 双编译（内部头也要自洽可编译）。
             "stfs_progdetect_internal.h"],
    tests=[
        "test/test_detect.c",
        "test/test_mark.c",
        "test/test_layout.c",
        # 批 W3：落盘侧接线（父日志条目布局）——不带 main，由 test_detect.c 的
        # 唯一 main 调具名入口 `stfs_run_entry_wire_tests()`。
        "test/test_entry_wire.c",
    ],
    # 纯逻辑：无宿主头、无动态分配、无全局可变状态 ⇒ 必须能 freestanding 编译
    # （`layout.c` 只 include 本包两个公开头 + 包 70 的公开头，仍无宿主头）
    uefi_sources=["detect.c", "mark.c", "layout.c"],
    # B6（一块对一库、多系统同库）：opt-in 静态库产物 —— 同一份源码出 Windows/Linux/UEFI 三库。
    # 落点与命名见 `verify/stfs_pkg.py` 文件头；本项**只影响构建产物**，功能源码零改动。
    lib_targets=["windows-x86_64", "linux-x86_64", "uefi-x86_64"],
    includes=[_BLOCK_DIR, _JOURNAL_DIR, _SAFEPATH_DIR, _STORAGE_DIR],
    link_only=[
        # 包 70 的两个源：**只参与测试链接**，不进本包 `sources`。
        # 这样"哪个簇可被占用""可引导卷内核文件禁迁"仍各自只有一处实现点（§14）。
        f"{_BLOCK_DIR}/alloc.c",
        f"{_BLOCK_DIR}/defrag.c",
    ],
    ac_prefix="AC-90",
    ac_first=9,
    ac_last=11,
    # 测试二进制就是本批 AC 的证据源 ⇒ 要求逐条 AC 标记真的打印
    ac_markers_required=True,
    # 本批不定义磁盘格式常量（程序标记/块内分区的盘上结构留给后续批次）
    format_header=None,
    format_constants={},
    struct_sizes=[],
    size_anchor=None,
    stale_tokens=(),
    meta_doc="90-程序文件夹优化/开发包.md",
    extra_notes=[
        "批 90-A = 三层文件类型识别（AC-90.9 / .10 / .11），纯函数、无 IO、无分配。",
        "批 90-B = 程序标记模型（AC-90.1 ~ .5：链式继承 / 显式覆盖 / 三态创建 / 主体归属），纯逻辑；"
        "**窗口仍为 [9,11]**（不扩窗），五条 AC 窗口外单独登记。",
        "主体归属唯一实现点：类型标记属于 PARENT_LOG_ENTRY ⇒ 待失效主体恒为 "
        "STFS_SUBJECT_PARENT_LOG_ENTRY（a = FolderId、b = 条目下标），**不动文件夹主体**（AC-90.1）。",
        "签名集最小化（设计稿 §6.5 未列举签名）：程序只认 PE/COFF；'已识别的非程序'只认 ELF；"
        "其余一律走第三层兜底。取舍已在 FREEZE.md §5 与 README §4 如实登记。",
        "批 90-C = 放置策略（AC-90.6 / .7 / .8 / .12）：程序文件区紧凑（无预留）、写区普通块规则"
        "（有预留且预留必须与主体连续）、> 64 MB 独立成块且物理连续（= 64 MB 不触发）、"
        "内核文件进长期稳定连续区。**跨包**：向上消费包 70 的公开面 —— "
        "`stfs_alloc_cluster_usable()`（唯一实现点）与 `stfs_defrag_block()`（INV-6 的唯一执行点）；"
        "包 70 **零改动**，依赖方向仍是『向上』（90 在 70 上方）。",
        "AC-90.12 的'稳定'判定**不在本包**：本包只负责'一开始就把它放到连续区'，"
        "'可引导卷上不许迁移'仍由包 70 的闸门判（测试里给了两个差分对照：数据盘会迁、"
        "把闸门关掉也会迁 ⇒ 判据不是恒真）。",
        "批 W3 = **落盘侧接线**（父日志条目布局）：程序标记的 1 字节字段（`AC-90.1`~`.5` 落盘侧）"
        "与长期稳定区指针（`AC-90.12` 落盘接线）真正落进**父日志条目**，并做**冷启动复读**断言。"
        "布局单一真源在包 50：本包只引用它的常量与字段偏移（编译期断言钉住同值域），"
        "**不链接**它的实现、不自己拼字节。两处生产实现点：`stfs_prog_mark_entry_type()`"
        "（三态 → type 字节）与 `stfs_prog_region_entry_fits()`（32 位长度上限 ⇒ 记得下吗）。",
        "未具备项（批 W3 之后的累计）：`AC-90.12` 的**引导表侧**写入面（归 `20`/`D0`）未做；"
        "真实设备上的落盘/读回仍**留人工**（本包全流程为纯内存逻辑，不接触任何物理盘或真实卷）。",
        "真实挂载未验，留人工（本批全流程为纯内存逻辑，不接触任何物理盘或真实卷）。",
    ],
)

if __name__ == "__main__":
    sys.exit(pkg.build_cli(SPEC, Path(__file__).resolve().parent))

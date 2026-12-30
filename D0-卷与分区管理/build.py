#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
build.py — 开发包 `D0-卷与分区管理`：六阶段构建 + D0 专属机械判据 + 有牙的负对照
============================================================================
本文件是**适配器 + 判据**两件事：

  ① 六阶段构建（主机编译 / 链接 / 跑用例 / UEFI 与对侧平台 / 无分配与无断言 /
     头文件 C11+C++17 双编译）全部交给共享库 `verify/stfs_pkg.py`（新包不写构建逻辑）；
  ② `D0` 专有的**源码扫描类判据**（`AC-D0.5` `.16` `.18` `.19` `.23` `.26` `.30`、
     `FREEZE.md` 的 `AC-D0.27`、用例注册表的 `AC-D0.31`）在本文件内实现。

为什么扫描类判据必须**自带合成样本的负对照**：一个从不报警的扫描器等于没有扫描器
（本项目真话第一条）。故每条扫描都先喂进一个**已知违规**的合成样本，必须被抓到，
再据此判真源码干净；`[D0-AC-D0.x-NEG] PASS` 的含义就是"如期抓到"。

两条定向变异（`--mutate-guid-identity` / `--mutate-blocksize-static`）用来证明
`AC-D0.4` 与 `AC-D0.18` 的用例**有牙**：把被测实现改坏后，对应用例必须报红。

范围（S1 的"分区表读写纯逻辑层" + 本批补上的 `AC-D0.24` 格式化入口）：
  · `AC-D0.24`（格式化入口）**已落地**：`d0_format.{h,c}`（摆位经包 20 的布局
    接口、卷结构产出委托包 40）+ `test/test_format.c`，机器判据在本文件
    （正例标记由用例打印、负对照由 `check_ac_d0_24_neg()` 用临时副本构造 F 段违规）。
  · `AC-D0.25`（格式化产出的卷可被包 20 按偏移打开）的**机器判据在真机取证层**
    （`verify/vm_smoke.py`），**不进**本文件的 `AC_REGISTRY`（见 FREEZE.md §6.4 / §6.5）。
    故本包的 `ac_last` 虽为 31，却**不**启用框架的"连续区间标记"检查（缺 25 一格）；
    逐条齐备性由本文件的用例注册表（含负对照）机械核对，见 `AC-D0.31`。

用法：
    python build.py                      # 构建 + 跑全部用例与判据
    python build.py --clean               # 先清 build/
    python build.py --skip-tests           # 只编译与静态检查
    python build.py --mutate-guid-identity # 仅变异构建（证明 AC-D0.4 有牙）
    python build.py --mutate-blocksize-static
"""

from __future__ import annotations

import argparse
import io
import os
import re
import subprocess
import sys
from contextlib import redirect_stdout
from pathlib import Path

PKG_DIR = Path(__file__).resolve().parent
REPO = PKG_DIR.parent
sys.path.insert(0, str(REPO / "verify"))
import stfs_pkg as pkg  # noqa: E402
import rule_registry  # noqa: E402  （F 段规则登记表：AC-D0.24 的负对照用它构造）

PKG_NAME = "D0-卷与分区管理"

def _meta_sources():
    """照抄包 40 的 `SPEC.sources`（**唯一清单来源**，不手抄）。

    2026-12-16（件187 第二笔的连带）：本包原来手抄 40 的源清单，E0 批次给 40 加了
    `refcount.c` / `refcount_store.c` 却没同步 ⇒ `AC-D0.24` 的测试链接期报
    `undefined symbol: stfs_meta_refcount_*`。手抄清单是四处同型的洞（05 / 50 / D0 / A0），
    一律改成从 40 的 SPEC 推导：40 加一条源 ⇒ 本包自动跟上。
    """
    import importlib.util

    p = Path(__file__).resolve().parent.parent / "40-元数据引擎" / "build.py"
    s = importlib.util.spec_from_file_location("stfs_pkg40_build", p)
    m = importlib.util.module_from_spec(s)
    s.loader.exec_module(m)
    return [f"40-元数据引擎/{n}" for n in m.SPEC.sources]


SPEC = pkg.PackageSpec(
    name=PKG_NAME,
    # 自有源：只能是本包目录内的裸文件名（§14.1）
    sources=["d0_guid.c", "d0_part_table.c", "d0_geometry.c", "d0_volume.c", "d0_format.c",
             "d0_selfdesc.c",
             # 半格式化意图记录（1a）：纯函数（marker 构造/自校验 + 补全动作的输入检查）。
             "d0_format_marker.c"],
    headers=["d0_guid.h", "d0_part_table.h", "d0_geometry.h", "d0_volume.h", "d0_format.h",
             "d0_selfdesc.h", "d0_format_marker.h"],
    tests=[
        "test/test_guid.c",                # 唯一运行器（main）+ AC-D0.1 / .2
        "test/test_guid_independent.c",    # AC-D0.3 / .4
        "test/test_mbr.c",                 # AC-D0.6 / .7 / .11
        "test/test_gpt.c",                 # AC-D0.8 / .9 / .10 / .13
        "test/test_gpt_independent.c",     # AC-D0.12
        # 2026-11-27：**外部权威生成器**造的 GPT（Windows Initialize-Disk）字节夹具 + 回归判据。
        # 起因：GPT 的 CRC 曾误用 CRC32C（UEFI 规范要 IEEE CRC32）⇒ D0 读不了任何真 GPT；
        # "自己生成、自己解析、自己验自己"永远发现不了这类错，故把真盘字节固化进用例。
        "test/gpt_extwin_fixture.c",       # 只含字节数组（无 main，无逻辑）
        "test/test_gpt_extwin.c",          # AC-D0.9/.10 的外部真 GPT 回归
        "test/test_align.c",               # AC-D0.14 / .15
        "test/test_types.c",               # AC-D0.16
        "test/test_blocksize.c",           # AC-D0.17 / .18
        "test/test_volume.c",              # AC-D0.20 / .21 / .22
        "test/test_format.c",              # AC-D0.24 —— ⚠ 必须在 test_static.c **之前**
        "test/test_vformat.c",             # AC-D0.32 / .33（格式化标志位的实现与有牙）
        "test/test_marker.c",              # AC-D0.36（1a：意图记录与补全动作的纯逻辑）
        "test/test_static.c",              # AC-D0.28 / .29
    ],
    # 纯逻辑层：无平台代码、无宿主头 ⇒ 五份实现源都必须能 freestanding 编译
    uefi_sources=["d0_guid.c", "d0_part_table.c", "d0_geometry.c", "d0_volume.c", "d0_format.c",
                  "d0_selfdesc.c", "d0_format_marker.c"],
    # B6（一块对一库、多系统同库）：opt-in 静态库产物 —— 同一份源码出 Windows/Linux/UEFI 三库。
    # 落点与命名见 `verify/stfs_pkg.py` 文件头；本项**只影响构建产物**，功能源码零改动。
    # D0 的**自有**编译流程（本文件末尾的专属判据/负对照/变异）照跑不改：库产物走的是
    # 共享库第 [4b/6] 阶段（`pkg.build`），与 D0 的额外判据互不干扰。
    lib_targets=["windows-x86_64", "linux-x86_64", "uefi-x86_64"],
    # 层级裁定（统筹 2026-09-26）：D0 属盘上格式/存储面，与 20/30 平级；
    # 允许引它们的**公开头**：20 的 CRC32C（safepath.h）与盘上布局
    # （stfs_disk_layout.h —— 布局公式的唯一实现点）、30 的 FS 扇区常量
    # （stfs_storage_layout.h —— `STFS_ST_SECTOR_BYTES` 的唯一事实源在包 30，
    # 不在包 20；开发包 §2.1 原文有误，已由统筹认定按实测）、40 的卷结构产出入口
    # （meta.h —— `AC-D0.24` 要求"格式化入口产出 StFS 卷结构"，而**盘上结构怎么写**
    # 的唯一所有者是包 40；D0 只消费其公开 API）。
    includes=["20-兼容层与安全路径", "30-存储抽象层", "40-元数据引擎"],
    # CRC32C 归包 20（§3"不自写"）：S1 是纯逻辑层（不碰设备 IO），但仍要引这一份纯函数，
    # 否则就会出现第二份 CRC32C 实现（D-70 那类教训）。开发包 §2.3 的"S1 无 link_only"
    # 表述有误，已由统筹认定按 §3 执行。
    # `AC-D0.24` 追加：`d0_format_volume()` 把卷结构产出**委托**给包 40，
    # 故测试链接闭包必须带上 20 的扇区 IO 路径与 30/40/50 的实现源
    # （与 `tools/build.py` 的 `TOOL_PKGS` 同一份闭包；这些源**不进**本包交付面、
    #  不参与本包的 UEFI 与无分配扫描 —— 那是 `link_only` 的语义）。
    link_only=[
        "20-兼容层与安全路径/safepath_crc32c.c",
        "20-兼容层与安全路径/safepath.c",
        # ★task-200：卷头 v3 的构造/校验（`d0_vf_check_selfdesc()` 调它；格式化写入在 40）
        "20-兼容层与安全路径/stfs_volhead.c",
        "20-兼容层与安全路径/safepath_platform_user.c",
        "30-存储抽象层/storage.c",
        "30-存储抽象层/storage_crc.c",
        "30-存储抽象层/storage_badsector.c",
        "30-存储抽象层/stfs_geo.c",
        "30-存储抽象层/storage_smart.c",
        # 40 的**整份源清单**：`*_meta_sources()` 从 40 自己的 `SPEC.sources` 推导（不是手抄）。
        # 历史上已经漏登记三次（df3e7b2 的 file 层 / lock.c / quota.c / usn.c），
        # 第四次是 E0 的 refcount* —— 这次不再补第 17、18 行，改成推导。
        *_meta_sources(),
        "50-日志体系与恢复/journal_layout.c",
        "50-日志体系与恢复/journal_alloc.c",
        "50-日志体系与恢复/layer.c",
        "50-日志体系与恢复/recover.c",
        "50-日志体系与恢复/checkpoint.c",
        "50-日志体系与恢复/recover_shard.c",
    ],
    ac_prefix="AC-D0",
    ac_first=1,
    ac_last=31,
    # 默认关闭：AC-D0.25 的机器判据在真机取证层（vm_smoke.py），连续区间必缺这一格；
    # 逐条齐备性改由本文件 AC_REGISTRY（正例 + 负对照）机械核对。
    ac_markers_required=False,
    # ★L5：验收矩阵「逐条 [x]」的显式豁免（不是默认关）。
    #   理由：连续区间 [1,31] 里 **AC-D0.25 缺一格**（其机器判据在真机取证层 vm_smoke.py），
    #   区间式检查对它天然不成立；逐条齐备性由本文件 AC_REGISTRY（正例+负对照）机械核对。
    #   撤销条件：AC-D0.25 的 [x] 在 meta 文档补齐、或把它移出连续区间后，删掉这一行。
    freeze_ac_exempt_reason=("AC-D0.25 的机器判据在真机取证层，连续区间 [1,31] 必缺这一格；"
                             "逐条齐备性由 build.py 的 AC_REGISTRY 正例+负对照核对"),
    meta_doc="D0-卷与分区管理/开发包.md",
    extra_notes=[
        "本批 = S1 最小切片「分区表读写纯逻辑层」+ AC-D0.24 格式化入口（摆位归本包、"
        "卷结构落盘委托包 40）。",
        "AC-D0.24（格式化入口）已落地：摆位经包 20 的布局接口，卷结构产出经包 40；",
        "AC-D0.25（格式化产出的卷可被包 20 按偏移打开）的**核心命题**已于 2026-09-26 在"
        "真固件（QEMU+OVMF）上具备，验证载体为真机取证层"
        "（tools/vm/d0_mkpart.c + uefi_partition.c + verify/vm_smoke.py）；",
        "AC-D0.25 的字面闭合尚未落账（须由 D0 格式化入口产出的卷经真机读回，下一阶段）；"
        "详见 FREEZE.md §6.4 / §6.5。",
        "真实挂载 / 实机引导未验，留人工（FREEZE.md 已写明）。",
    ],
)

# ------------------------------------------------------------------ 用例注册表
#
# 每条 AC 一个正例标记 + 一个负对照标记。两半都必须在输出里出现，
# 否则 AC-D0.31 判红（"要求了却没做，不许静默跳过"）。
# 负对照一律是"预期报错/预期报差异"：打印 -NEG 且 PASS 表示如期红了。
AC_REGISTRY: dict[str, tuple[str, str]] = {
    "AC-D0.1": ("[D0-AC-D0.1] PASS", "[D0-AC-D0.1-NEG] PASS"),
    "AC-D0.2": ("[D0-AC-D0.2] PASS", "[D0-AC-D0.2-NEG] PASS"),
    "AC-D0.3": ("[D0-AC-D0.3] PASS", "[D0-AC-D0.3-NEG] PASS"),
    "AC-D0.4": ("[D0-AC-D0.4] PASS", "[D0-AC-D0.4-MUT] PASS"),
    "AC-D0.5": ("[D0-AC-D0.5] PASS", "[D0-AC-D0.5-NEG] PASS"),
    "AC-D0.6": ("[D0-AC-D0.6] PASS", "[D0-AC-D0.6-NEG] PASS"),
    "AC-D0.7": ("[D0-AC-D0.7] PASS", "[D0-AC-D0.7-NEG] PASS"),
    "AC-D0.8": ("[D0-AC-D0.8] PASS", "[D0-AC-D0.8-NEG] PASS"),
    "AC-D0.9": ("[D0-AC-D0.9] PASS", "[D0-AC-D0.9-NEG] PASS"),
    "AC-D0.10": ("[D0-AC-D0.10] PASS", "[D0-AC-D0.10-NEG] PASS"),
    "AC-D0.11": ("[D0-AC-D0.11] PASS", "[D0-AC-D0.11-NEG] PASS"),
    "AC-D0.12": ("[D0-AC-D0.12] PASS", "[D0-AC-D0.12-NEG] PASS"),
    "AC-D0.13": ("[D0-AC-D0.13] PASS", "[D0-AC-D0.13-NEG] PASS"),
    "AC-D0.14": ("[D0-AC-D0.14] PASS", "[D0-AC-D0.14-NEG] PASS"),
    "AC-D0.15": ("[D0-AC-D0.15] PASS", "[D0-AC-D0.15-NEG] PASS"),
    "AC-D0.16": ("[D0-AC-D0.16] PASS", "[D0-AC-D0.16-NEG] PASS"),
    "AC-D0.17": ("[D0-AC-D0.17] PASS", "[D0-AC-D0.17-NEG] PASS"),
    "AC-D0.18": ("[D0-AC-D0.18] PASS", "[D0-AC-D0.18-NEG] PASS"),
    "AC-D0.19": ("[D0-AC-D0.19] PASS", "[D0-AC-D0.19-NEG] PASS"),
    "AC-D0.20": ("[D0-AC-D0.20] PASS", "[D0-AC-D0.20-NEG] PASS"),
    "AC-D0.21": ("[D0-AC-D0.21] PASS", "[D0-AC-D0.21-NEG] PASS"),
    "AC-D0.22": ("[D0-AC-D0.22] PASS", "[D0-AC-D0.22-NEG] PASS"),
    "AC-D0.23": ("[D0-AC-D0.23] PASS", "[D0-AC-D0.23-NEG] PASS"),
    # 正例由 `test/test_format.c` 打印；负对照由 `check_ac_d0_24_neg()` 用**临时副本**
    # 构造"把布局公式内联进 D0"的违规，交给 F 段扫描器判红（规格 §4.8 原文的负对照）。
    "AC-D0.24": ("[D0-AC-D0.24] PASS", "[D0-AC-D0.24-NEG] PASS"),
    "AC-D0.26": ("[D0-AC-D0.26] PASS", "[D0-AC-D0.26-NEG] PASS"),
    "AC-D0.27": ("[D0-AC-D0.27] PASS", "[D0-AC-D0.27-NEG] PASS"),
    "AC-D0.28": ("[D0-AC-D0.28] PASS", "[D0-AC-D0.28-NEG] PASS"),
    "AC-D0.29": ("[D0-AC-D0.29] PASS", "[D0-AC-D0.29-NEG] PASS"),
    "AC-D0.30": ("[D0-AC-D0.30] PASS", "[D0-AC-D0.30-NEG] PASS"),
    # E4-补（2026-11-11）：`STFS_FORMAT_ZERO_METADATA` / `STFS_FORMAT_VERIFY` 的**实现**。
    # 为什么编号在 32/33：`ac_last` 仍是 31（框架窗口不动，同 `AC-D0.25` 的处置口径），
    # 两条的齐备性由本文件的 `AC-D0.31` 注册表自检覆盖；证据在 `test/test_vformat.c`。
    "AC-D0.32": ("[D0-AC-D0.32] PASS", "[D0-AC-D0.32-NEG] PASS"),
    "AC-D0.33": ("[D0-AC-D0.33] PASS", "[D0-AC-D0.33-NEG] PASS"),
    # AC-D0.34：分区自述（清残留 + 自述）在 **API 路径** 落盘 —— 人类 2026-10-01 判据 A/B。
    "AC-D0.34": ("[D0-AC-D0.34] PASS", "[D0-AC-D0.34-NEG] PASS"),
    # AC-D0.35：卷 uuid 必须带设备身份、不伪装 RFC 4122 v4（人类 2026-11-11 裁定）。
    "AC-D0.35": ("[D0-AC-D0.35] PASS", "[D0-AC-D0.35-NEG] PASS"),
    # AC-D0.36（1a）：半格式化**意图记录**（marker）与补全动作的输入检查/计划。
    # 正例 + 负对照都在 `test/test_marker.c`（篡改四类各自被对应判据抓到、修好即绿）。
    "AC-D0.36": ("[D0-AC-D0.36] PASS", "[D0-AC-D0.36-NEG] PASS"),
}
# 注：`AC-D0.31` 自身的标记在收尾时打印（它核对的就是上面这张表）。

# ------------------------------------------------------------------ 扫描模式

# GUID 端序转换的**最小特征**：对前 4 字节做下标置换的赋值（Data1 的反转）。
# 若某个包（或宏包装）自己又写了一份，这里就会多出一处。
GUID_SWAP_RE = re.compile(r"\b\w+\s*\[\s*([0-3])\s*\]\s*=\s*\w+\s*\[\s*([0-3])\s*\]")

# "按 512 硬推"的形态：块大小上下文里出现字面量 512。
HARD_512_RE = re.compile(
    r"(?:block_size|blk_size|block_bytes|device_block|sector_size)\b[^\n;]{0,40}?\b512\b"
    r"|\b512\b[^\n;]{0,20}?\b(?:block_size|blk_size|block_bytes|device_block)\b"
)

# 分区/卷管理不得 include 别包**内部**头：已用空间的判定权在调用方（AC-D0.23）。
#
# `AC-D0.24`（2026-09-27，本批）把 `meta.h` 从"内部头"调整为**允许的公开头**：
#   · 判据的本意是"已用空间的判定权在调用方"，它防的是 `meta_internal.h` 一类
#     **内部**头（含实现细节、别包私有结构）；
#   · `meta.h` 是包 40 的**公开交付面**（其 `build.py` 声明为包内公共头、API 装配层
#     也只用它），`stfs_meta_ledger_format()` 是"卷结构怎么写"的**唯一所有者入口**；
#   · 格式化入口要"产出 StFS 卷结构"，本包**不得**自建盘上结构 ⇒ 必须委托该入口。
# 结论：`meta.h` 移出禁区；`stfs_meta_layout.h`（字段级布局内部头）**仍在禁区**
#       ——本包不碰任何盘上字段偏移，那是包 40 的事。
FORBIDDEN_INCLUDES = (
    '"meta_internal.h"', '"journal.h"',
    '"stfs_meta_layout.h"', '"stfs_journal_layout.h"',
)

# 死线（10-公共约定 §15）：设备/真实卷路径前缀与宿主分区工具。
DEVICE_PATH_SUBSTR = ("\\\\.\\", "/dev/sd", "/dev/nvme", "/dev/hd")
HOST_TOOL_RE = re.compile(r"\b(diskpart|sgdisk|parted|mkfs|bcdboot|bootsect)\b", re.I)
# 纯逻辑层：不得打开设备或文件（本包连一个 IO 调用都不该有）。
IO_API_RE = re.compile(r"\b(CreateFileA|CreateFileW|DeviceIoControl|SetFilePointer|fopen|freopen)\s*\(")

ALLOC_RE = re.compile(r"\b(malloc|calloc|realloc)\s*\(|operator\s+new\b")
HOST_HEADER_RE = re.compile(r"#\s*include\s*<(string|stdio|stdlib|assert|memory|ctype|time)\.h>")

# 块大小不得落进全局/静态存储（AC-D0.18 的结构性判据）。
STATIC_BLOCK_RE = re.compile(
    r"\bstatic\b[^\n;]{0,40}\b\w*(?:block_size|blk_size|sector_size)\w*\b"
)

MUTATION_BLOCK_RE = re.compile(r"\s*#\s*if\s+defined\s*\(\s*D0_TEST_MUTATE")


def strip_c_comments(text: str) -> str:
    """去掉 C 注释（`/* … */` 与 `//`），只留会被编译的代码。

    为什么需要：`d0_part_table.h` 的头部注释**必须**写出"本包源码内不得出现 `0x7F`"
    这条纪律（否则下一位读者不知道禁区在哪），而 `AC-D0.16` 判的是**代码里**的
    字面量。判据落在"会被编译的东西"上才是本意；负对照样本不带注释，
    所以扫描器的牙不会被这次收窄磨掉。
    """
    out = re.sub(r"/\*.*?\*/", " ", text, flags=re.S)
    out = re.sub(r"//[^\n]*", " ", out)
    return out


def read_text(path: Path) -> str:
    return path.read_text(encoding="utf-8", errors="replace")


def impl_files() -> list[tuple[str, Path]]:
    return [(f"{PKG_NAME}/{n}", PKG_DIR / n) for n in SPEC.sources + SPEC.headers]


def test_files() -> list[tuple[str, Path]]:
    return [(f"{PKG_NAME}/{n}", PKG_DIR / n) for n in SPEC.tests]


def strip_mutation_blocks(text: str) -> str:
    """去掉"仅测试构建"的变异块（它们是被 spec 明令要求的测试钩子，不是实现路径）。

    这样扫描器判的是**正常构建会编译到的那些行**；变异钩子由
    `--mutate-*` 那两条定向变异单独验证。
    """
    out, skip = [], False
    for line in text.splitlines():
        if MUTATION_BLOCK_RE.match(line):
            skip = True
            continue
        if skip and re.match(r"\s*#\s*endif", line):
            skip = False
            continue
        if not skip:
            out.append(line)
    return "\n".join(out)


# ------------------------------------------------------------------ 单项判据


def check_ac_d0_5() -> tuple[bool, list[str]]:
    """GUID 端序转换的唯一实现点：全仓（各包实现源 + D0 头）命中**文件数** == 1。"""
    hits: list[str] = []
    texts: dict[str, str] = {}
    specs, _ = pkg.collect_specs(REPO)
    for name, spec in specs:
        for rel in spec.sources:
            p = REPO / name / rel
            if p.exists():
                texts[f"{name}/{rel}"] = read_text(p)
    for rel in SPEC.headers:
        texts[f"{PKG_NAME}/{rel}"] = read_text(PKG_DIR / rel)

    for path, text in sorted(texts.items()):
        if any(m.group(1) != m.group(2) for m in GUID_SWAP_RE.finditer(text)):
            hits.append(path)

    expect = f"{PKG_NAME}/d0_guid.c"
    ok = (len(hits) == 1 and hits[0] == expect)
    detail = f"hits={len(hits)} file={hits[0] if hits else '-'}"
    if not ok:
        detail += f"（唯一实现点应为 {expect}；实得 {hits}）"
    lines = [f"[D0-AC-D0.5] {'PASS' if ok else 'FAIL'} {detail}"]

    # 负对照：合成一份"第二处实现"，必须被抓到
    synth = "void f(const uint8_t *in, uint8_t *out) {\n    out[0] = in[3];\n    out[3] = in[0];\n}\n"
    synth_hits = sum(1 for m in GUID_SWAP_RE.finditer(synth) if m.group(1) != m.group(2))
    neg_ok = synth_hits > 0
    lines.append(f"[D0-AC-D0.5-NEG] {'PASS' if neg_ok else 'FAIL'} synth_hits={synth_hits}")
    return (ok and neg_ok), lines


def check_ac_d0_16() -> tuple[bool, list[str]]:
    """分区类型标识必须由调用方传入：非测试源里不得出现受限字面量。"""
    bad: list[str] = []
    for path, p in impl_files():
        low = strip_c_comments(read_text(p)).lower()
        if "0x7f" in low:
            bad.append(f"{path}:0x7F")
        for frag in ("13073c46", "c0da-4696-817f", "6d12902515e3"):
            if frag in low:
                bad.append(f"{path}:{frag}")
    ok = not bad
    lines = [f"[D0-AC-D0.16] {'PASS' if ok else 'FAIL'} literals={len(bad)}"
             + ("" if ok else f" {bad}")]

    # 夹具例外必须标注来源（§3）；否则"夹具里出现"就成了借口
    unannotated = []
    for path, p in test_files():
        text = read_text(p)
        low = text.lower()
        if "0x7f" in low or "13073c46" in low:
            if "10-公共约定" not in text:
                unannotated.append(path)
    ok2 = not unannotated
    lines.append(f"[D0-AC-D0.16-FIX] {'PASS' if ok2 else 'FAIL'} "
                 f"夹具受限字面量均已标注来源" + ("" if ok2 else f" 未标注：{unannotated}"))

    synth = "static const uint8_t type_byte = 0x7Fu;\n"
    neg_ok = ("0x7f" in synth.lower())
    lines.append(f"[D0-AC-D0.16-NEG] {'PASS' if neg_ok else 'FAIL'} synth_hit={int(neg_ok)}")
    return (ok and ok2 and neg_ok), lines


def check_ac_d0_19() -> tuple[bool, list[str]]:
    """全源码无"按 512 硬推"：块大小上下文里不得出现字面量 512。"""
    hits: list[str] = []
    for path, p in impl_files():
        text = strip_mutation_blocks(read_text(p))
        for lineno, line in enumerate(text.splitlines(), 1):
            if HARD_512_RE.search(line):
                hits.append(f"{path}:{lineno}")
    ok = not hits
    lines = [f"[D0-AC-D0.19] {'PASS' if ok else 'FAIL'} hits={len(hits)}"
             + ("" if ok else f" {hits}")]

    # 正面证据：FS 扇区字节数只从所有者（包 30）的常量取
    uses = sum(read_text(PKG_DIR / n).count("STFS_ST_SECTOR_BYTES") for n in SPEC.sources)
    ok2 = uses >= 1
    lines.append(f"[D0-AC-D0.19-FIX] {'PASS' if ok2 else 'FAIL'} "
                 f"STFS_ST_SECTOR_BYTES 引用={uses}")

    synth = "uint32_t blk_size = 512;\n"
    neg_ok = HARD_512_RE.search(synth) is not None
    lines.append(f"[D0-AC-D0.19-NEG] {'PASS' if neg_ok else 'FAIL'} synth_hit={int(neg_ok)}")
    return (ok and ok2 and neg_ok), lines


def check_ac_d0_18_scan() -> tuple[bool, list[str]]:
    """块大小不得落进全局/静态存储（结构性判据，与交错用例互补）。"""
    hits: list[str] = []
    for path, p in impl_files():
        text = strip_mutation_blocks(read_text(p))
        for lineno, line in enumerate(text.splitlines(), 1):
            if STATIC_BLOCK_RE.search(line):
                hits.append(f"{path}:{lineno}")
    ok = not hits
    lines = [f"[D0-AC-D0.18-SCAN] {'PASS' if ok else 'FAIL'} hits={len(hits)}"
             + ("" if ok else f" {hits}")]
    synth = "static uint32_t g_blk_size;\n"
    neg_ok = STATIC_BLOCK_RE.search(synth) is not None
    lines.append(f"[D0-AC-D0.18-SCAN-NEG] {'PASS' if neg_ok else 'FAIL'} "
                 f"synth_hit={int(neg_ok)}")
    return (ok and neg_ok), lines


def check_ac_d0_23() -> tuple[bool, list[str]]:
    """不 include 别包**内部**头：`D0` 不得自行读文件系统元数据判断已用空间。

    `AC-D0.24` 起，包 40 的**公开头** `meta.h`（卷结构产出的唯一所有者入口）不在禁区；
    禁区是 `stfs_meta_layout.h` 一类**字段级内部头**（见 `FORBIDDEN_INCLUDES` 的说明）。
    """
    hits: list[str] = []
    for path, p in impl_files():
        text = read_text(p)
        for inc in FORBIDDEN_INCLUDES:
            if inc in text:
                hits.append(f"{path}:{inc}")
    ok = not hits
    lines = [f"[D0-AC-D0.23] {'PASS' if ok else 'FAIL'} hits={len(hits)}"
             + ("" if ok else f" {hits}")]
    synth = '#include "meta_internal.h"\n'
    neg_ok = any(inc in synth for inc in FORBIDDEN_INCLUDES)
    lines.append(f"[D0-AC-D0.23-NEG] {'PASS' if neg_ok else 'FAIL'} synth_hit={int(neg_ok)}")
    return (ok and neg_ok), lines


def check_ac_d0_26() -> tuple[bool, list[str]]:
    """实机安全红线（死线）：不得出现设备路径前缀 / 宿主分区工具 / 任何 IO 打开。"""
    targets = impl_files() + test_files()
    bad: list[str] = []
    for path, p in targets:
        text = read_text(p)
        for frag in DEVICE_PATH_SUBSTR:
            if frag in text:
                bad.append(f"{path}:设备路径 {frag!r}")
        m = HOST_TOOL_RE.search(text)
        if m:
            bad.append(f"{path}:宿主工具 {m.group(1)}")
        m2 = IO_API_RE.search(text)
        if m2:
            bad.append(f"{path}:IO 调用 {m2.group(1)}")
    ok = not bad
    lines = [f"[D0-AC-D0.26] {'PASS' if ok else 'FAIL'} hits={len(bad)}"
             + ("" if ok else f" {bad}")]

    synth = 'int h = (int)CreateFileA("\\\\.\\PhysicalDrive0", 0, 0, 0, 3, 0, 0);\n'
    neg_ok = (any(f in synth for f in DEVICE_PATH_SUBSTR) and IO_API_RE.search(synth) is not None)
    lines.append(f"[D0-AC-D0.26-NEG] {'PASS' if neg_ok else 'FAIL'} synth_hit={int(neg_ok)}")
    return (ok and neg_ok), lines


def check_ac_d0_27() -> tuple[bool, list[str]]:
    """FREEZE.md 必须写明"真实挂载未验，留人工"与"实机引导未验，留人工"。"""
    fp = PKG_DIR / "FREEZE.md"
    text = read_text(fp) if fp.exists() else ""
    needed = ("真实挂载未验，留人工", "实机引导未验，留人工")
    missing = [s for s in needed if s not in text]
    ok = not missing
    lines = [f"[D0-AC-D0.27] {'PASS' if ok else 'FAIL'} freeze_strings={len(needed) - len(missing)}"
             + ("" if ok else f" 缺 {missing}")]
    stripped = text
    for s in needed:
        stripped = stripped.replace(s, "")
    neg_ok = any(s not in stripped for s in needed)
    lines.append(f"[D0-AC-D0.27-NEG] {'PASS' if neg_ok else 'FAIL'} "
                 f"（删掉固定字符串后必须判红）")
    return (ok and neg_ok), lines


def check_ac_d0_30() -> tuple[bool, list[str]]:
    """无动态分配、无宿主头。"""
    bad: list[str] = []
    for path, p in impl_files():
        text = read_text(p)
        m = ALLOC_RE.search(text)
        if m:
            bad.append(f"{path}:分配器 {m.group(0)}")
        m2 = HOST_HEADER_RE.search(text)
        if m2:
            bad.append(f"{path}:宿主头 {m2.group(0)}")
    ok = not bad
    lines = [f"[D0-AC-D0.30] {'PASS' if ok else 'FAIL'} hits={len(bad)}"
             + ("" if ok else f" {bad}")]
    cases = 0
    synth1 = '#include <string.h>\n'
    synth2 = "void *p = malloc(16);\n"
    hit1 = HOST_HEADER_RE.search(synth1) is not None
    hit2 = ALLOC_RE.search(synth2) is not None
    cases = int(hit1) + int(hit2)
    neg_ok = (cases == 2)
    lines.append(f"[D0-AC-D0.30-NEG] {'PASS' if neg_ok else 'FAIL'} cases={cases}")
    return (ok and neg_ok), lines


def check_ac_d0_24_neg() -> tuple[bool, list[str]]:
    """`AC-D0.24` 的负对照：**把一条布局公式故意内联进 `D0`** ⇒ F 段必须 FAIL。

    为什么负对照落在本文件而不是 C 用例里：`AC-D0.24` 的规格原文把负对照写成
    "故意内联 ⇒ `check_deps.py` F 段必须 FAIL"——那是 Python 侧的规则扫描，C 用例
    跑不了它。故本函数**用临时副本构造违规**（不污染正式源码，与 `check_ac_d0_28_neg`
    同法）：
      ① 读真实源文本 → ② 复制成 dict → ③ 把违规公式行拼进 **D0 的某个实现源**
      → ④ 交给 F 段的同一份判定实现（`verify/rule_registry.py`）→ 断言恰好 1 条违规；
      ⑤ 同一份判定喂**未篡改**的真实源 ⇒ 必须 0 条违规（证明"抓到的是注入的那一处"）。
    正式源码全程未被读写，只在内存里复制。
    """
    src_rel = f"{PKG_NAME}/d0_format.c"
    texts: dict[str, str] = {}
    for rel in SPEC.sources:
        texts[f"{PKG_NAME}/{rel}"] = read_text(PKG_DIR / rel)
    if src_rel not in texts:
        return False, [f"[D0-AC-D0.24-NEG] FAIL 临时副本的基准源不在 SPEC.sources：{src_rel}"]

    # 违规样本：副总账 LBA 的**推导公式重写**（规格 §14.4 的 R1 形态，
    # 与 `rule_registry.LAYOUT-SECONDARY-LBA.impl_patterns` 逐字对应）。
    # 必须写成一整行——F 段是按行扫描的（跨行书写会逃过扫描器，那是另一条纪律的事，
    # 这里要证明的是"命中即违规"）。
    one = ("uint64_t d0_neg_probe_secondary_lba(uint64_t total_sectors) { "
           "return (total_sectors / 2u) & "
           "~((uint64_t)STFS_LAYOUT_SECONDARY_ALIGN_SECTORS - 1u); }\n")
    polluted = dict(texts)
    polluted[src_rel] = texts[src_rel] + "\n" + one

    # `owner_header_texts=None`：本函数只判"注入的公式有没有被 F 段抓到"；
    # "所有者的唯一实现点是否真在头文件里"由 `verify/check_deps.py` 的 F 段全量判
    # （传空 dict 反而会得到"所有者没实现"的假违规——那不是本负对照要证的事）。
    v_clean, _ = rule_registry.evaluate_all(texts, {}, None)
    v_bad, notices = rule_registry.evaluate_all(polluted, {}, None)

    ok = (len(v_clean) == 0 and len(v_bad) == 1)
    detail = f"violations_clean={len(v_clean)} violations_inlined={len(v_bad)}"
    if v_bad:
        detail += f" 命中：{v_bad[0].splitlines()[0][:110]}"
    if not ok and not v_bad:
        detail += f"（注入样本未被 F 段规则命中：{notices[:1]}）"
    lines = [f"[D0-AC-D0.24-NEG] {'PASS' if ok else 'FAIL'} {detail}"]
    return ok, lines


def _ac31_src_text() -> str:
    """源码侧证据文本：**剔除 AC_REGISTRY 表本身** + 本包全部测试源。

    为什么必须剔除注册表：注册表里就写着每个标记的字面量（`"AC-D0.1": ("[D0-AC-D0.1] PASS", ...)`），
    不剔掉的话"源码里有没有这个标记"会被注册表**自证**成恒真 —— 那是第二类假绿
    （第一类是旧口径把"没跑到用例"误报成"缺标记"，见下方口径更正）。
    """
    keep = []
    skipping = False
    for line in read_text(PKG_DIR / "build.py").splitlines():
        if line.startswith("AC_REGISTRY"):
            skipping = True
            continue
        if skipping:
            if line.strip() == "}":
                skipping = False
            continue
        keep.append(line)
    parts = [chr(10).join(keep)]
    for t in SPEC.tests:
        parts.append(read_text(PKG_DIR / t))
    return chr(10).join(parts)

def _ac31_cause(combined: str, registry: dict, src: str) -> str:
    """三态成因：`src_missing` / `uncaptured` / `not_printed` / `ok`。

    **单一实现点**：正式判定与三条负对照都调它 —— 否则负对照会自己写一套判据，
    那就成了"用另一份实现证明这一份对"（本仓 §14.4 的经典坑）。
    """
    for ac, (pos, neg) in sorted(registry.items()):
        if pos.replace(" PASS", "") not in src or neg.replace(" PASS", "") not in src:
            return "src_missing"
    if "[D0-TEST-BINARY]" not in combined:
        return "uncaptured"
    for ac, (pos, neg) in sorted(registry.items()):
        if pos not in combined or neg not in combined:
            return "not_printed"
    return "ok"

def check_ac_d0_31(combined: str) -> tuple[bool, list[str]]:
    """每条 AC 至少一个正例 + 一个负对照（**源码侧 + 运行期侧两处**都要成立）。

    口径更正（2026-11-12，**为什么旧口径是错的**）：
      旧实现只用 `build_text`（六阶段构建的捕获输出）里有没有 `[D0-AC-x] PASS` 判断"标签在不在"。
      它把三件**完全不同**的事压成一句"缺标记"：
        ① 源码里根本没有（真缺，要补）；
        ② 源码有、但这次**没跑到用例**（`--skip-tests` / 编译或链接失败 / 二进制无输出）；
        ③ 源码有、用例跑了、但那条 printf 没执行到（提前 return / 半途退出）。
      实测后果（2026-11-12）：**干净树**上 D0 是绿的（`acs=34 negs=34`、exit 0）；
      加 `--skip-tests` 一跑，同一条判据就打印 `缺标记 [AC-D0.1, AC-D0.10, ...]` ——
      与 lib-40 全仓回归报的**逐字相同** ⇒ 标签从来都在，是"输出没进来"被误报成"标签缺"。

    新口径（对应裁定 7「不做检测：落设计规范铁则」——判据=门禁，让不合规**进不来**）：
      源码侧（结构事实，跑不跑都成立）+ 运行期侧（printf 真执行到了）**分开报**，
      "输出为空"单独成一类 ⇒ 诊断准确，不再让人去补不存在的标签。
    """
    src = _ac31_src_text()
    total = len(AC_REGISTRY) + 1
    miss_src = []
    miss_run = []
    for ac, (pos, neg) in sorted(AC_REGISTRY.items()):
        pk = pos.replace(" PASS", "")
        nk = neg.replace(" PASS", "")
        if pk not in src or nk not in src:
            miss_src.append(ac)
        if pos not in combined or neg not in combined:
            miss_run.append(ac)
    cause = _ac31_cause(combined, AC_REGISTRY, src)
    verdict = "PASS" if cause == "ok" else "FAIL"
    ok = (cause == "ok")
    head = ("[D0-AC-D0.31] " + verdict + " acs=" + str(total) + " negs=" + str(total)
            + "（本包自证 " + str(total) + " 条；AC-D0.25 的机器判据在真机取证层"
            + "verify/vm_smoke.py，见 FREEZE.md §6.4 / §6.5）")
    if cause == "src_missing":
        head += " 源码侧缺标记 " + str(miss_src) + "（**真的缺，要补正例与负对照**）"
    elif cause == "uncaptured":
        head += (" **测试输出未捕获 ⇒ 运行期标记无从核对**（源码侧 " + str(total) + " 条齐全）"
                 + "—— 这不是标签缺：本次没跑到用例（--skip-tests / 编译或链接失败 / 二进制无输出）")
    elif cause == "not_printed":
        head += (" 源码有、**运行期没打印** " + str(miss_run)
                 + "（printf 没执行到 ⇒ 用例没跑完/提前退出）")
    lines = [head]

    # —— 三条负对照：分别打红三种成因，证明判据不是恒绿 ——
    trimmed = dict(AC_REGISTRY)
    # 拼接而不是写整串：这个"被删掉的标记"字面量若整串出现在本文件里，
    # 就会落进源码侧证据文本 ⇒ 负对照自己被源码"自证"，永远打不红（第三类假绿）。
    deleted = "[D0-AC-D0.20" + "-NEG-DELETED] PASS"
    trimmed["AC-D0.20"] = (trimmed["AC-D0.20"][0], deleted)
    reg_missing = [ac for ac, (pos, neg) in sorted(trimmed.items())
                   if pos.replace(" PASS", "") not in src
                   or neg.replace(" PASS", "") not in src]
    src_removed = src.replace("[D0-AC-D0.1]", "[D0-AC-D0.1-REMOVED]")
    src_missing2 = [ac for ac, (pos, neg) in sorted(AC_REGISTRY.items())
                    if pos.replace(" PASS", "") not in src_removed
                    or neg.replace(" PASS", "") not in src_removed]
    # F4 修正（2026-11-12，假绿扫描自查）：原来是 not ("[D0-AC-" in "") ——
    # `"x" in ""` 永假 ⇒ 恒真 ⇒ 这条负对照**永远过**（看起来有判据）。
    # 现在真跑一次成因判定，且与正式判定**共用同一个实现点**（_ac31_cause）。
    empty_uncaptured = (_ac31_cause("", AC_REGISTRY, src) == "uncaptured")
    neg_ok = ("AC-D0.20" in reg_missing and "AC-D0.1" in src_missing2 and empty_uncaptured)
    lines.append("[D0-AC-D0.31-NEG] " + ("PASS" if neg_ok else "FAIL")
                 + "（三条负对照：注册表删一条 / 源码删一条 / 输出为空 分别判红）")
    return (ok and neg_ok), lines


# ------------------------------------------------------------------ 编译类负对照


def zig_env() -> dict:
    tmp = PKG_DIR / "build" / "zig-tmp"
    tmp.mkdir(parents=True, exist_ok=True)
    os.environ["TMP"] = str(tmp)
    os.environ["TEMP"] = str(tmp)
    os.environ["TMPDIR"] = str(tmp)
    os.environ["ZIG_GLOBAL_CACHE_DIR"] = str(PKG_DIR / "build" / "zig-cache")
    os.environ["ZIG_LOCAL_CACHE_DIR"] = os.environ["ZIG_GLOBAL_CACHE_DIR"]
    return os.environ


def run_cmd(cmd: list[str]) -> tuple[int, str]:
    p = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace")
    return p.returncode, (p.stdout or "") + (p.stderr or "")


def inc_flags() -> list[str]:
    api = pkg.find_api_dir(PKG_DIR)
    flags = ["-I", str(PKG_DIR)]
    if api:
        flags += ["-I", api]
    for dep in SPEC.includes:
        flags += ["-I", str((REPO / dep).resolve())]
    return flags


def check_ac_d0_28_neg(zig: str) -> tuple[bool, list[str]]:
    """注入**故意的错误期望值** ⇒ 编译必须失败；注入正确值 ⇒ 必须通过（证明机制有牙）。"""
    out_dir = PKG_DIR / "build" / "neg"
    out_dir.mkdir(parents=True, exist_ok=True)
    src = str(PKG_DIR / SPEC.tests[-1])      # test/test_static.c
    rc_bad, out_bad = run_cmd([zig, "cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                               "-DD0_TEST_EXPECT_GPT_HEADER_BYTES=93", *inc_flags(),
                               "-c", src, "-o", str(out_dir / "bad_size.o")])
    rc_good, _ = run_cmd([zig, "cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                          "-DD0_TEST_EXPECT_GPT_HEADER_BYTES=92", *inc_flags(),
                          "-c", src, "-o", str(out_dir / "good_size.o")])
    ok = (rc_bad != 0 and rc_good == 0)
    lines = [f"[D0-AC-D0.28-NEG] {'PASS' if ok else 'FAIL'} "
             f"rc_injected_bad={rc_bad} rc_injected_ok={rc_good}"
             + ("" if ok else f"\n{out_bad[:300]}")]
    return ok, lines


def check_ac_d0_29_neg(zig: str) -> tuple[bool, list[str]]:
    """合成"只含 uint32 成员"的结构体：其 _Alignof 为 4，断言 == 8 必须编译失败。"""
    out_dir = PKG_DIR / "build" / "neg"
    out_dir.mkdir(parents=True, exist_ok=True)
    src = out_dir / "bad_align.c"
    src.write_text(
        '#include "stfs.h"\n'
        "typedef struct d0_bad_align { uint32_t a; uint32_t b; } d0_bad_align_t;\n"
        'STFS_STATIC_ASSERT(_Alignof(d0_bad_align_t) == 8u, "故意违规：应编译失败");\n'
        "int main(void) { return 0; }\n", encoding="utf-8")
    src_ok = out_dir / "ok_align.c"
    src_ok.write_text(
        '#include "stfs.h"\n'
        "typedef struct d0_bad_align { uint32_t a; uint32_t b; } d0_bad_align_t;\n"
        'STFS_STATIC_ASSERT(_Alignof(d0_bad_align_t) == 4u, "System V AMD64 下应为 4");\n'
        "int main(void) { return 0; }\n", encoding="utf-8")
    rc_bad, out_bad = run_cmd([zig, "cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                               *inc_flags(), "-c", str(src), "-o", str(out_dir / "bad_align.o")])
    rc_ok, _ = run_cmd([zig, "cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                        *inc_flags(), "-c", str(src_ok), "-o", str(out_dir / "ok_align.o")])
    ok = (rc_bad != 0 and rc_ok == 0)
    lines = [f"[D0-AC-D0.29-NEG] {'PASS' if ok else 'FAIL'} "
             f"rc_bad_align={rc_bad} rc_ok_align={rc_ok}"
             + ("" if ok else f"\n{out_bad[:300]}")]
    return ok, lines


def build_variant(zig: str, define: str, tag: str) -> tuple[str | None, str]:
    """带某个测试宏重建整个测试二进制并运行；返回 (输出, 错误)。"""
    out_dir = PKG_DIR / "build" / f"variant-{tag}"
    out_dir.mkdir(parents=True, exist_ok=True)
    inc = inc_flags()
    common = [zig, "cc", "-std=c11", "-Wall", "-Wextra", "-Werror", f"-D{define}", *inc]
    objs = []
    for name in SPEC.sources:
        obj = out_dir / (name + ".o")
        rc, out = run_cmd([*common, "-c", str(PKG_DIR / name), "-o", str(obj)])
        if rc != 0:
            return None, f"变异构建编译失败（{name}）：\n{out[:400]}"
        objs.append(str(obj))
    exe = out_dir / ("d0_variant.exe" if os.name == "nt" else "d0_variant")
    cmd = [*common, "-o", str(exe), *[str(PKG_DIR / t) for t in SPEC.tests], *objs,
           *[str((REPO / s).resolve()) for s in SPEC.link_only]]
    rc, out = run_cmd(cmd)
    if rc != 0:
        return None, f"变异构建链接失败：\n{out[:400]}"
    _rc, run_out = run_cmd([str(exe)])
    return run_out, ""


def check_mutations(zig: str) -> tuple[bool, list[str]]:
    """两条定向变异：证明 AC-D0.4 与 AC-D0.18 的用例**有牙**。"""
    lines: list[str] = []

    out, err = build_variant(zig, "D0_TEST_MUTATE_GUID_IDENTITY", "guid-identity")
    ok = bool(out) and re.search(r"\[D0-AC-D0\.4\] FAIL", out) is not None
    lines.append(f"[D0-AC-D0.4-MUT] {'PASS' if ok else 'FAIL'} "
                 f"（转换改恒等后 AC-D0.4 必须报红）" + (f" {err[:200]}" if err else ""))

    out2, err2 = build_variant(zig, "D0_TEST_MUTATE_BLOCKSIZE_STATIC", "blocksize-static")
    ok2 = bool(out2) and re.search(r"\[D0-AC-D0\.18\] FAIL", out2) is not None
    lines.append(f"[D0-AC-D0.18-NEG] {'PASS' if ok2 else 'FAIL'} "
                 f"（块大小落进静态变量后交错用例必须报红）" + (f" {err2[:200]}" if err2 else ""))
    return (ok and ok2), lines


# ------------------------------------------------------------------ 主流程


def main() -> int:
    ap = argparse.ArgumentParser(description=f"构建与验收：{PKG_NAME}")
    ap.add_argument("--clean", action="store_true", help="先清 build/ 再构建")
    ap.add_argument("--skip-tests", action="store_true", help="只编译与静态检查")
    ap.add_argument("--mutate-guid-identity", action="store_true",
                    help="仅做「转换改恒等」的变异构建（证明 AC-D0.4 有牙）")
    ap.add_argument("--mutate-blocksize-static", action="store_true",
                    help="仅做「块大小落进静态变量」的变异构建（证明 AC-D0.18 有牙）")
    pkg.add_opt_argument(ap)
    args = ap.parse_args()

    zig = pkg.find_zig(REPO)
    zig_env()

    if args.mutate_guid_identity or args.mutate_blocksize_static:
        if not zig:
            print("找不到 zig：无法做变异构建")
            return 2
        if args.mutate_guid_identity:
            out, err = build_variant(zig, "D0_TEST_MUTATE_GUID_IDENTITY", "guid-identity")
            print(out or err)
            ok = bool(out) and re.search(r"\[D0-AC-D0\.4\] FAIL", out) is not None
            print(f"[D0-AC-D0.4-MUT] {'PASS' if ok else 'FAIL'}")
            return 0 if ok else 1
        out, err = build_variant(zig, "D0_TEST_MUTATE_BLOCKSIZE_STATIC", "blocksize-static")
        print(out or err)
        ok = bool(out) and re.search(r"\[D0-AC-D0\.18\] FAIL", out) is not None
        print(f"[D0-AC-D0.18-NEG] {'PASS' if ok else 'FAIL'}")
        return 0 if ok else 1

    # ---------- ① 六阶段构建（共享库） ----------
    buf = io.StringIO()
    with redirect_stdout(buf):
        rc = pkg.build(SPEC, PKG_DIR, args.clean, args.skip_tests, args.opt)
    build_text = buf.getvalue()
    print(build_text, end="")

    # ---------- ② D0 专属机械判据 ----------
    print("\n=== [D0/判据] 源码扫描与文档判据（每条自带合成样本的负对照） ===")
    extra: list[str] = []
    ok_all = (rc == 0)
    for fn in (check_ac_d0_5, check_ac_d0_16, check_ac_d0_19, check_ac_d0_18_scan,
               check_ac_d0_23, check_ac_d0_26, check_ac_d0_27, check_ac_d0_30,
               check_ac_d0_24_neg):
        ok, lines = fn()
        ok_all = ok_all and ok
        extra += lines
        for ln in lines:
            print("  " + ln)

    # ---------- ③ 编译类负对照 + 定向变异 ----------
    print("\n=== [D0/判据] 编译期负对照与定向变异（证明用例有牙） ===")
    if zig and not args.skip_tests:
        ok, lines = check_ac_d0_28_neg(zig)
        ok_all = ok_all and ok
        extra += lines
        for ln in lines:
            print("  " + ln)
        ok, lines = check_ac_d0_29_neg(zig)
        ok_all = ok_all and ok
        extra += lines
        for ln in lines:
            print("  " + ln)
        ok, lines = check_mutations(zig)
        ok_all = ok_all and ok
        extra += lines
        for ln in lines:
            print("  " + ln)
    else:
        print("  SKIP  编译期负对照与变异（--skip-tests 或找不到 zig）—— **不算通过**")
        ok_all = False

    # ---------- ④ 逐条 AC 齐备性（最后跑：它核对上面的全部标记） ----------
    print("\n=== [D0/判据] AC 覆盖自检（每条至少 1 正例 + 1 负对照） ===")
    combined = build_text + "\n" + "\n".join(extra)
    ok, lines = check_ac_d0_31(combined)
    ok_all = ok_all and ok
    for ln in lines:
        print("  " + ln)

    print("\n================ D0-卷与分区管理 验收结果 ================")
    if ok_all:
        print("  全部通过（六阶段构建 + D0 专属判据 + 负对照）")
        return 0
    print("  存在未通过项：见上面的 FAIL 行")
    return 1


if __name__ == "__main__":
    sys.exit(main())
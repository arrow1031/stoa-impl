#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""capability_bits.py —— 27 个能力位的「宣称 vs 实测」一致性判据（工单 #17）.

为什么要有它
------------
O0 普查（docs/OPCODE-OWNERSHIP-2026-12-09.md §3）逐位核过 27 个 STFS_CAP_*，查出三类毛病：
低报（有能力不宣称）、易用性（位=0 却把对外面摆在桌上，调用者读成"不支持"走错分支）、
"位说有但没人能证明真做得到"。"我读过代码，应该没问题"不是证据 —— 位与用例分家以后，
下一个人没法核，也没人会发现它悄悄漂回去。

所以这张表每一行必须回答两件事：
  1. 位值是多少（从**源码申报点现算**，不手抄）；
  2. 这个位值的依据是什么（能用 ⇒ 必须有一条**能红**的行为证据锚点；不能用/未验证 ⇒
     必须写清为什么，且**不许**同时留着"用得上"的对外面）。

判据（任一条不成立 ⇒ 退出码 1，门禁红）
----------------------------------------
  A. stfs.h 的 27 个位 == 表里的 27 行（多一个、少一个都红）；
  B. 表里的「宣称」== 源码现算的掩码（40/meta.h 宏 ∪ 30/storage_smart.c 赋值
     − 40/ledger.c 的显式清除）；
  C. 宣称=1 ⇒ 结论必须是「能用」，且证据锚点（文件 + 字面量）**真的在仓库里**；
     删掉那条断言 ⇒ 本判据红 —— 这就是"证据能红"的意思；
  D. 宣称=0 ⇒ 结论不得是「能用」，且 public_face 必须为空 ——
     **"位说没有却还留着对外面"是易用性缺陷**（工单 #17 第一处就是这么来的）；
  E. 结论只许三种：能用 / 不能用 / 未验证；「未验证」必须写原因；
  F. verify/capability-bits.md 的表与这里的表逐行一致（改位不改文档 ⇒ 红）。
  G. stfs.h 里**同一个 flags 字段内**不许一位两义（同族重号 ⇒ 红；跨族同位是正常的，
     见 `check_dup_bits` 的头注释）。已知的、当前修不了的登记在 `KNOWN_DUP_BITS`，
     只告警；白名单过期（条目已不再是重号）同样判红。
  H. 有边界事实的未宣称位（「部分实现」/「仅测试可用」）必须把边界钉成机械锚点：
     结论必须是「不能用」（不许永远挂着「未验证」）；边界锚点（文件 :: 字面量）
     必须存在（删掉 ⇒ 红）；「仅测试可用」额外扫产品包 *.c/*.h，出现该包公开符号
     即红（测试树 / 接线台不算产品路径）；「部分实现」不得宣称（位=1 与边界互斥）。

用法
----
    python verify/capability_bits.py               # 正式判定（门禁用）
    python verify/capability_bits.py --self-test   # 判据自检（负对照：改坏必须红）
    python verify/capability_bits.py --md          # 只打印 markdown 表（贴文档用）
"""
from __future__ import annotations

import argparse
import copy
import re
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
STFS_H = REPO / "fs-api-design" / "stfs.h"
META_H = REPO / "40-元数据引擎" / "meta.h"
STORAGE_SMART_C = REPO / "30-存储抽象层" / "storage_smart.c"
LEDGER_C = REPO / "40-元数据引擎" / "ledger.c"
DOC = REPO / "verify" / "capability-bits.md"

for _stream in (sys.stdout, sys.stderr):
    try:
        _stream.reconfigure(encoding="utf-8", errors="replace")
    except Exception:
        pass

VERDICTS = ("能用", "不能用", "未验证")

_BIT_RE = re.compile(r"^\s*#define\s+(STFS_CAP_[A-Z0-9_]+)\s+"
                     r"\(UINT64_C\(1\)\s*<<\s*(\d+)\)", re.M)
_NAME_RE = re.compile(r"STFS_CAP_[A-Z0-9_]+")
_CLEAR_RE = re.compile(r"caps\s*&=\s*~\s*(STFS_CAP_[A-Z0-9_]+)")
#: 文档表行：| bit | 能力位 | 改前 | 现 | 结论 | 证据 | 说明 |
_DOC_ROW_RE = re.compile(r"^\|\s*(\d+)\s*\|\s*(STFS_CAP_[A-Z0-9_]+)\s*\|"
                         r"\s*(\d)\s*\|\s*(\d)\s*\|", re.M)

#: 证据锚点：文件（仓内相对路径）+ 必须在文件里出现的字面量。
#: 用"断言的消息文本"当字面量最硬：删掉那条 CHECK ⇒ 锚点消失 ⇒ 红。
#: 用测试函数名也可以（删掉整条用例同样红），但要避免容易撞车的短词。
ROWS = [
   dict(bit=0, name="STFS_CAP_SNAPSHOTS", was=1, claimed=1, verdict="能用",
         ev_file="40-元数据引擎/test/test_main.c", ev_token="test_ac40_8_snapshot_no_data_copy",
         public_face="",
         note="快照建/删/列全装配（snapshot_create/destroy/list）"),
   dict(bit=1, name="STFS_CAP_SUBVOLUMES", was=1, claimed=1, verdict="能用",
         ev_file="40-元数据引擎/test/test_main.c", ev_token="test_b4_snapshot_subvol_readback",
         public_face="",
         note="子卷建/删/列全装配（subvol_create/destroy/list）"),
    dict(bit=2, name="STFS_CAP_COMPRESSION", was=0, claimed=0, verdict="不能用",
         ev_file="", ev_token="", public_face="", note="零引擎：只在属性位/注释里出现"),
    dict(bit=3, name="STFS_CAP_ENCRYPTION", was=0, claimed=0, verdict="不能用",
         ev_file="", ev_token="", public_face="", note="零引擎（同上）"),
    dict(bit=4, name="STFS_CAP_DEDUP", was=0, claimed=0, verdict="不能用",
         ev_file="", ev_token="", public_face="", note="只有属性位定义，无去重引擎"),
    dict(bit=5, name="STFS_CAP_RAID", was=0, claimed=0, verdict="不能用",
         ev_file="", ev_token="", public_face="", note="明确不做（FEATURES.md：交给存储栈下层）"),
    dict(bit=6, name="STFS_CAP_NAND_CACHE", was=0, claimed=0, verdict="不能用",
         ev_file="", ev_token="", public_face="", note="二期冻结；ledger.c 显式清除"),
    dict(bit=7, name="STFS_CAP_RAID_PARITY", was=0, claimed=0, verdict="不能用",
         ev_file="", ev_token="", public_face="", note="同 RAID：零实现"),
    dict(bit=8, name="STFS_CAP_BOOT", was=0, claimed=0, verdict="不能用",
         ev_file="", ev_token="", public_face="", note="B0 引导驱动未实现；ledger.c 显式清除"),
   dict(bit=9, name="STFS_CAP_SAFEPATH", was=1, claimed=1, verdict="能用",
         ev_file="20-兼容层与安全路径/test/test_main.c", ev_token="stfs_sp_get_safepath_v1(&v) == STFS_OK",
         public_face="", note="safepath 子表 7 成员全装配（包 20）"),
    dict(bit=10, name="STFS_CAP_SSD_SEMANTIC_PLACEMENT", was=0, claimed=0, verdict="不能用",
         ev_file="", ev_token="", public_face="",
         note="place_hint 是如实 -4 的桩（桩不是面：它明确拒绝）"),
   dict(bit=11, name="STFS_CAP_DEVICE_HEALTH_MONITOR", was=1, claimed=1, verdict="能用",
         ev_file="40-元数据引擎/test/test_main.c", ev_token="stfs_meta_device_health(vol, &dh) == STFS_OK",
         public_face="", note="device_health 已装配；**读数是否设备真值未验**（装配通了≠设备数据真）"),
   dict(bit=12, name="STFS_CAP_BAD_SECTOR_BITMAP", was=1, claimed=1, verdict="能用",
         ev_file="30-存储抽象层/test/test_main.c", ev_token="r.bad_sector_reported >= 1u",
         public_face="", note="位图本体在 30；bad_sector_report 已装配"),
    dict(bit=13, name="STFS_CAP_CROSSFILE_REGION", was=0, claimed=0, verdict="不能用",
         ev_file="60-跨文件区/test/test_window.c", ev_token="AC-60.12 PASS",
         public_face="",
         boundary_kind="test_only",
         test_only_pkg="60-跨文件区",
         test_only_tokens=("stfs_xf_", "stfs_crossfile.h"),
         why="**仅测试可用**（撤位，判据 H 机械钉住）：60 的引擎有 AC 测试锚点（test_window.c："
             "AC-60.12 PASS），但**产品路径零调用** ⇒ 产品上不可达，位=0 不宣称。判据 H 扫产品包"
             " *.c/*.h：出现 60 公开符号（stfs_xf_ / stfs_crossfile.h）即红——谁把 60 接进产品路径，"
             "要么补位 + 能红的产品路径用例，要么撤回接线；测试树与接线台（tools/vm/uefi_wiring.c）不算",
         note="要宣称它，先有一条产品路径的调用者，再补一条能红的端到端用例"),
    dict(bit=14, name="STFS_CAP_PROGRAM_FOLDERS", was=0, claimed=1, verdict="能用",
         ev_file="40-元数据引擎/test/test_main.c", ev_token="cap14：", public_face="",
         note="**标记面**：置/清目录项 PROG 标志 + 属性槽，dir_enum 读回；"
              "90 的自动检测/程序区放置**未接线**，不在本位承诺内（VOLATTR 探测面仍恒 0，见文末缺口）"),
    dict(bit=15, name="STFS_CAP_DEFERRED_EVENT_LOG", was=1, claimed=1, verdict="能用",
         ev_file="40-元数据引擎/test/test_main.c", ev_token="test_event_faces", public_face="",
         note="event_drain/event_ack 已装配"),
   dict(bit=16, name="STFS_CAP_SNAPSHOT_CLONE", was=1, claimed=0, verdict="不能用",
         ev_file="", ev_token="", public_face="",
         note="F1.1a 撤位：COW 克隆如实拒绝（本版无引用计数 = 客观不允许，STFS_ERR_NOT_SUPPORTED）；"
              "FULL 克隆可用但只覆盖一半语义 ⇒ 不宣称，F1.1b 引用计数落地后恢复"),
    dict(bit=17, name="STFS_CAP_SENDRECV", was=0, claimed=0, verdict="不能用",
         ev_file="", ev_token="", public_face="", note="4 个 send/recv 成员是如实 -4 的桩"),
    dict(bit=18, name="STFS_CAP_QUOTA", was=0, claimed=0, verdict="不能用",
         ev_file="", ev_token="", public_face="", note="quota_get/set 是如实 -4 的桩"),
    dict(bit=19, name="STFS_CAP_CIFS_SEMANTICS", was=0, claimed=0, verdict="不能用",
         ev_file="", ev_token="", public_face="", note="A0 全包零实现"),
    dict(bit=20, name="STFS_CAP_POSIX_SEMANTICS", was=0, claimed=0, verdict="不能用",
         ev_file="", ev_token="", public_face="", note="零实现"),
    dict(bit=21, name="STFS_CAP_CASE_INSENSITIVE", was=0, claimed=0, verdict="不能用",
         ev_file="40-元数据引擎/test/test_main.c", ev_token="cap22：位 21 不得置上",
         public_face="", boundary_kind="partial",
         why="**部分实现，不宣称**（判据 H 钉住边界）：名字层确实折叠（names.c 的 fold_eq + 折叠哈希，"
             "只把 ASCII 'A'..'Z' 折成小写），ASCII 名 abc.txt 能打开 AbC.txt；但非 ASCII 名的两套"
             "大小写会**并存** ⇒ 完整大小写不敏感不成立（位说有而做不到 = 高报，比低报更坏）。现有"
             "断言钉住位 21 不置（cap22：位 21 不得置上）；扩到 Unicode 折叠属 D5（待人类定），"
             "落地并补非 ASCII 用例后才可置位",
         note="要置位，先把折叠扩到 Unicode 再补用例"),
    dict(bit=22, name="STFS_CAP_CASE_PRESERVING", was=0, claimed=1, verdict="能用",
         ev_file="40-元数据引擎/test/test_main.c", ev_token="cap22：", public_face="",
         note="名字按调用方给的**原始字节**存取；用例建 AbC.txt ⇒ 枚举读回逐字节相同"),
   dict(bit=23, name="STFS_CAP_INTEGRITY_CHECKSUMS", was=1, claimed=1, verdict="能用",
         ev_file="30-存储抽象层/test/test_main.c", ev_token="STFS_VERIFY_CRC32C_AND_REPAIR",
         public_face="", note="CRC32C 实现在 20 的 safepath_crc32c.c，30 逐簇校验"),
   dict(bit=24, name="STFS_CAP_DISCARD", was=1, claimed=1, verdict="能用",
         ev_file="30-存储抽象层/test/test_main.c", ev_token="test_s2_discard", public_face="",
         note="四入口已装配；设备不支持时降级为空操作并回报 noop_reason；**设备真值未验**"),
    dict(bit=25, name="STFS_CAP_ADS", was=0, claimed=0, verdict="不能用",
         ev_file="", ev_token="", public_face="", note="stream_enum/remove 是如实 -4 的桩"),
    dict(bit=26, name="STFS_CAP_SPARSE_FILES", was=0, claimed=1, verdict="能用",
         ev_file="40-元数据引擎/test/test_main.c", ev_token="sparse：alloc_bytes = 0（洞不占簇）",
         public_face="",
         note="write(sparse=1) 的全零块不占簇（判零粒度=块/4072 B）：段表记洞段、读回 0、alloc 只算数据簇；"
              "2026-12-15 引擎落地；task-166 接线产品消费者：tools stfs_use --sparse（宿主实跑：全零 put alloc=0、读回全 0）、"
              "linux-driver write_iter opts.sparse=1、Windows FSCTL_SET_SPARSE/FILE_ATTRIBUTE_SPARSE_FILE→wo.sparse"
              "（两驱动静态接线；未 VM 实跑）"),
]

# ---------------------------------------------------------------------------
# 判据 G：位域族内重号（一位两义）
#
# 为什么加这条：27 个能力位有判据 A–F 逐位盯着，**挂载标志却没人看** ——
# `STFS_MOUNT_INIT_TABLES` 与 `STFS_MOUNT_CASE_INSENSITIVE` 从 v1.22.0 起同为
# `1<<6`，A–F 六条判据全绿（它们只认 `STFS_CAP_*`）。这不是「两族不共存所以无害」：
# 两个宏在**同一个** `stfs_volume_open_options_t.flags` 字段里，同一位两义 ⇒
# 调用方按文档给 CASE_INSENSITIVE，05 会当成「建表」（空卷可写挂载**意外写盘**；
# 只读挂载被 INVALID_ARG 拒）。今天休眠只因该宏还零使用点。
#
# 为什么**只查同族**：跨族同位是**正常**的 —— CAP / VOLATTR / FEATURE / MOUNT 是
# **四个不同的** 64 位字段，bit6 在四族里同时被占完全合法（实测如此）。把它们判红
# 只会得到一片假警报，然后有人把整条判据关掉。跨族同位只作 INFO 打印，供人眼过一遍。
# ---------------------------------------------------------------------------

#: `#define STFS_<族>_<名> <值>`，一行一条。
_FLAG_DEFINE_RE = re.compile(r"^\s*#define\s+(STFS_[A-Z0-9_]+)\s+(.+?)\s*$", re.M)
#: 枚举风格的族（ACCESS / SHARE / FILE_FLAG 按 stfs.h 第 8 节是枚举风格）。
_FLAG_ENUM_RE = re.compile(r"typedef\s+enum\s+\w+\s*\{(.*?)\}\s*\w+\s*;", re.S)
_FLAG_ENUM_ITEM_RE = re.compile(r"^\s*(STFS_[A-Z0-9_]+)\s*=\s*(.+?)\s*,?\s*$", re.M)

#: 同族重号白名单。**只许两种性质**：
#:   by-design —— 同一 bit 两义是**有意**的（stfs.h 注释写明了）；条目消失 ⇒ 红（提醒清掉）。
#:   defect    —— 已知缺陷、当前**不能**修（源在冻结子模块里）；只告警不判红，但**新**重号一律红。
#: 纪律：defect 必须带工单号 + 影响面 + 为什么今天修不了，否则下一个人没法判断还能不能忍。
KNOWN_DUP_BITS = [
    dict(family="MOUNT", bit=6,
         names=("STFS_MOUNT_CASE_INSENSITIVE", "STFS_MOUNT_INIT_TABLES"),
         status="defect", ticket="task-105",
         why="stfs.h 在冻结子模块 fs-api-design（COORDINATION.md §4：fs-api-design/** 不可改）"
             "⇒ 本仓不能抬位。两宏同族、同进 stfs_volume_open_options_t.flags ⇒ 按文档给"
             "CASE_INSENSITIVE 会被 05 当成建表位（空卷可写挂载**意外建表写盘**；只读挂载被"
             "INVALID_ARG 拒）。今天休眠：该宏全仓零使用点。修法需 API 仓出 MINOR 把该位抬到 1<<8"),
    dict(family="FILE_FLAG", bit=0,
         names=("STFS_FILE_FLAG_CREATE", "STFS_FILE_FLAG_DIRECTORY"),
         status="by-design", ticket="",
         why="stfs.h 注释明写「与 CREATE 同义（CreateDirectory）」——同一 bit，类型由调用面区分"),
]

class CapError(RuntimeError):
    """源码申报点读不出来（格式变了/文件没了）—— 这是**判红**，不是崩溃。"""


def _read(path: Path) -> str:
    try:
        return path.read_text(encoding="utf-8", errors="replace")
    except OSError as e:
        raise CapError("%s 读不了：%s" % (path, e)) from e


def parse_bits() -> dict[int, str]:
    """从 stfs.h 现算 27 个位：位号 -> 名字。"""
    bits: dict[int, str] = {}
    for name, num in _BIT_RE.findall(_read(STFS_H)):
        b = int(num)
        if b in bits:
            raise CapError("stfs.h 里 bit %d 定义了两次：%s / %s" % (b, bits[b], name))
        bits[b] = name
    if not bits:
        raise CapError("stfs.h 里一个 STFS_CAP_* 都没解析出来（正则与头文件格式对不上了？）")
    return bits


def _single_bit(value: str):
    """把一个定义值解析成**单个** bit 号；不是「一位」就返回 None。

    认三种写法（stfs.h 里实际只有这三种）：
        (UINT64_C(1) << N) / 1 << N / 1u << N   —— 移位风格
        0x…（且必须是 2 的幂）                   —— 十六进制风格
    不认：多位掩码（`(1<<0)|(1<<1)`）、魔数（`0x3142…`）、普通整数（`= 0`、`0x7F`）——
    它们不是「一位一个含义」的位域，混进来只会制造假重号。
    """
    v = value.strip().rstrip(";").strip()
    for pat in (r"^\(?\s*\(?UINT64_C\(1\)\)?\s*<<\s*(\d+)\s*\)?$",
                r"^\(?\s*\(?1[uUlL]{0,3}\)?\s*<<\s*(\d+)\s*\)?$"):
        m = re.match(pat, v)
        if m:
            return int(m.group(1))
    m = re.match(r"^0x([0-9A-Fa-f]+)[uUlL]*$", v)
    if m:
        n = int(m.group(1), 16)
        if n > 0 and (n & (n - 1)) == 0:
            return n.bit_length() - 1
    return None


def _common_prefix(names: list) -> str:
    if not names:
        return ""
    out = names[0]
    for n in names[1:]:
        i = 0
        while i < len(out) and i < len(n) and out[i] == n[i]:
            i += 1
        out = out[:i]
    return out


def parse_flag_families(text: str) -> dict:
    """从 stfs.h 现算「位域族 → [(宏名, bit), …]」。

    族的判定（两条约定，都从源码里**读**出来，不手抄名单）：
      `#define` 风格：宏名第一个 token 就是族 —— `STFS_<族>_<名>`；
      枚举风格    ：枚举体内所有成员名的**公共前缀**去掉 `STFS_`（如 FILE_FLAG）。
    """
    fams: dict = {}

    def add(fam: str, name: str, bit: int) -> None:
        if fam:
            fams.setdefault(fam, []).append((name, bit))

    for m in _FLAG_DEFINE_RE.finditer(text):
        name, value = m.group(1), m.group(2)
        bit = _single_bit(value)
        if bit is not None:
            add(name.split("_")[1], name, bit)
    for m in _FLAG_ENUM_RE.finditer(text):
        items = []
        for im in _FLAG_ENUM_ITEM_RE.finditer(m.group(1)):
            bit = _single_bit(im.group(2))
            if bit is not None:
                items.append((im.group(1), bit))
        if len(items) < 2:
            continue        # 单成员 / 非位域枚举：没有「同族」可谈
        fam = _common_prefix([n for n, _ in items]).rstrip("_")
        if fam.startswith("STFS_"):
            fam = fam[len("STFS_"):]
        for name, bit in items:
            add(fam, name, bit)
    return fams


def cross_family_bits(families: dict) -> dict:
    """bit → 用到它的族列表（**仅供人眼过一遍**，不是判据：跨族同位是正常的）。"""
    seen: dict = {}
    for fam, items in families.items():
        for _name, bit in items:
            seen.setdefault(bit, set()).add(fam)
    return {b: sorted(f) for b, f in seen.items() if len(f) > 1}


def _fmt_bit_ranges(bits: list) -> str:
    """把 bit 列表压成区间（0 1 2 5 → `0–2 5`）：跨族同位的 INFO 行别占满屏。"""
    out, i = [], 0
    while i < len(bits):
        j = i
        while j + 1 < len(bits) and bits[j + 1] == bits[j] + 1:
            j += 1
        out.append(str(bits[i]) if i == j else "%d–%d" % (bits[i], bits[j]))
        i = j + 1
    return " ".join(out)


def check_dup_bits(families: dict, known=None) -> tuple:
    """判据 G：**同一 flags 字段内**一位两义 ⇒ 红。返回 (problems, warnings)。

    「同一字段」= 同一族（族判定见 `parse_flag_families`）。跨族同位不判红：
    CAP / VOLATTR / FEATURE / MOUNT 是**不同的** 64 位字段，bit6 在四族里同时被占
    完全合法 —— 判它只会得到假警报，然后整条判据被关掉。
    """
    known = KNOWN_DUP_BITS if known is None else known
    problems, warnings = [], []
    hits = set()
    for fam in sorted(families):
        by_bit: dict = {}
        for name, bit in families[fam]:
            by_bit.setdefault(bit, []).append(name)
        for bit in sorted(by_bit):
            names = sorted(by_bit[bit])
            if len(names) < 2:
                continue
            hits.add((fam, bit, tuple(names)))
            hit = None
            for k in known:
                if (k["family"] == fam and k["bit"] == bit
                        and sorted(k["names"]) == names):
                    hit = k
                    break
            if hit is None:
                problems.append("G: 同族重号 %s bit%d：%s —— 同一个 flags 字段里一位两义，"
                                "调用方给其中任一个，另一位也会跟着动作"
                                % (fam, bit, " / ".join(names)))
            elif hit["status"] == "defect":
                warnings.append("已知缺陷 %s bit%d（%s）：%s —— %s"
                                % (fam, bit, hit.get("ticket") or "无工单",
                                   " / ".join(names), hit["why"]))
            # by-design：安静；它是否还成立由下面的「白名单过期」核
    for k in known:
        key = (k["family"], k["bit"], tuple(sorted(k["names"])))
        if key not in hits:
            problems.append("G: 白名单过期：%s bit%d 的 %s 已不再是重号（或族/名字变了）"
                            " ⇒ 删掉这条或改正它，别让白名单变成装饰"
                            % (k["family"], k["bit"], " / ".join(k["names"])))
    return problems, warnings


def _define_block(text: str, macro: str) -> str:
    """取一个（可能跨行续行的）#define 块。"""
    i = text.find("#define " + macro)
    if i < 0:
        raise CapError("找不到 #define " + macro)
    out = []
    j = i
    while j < len(text):
        k = text.find("\n", j)
        if k < 0:
            k = len(text)
        line = text[j:k]
        out.append(line)
        if not line.rstrip().endswith("\\"):
            break
        j = k + 1
    return "\n".join(out)


def declared_names() -> tuple[set, str]:
    """源码现算的"已宣称"名字集合 + 出处摘要（供表下方打印）。"""
    base = set(_NAME_RE.findall(
        _define_block(_read(META_H), "STFS_META_IMPL_CAPS_BASE"))) - {"STFS_META_IMPL_CAPS_BASE"}
    st_text = _read(STORAGE_SMART_C)
    m = re.search(r"\*out_caps\s*=\s*([^;]*);", st_text, re.S)
    if m is None:
        raise CapError("30/storage_smart.c 里找不到 *out_caps = ...; 赋值")
    store = set(_NAME_RE.findall(m.group(1)))
    cleared = set(_CLEAR_RE.findall(_read(LEDGER_C)))
    live = (base | store) - cleared
    where = ("40/meta.h %d 位 ∪ 30/storage_smart.c %d 位 − 40/ledger.c 显式清除 %d 位"
             % (len(base), len(store), len(cleared)))
    return live, where


def anchor_exists(rel: str, token: str) -> bool:
    """证据锚点：仓内相对路径 + 必须出现的字面量。"""
    if not rel or not token:
        return False
    p = REPO / rel
    if not p.is_file():
        return False
    return token in _read(p)


#: 「产品路径」= 这些包与驱动的非 test 源文件（判据 H：「仅测试可用」的扫描面）。
#: 不含 60 自身、测试树、tools/vm 的接线台。
PRODUCT_ROOTS = (
    "05-API装配层", "20-兼容层与安全路径", "30-存储抽象层", "40-元数据引擎",
    "50-日志体系与恢复", "60-跨文件区", "70-文件块与分配", "80-翻译层与热缓存",
    "90-程序文件夹优化", "A0-Windows集成层", "B0-EFI只读驱动", "D0-卷与分区管理",
    "windows-driver", "linux-driver",
)
_SCAN_SKIP_PARTS = {"test", "tests", "build", "zig-cache", "_tmp", "_zg"}


def product_consumers(pkg_dir: str, tokens: tuple) -> list:
    """扫产品包非 test 的 *.c/*.h，找该包公开符号（判据 H：仅测试可用）。"""
    hits = []
    for root in PRODUCT_ROOTS:
        base = REPO / root
        if not base.is_dir():
            continue
        for ext in ("*.c", "*.h"):
            for p in base.rglob(ext):
                rel = p.relative_to(REPO)
                if set(rel.parts) & _SCAN_SKIP_PARTS:
                    continue
                if rel.parts and rel.parts[0] == pkg_dir:
                    continue
                text = _read(p)
                for tok in tokens:
                    if tok in text:
                        hits.append("%s :: %s" % (rel.as_posix(), tok))
    return hits


def check_test_only(rows: list, consumers_fn=None) -> list:
    """H：「仅测试可用」的位必须真的产品路径零消费（有消费者 ⇒ 红）。"""
    consumers_fn = product_consumers if consumers_fn is None else consumers_fn
    problems: list = []
    for r in rows:
        if r.get("boundary_kind") != "test_only":
            continue
        pkg = r.get("test_only_pkg") or ""
        tokens = tuple(r.get("test_only_tokens") or ())
        tag = "bit%d %s" % (r["bit"], r["name"])
        if not pkg or not tokens:
            problems.append("H: %s 标了仅测试可用却没给包目录/公开符号 ⇒ 扫不了" % tag)
            continue
        hits = consumers_fn(pkg, tokens)
        if hits:
            problems.append("H: %s 声称仅测试可用，但产品路径出现该包公开符号（%s）"
                            " ⇒ 要么补位+能红的产品路径用例，要么撤回接线"
                            % (tag, "; ".join(hits[:5]) + (" …" if len(hits) > 5 else "")))
    return problems


def judge(rows: list, bits: dict, live: set, anchor) -> list:
    """核心判定（纯函数：自检直接喂合成数据）。返回问题列表，空 = 绿。"""
    problems: list = []

    # A. 位表覆盖：stfs.h 的位 == 表里的行
    if len(rows) != len(bits):
        problems.append("A: 表里 %d 行 != stfs.h 的 %d 个位" % (len(rows), len(bits)))
    by_bit: dict = {}
    for r in rows:
        if r["bit"] in by_bit:
            problems.append("A: bit %d 在表里出现两次" % r["bit"])
        by_bit[r["bit"]] = r
    for b in sorted(bits):
        if b not in by_bit:
            problems.append("A: bit %d（%s）在 stfs.h 里有、表里没有" % (b, bits[b]))
        elif by_bit[b]["name"] != bits[b]:
            problems.append("A: bit %d 名字不符：表=%s stfs.h=%s"
                            % (b, by_bit[b]["name"], bits[b]))
    for b in sorted(by_bit):
        if b not in bits:
            problems.append("A: bit %d（%s）在表里有、stfs.h 里没有" % (b, by_bit[b]["name"]))

    for b in sorted(by_bit):
        r = by_bit[b]
        tag = "bit%d %s" % (b, r["name"])
        # B. 宣称 == 源码现算
        claim = 1 if r["name"] in live else 0
        if r["claimed"] != claim:
            problems.append("B: %s 表里宣称=%d，但源码掩码现算=%d（%s）"
                            % (tag, r["claimed"], claim,
                               "位值要改就同步改表和证据" if claim else "源码里没置这位"))
        # E. 结论合法
        if r["verdict"] not in VERDICTS:
            problems.append("E: %s 结论 %r 不在 %s 里" % (tag, r["verdict"], "/".join(VERDICTS)))
        if claim == 1:
            # C. 位说有 ⇒ 结论「能用」+ 证据锚点真的在
            if r["verdict"] != "能用":
                problems.append("C: %s 位说有但结论是「%s」⇒ 位与实测不一致"
                                % (tag, r["verdict"]))
            if not anchor(r.get("ev_file", ""), r.get("ev_token", "")):
                problems.append("C: %s 位说有，但证据锚点不存在（%s :: %s）"
                                % (tag, r.get("ev_file") or "(空)", r.get("ev_token") or "(空)"))
        else:
            # D. 位说没有 ⇒ 结论不得「能用」+ 不许留对外面
            if r["verdict"] == "能用":
                problems.append("D: %s 位说没有、结论却说能用 ⇒ 低报" % tag)
            if r.get("public_face"):
                problems.append("D: %s 位=0 却仍有对外面 %s ⇒ 调用者会走错分支（易用性缺陷）"
                                % (tag, r["public_face"]))
        # E. 未验证必须给原因
        if r["verdict"] == "未验证" and not (r.get("why") or "").strip():
            problems.append("E: %s 标了未验证却没写原因（未验证不许当未定用）" % tag)
        # H. 有边界事实的未宣称位（partial / test_only）必须写死成机械锚点
        kind = r.get("boundary_kind")
        if kind:
            if r["claimed"] != 0:
                problems.append("H: %s 标了边界事实（%s）却宣称=1 ⇒ 边界不成立时不能宣称"
                                % (tag, kind))
            if r["verdict"] != "不能用":
                problems.append("H: %s 有边界事实（%s）但结论是「%s」⇒ 必须是「不能用」"
                                "（不许挂着「未验证」）" % (tag, kind, r["verdict"]))
            if not anchor(r.get("ev_file", ""), r.get("ev_token", "")):
                problems.append("H: %s 边界锚点不存在（%s :: %s）⇒ 边界声明没有可机械复核的依据"
                                % (tag, r.get("ev_file") or "(空)", r.get("ev_token") or "(空)"))
    return problems


def check_doc(rows: list, text: str) -> list:
    """F：文档表与代码表逐行一致（改位/改结论却不改文档 ⇒ 红）。"""
    problems: list = []
    seen: dict = {}
    for m in _DOC_ROW_RE.finditer(text):
        b, name, was, now = int(m.group(1)), m.group(2), int(m.group(3)), int(m.group(4))
        if b in seen:
            problems.append("F: 文档表 bit %d 出现两次" % b)
        seen[b] = (name, was, now)
    for r in rows:
        got = seen.get(r["bit"])
        if got is None:
            problems.append("F: 文档表缺 bit %d（%s）—— 同 %s"
                            % (r["bit"], r["name"], DOC.name))
            continue
        name, was, now = got
        if name != r["name"]:
            problems.append("F: bit %d 名字不符：文档=%s 代码表=%s" % (r["bit"], name, r["name"]))
        if (was, now) != (r["was"], r["claimed"]):
            problems.append("F: bit %d 改前/现 不符：文档=%d→%d 代码表=%d→%d"
                            % (r["bit"], was, now, r["was"], r["claimed"]))
    for b in sorted(seen):
        if all(b != r["bit"] for r in rows):
            problems.append("F: 文档表多出 bit %d（%s）" % (b, seen[b][0]))
    return problems


def _row(rows: list, bit: int) -> dict:
    """按位号取行（自检**不写死下标**：表结构一变就漂，2026-12-15 已漂过一次）。"""
    for r in rows:
        if r["bit"] == bit:
            return r
    raise KeyError("ROWS 里没有 bit %d" % bit)


def print_table(rows: list) -> None:
    """打印 27 位对照表（人读；--md 就是这份的纯表形态）。"""
    print("| bit | 能力位 | 改前 | 现 | 结论 | 证据（能红） | 说明 |")
    print("|---|---|---|---|---|---|---|")
    for r in rows:
        ev = (("%s :: %s" % (r["ev_file"], r["ev_token"])) if r.get("ev_token") else "—")
        note = r.get("why") or r.get("note") or "—"
        print("| %d | %s | %d | %d | %s | %s | %s |"
              % (r["bit"], r["name"], r["was"], r["claimed"], r["verdict"], ev, note))


def run_self_test() -> int:
    """判据自检：负对照（每个都**必须**被抓到）＋ 正对照。"""
    bits = {r["bit"]: r["name"] for r in ROWS}
    live = {r["name"] for r in ROWS if r["claimed"] == 1}
    # 自检用的假锚点：非空即"存在"，但标了 NOPE 的必须判不存在
    # （负对照③要证明"证据被删 ⇒ 红"，所以这里不能恒真）。
    ok_anchor = lambda f, t: bool(f and t) and not t.startswith("NOPE")  # noqa: E731
    fails = 0

    def case(label, rows, expect):
        nonlocal fails
        got = judge(rows, bits, live, ok_anchor)
        hit = any(expect in p for p in got)
        print("  %s  %s%s" % ("PASS" if hit else "FAIL", label,
                              "" if hit else "（没抓到：%s）" % (got or "无问题")))
        if not hit:
            fails += 1

    base = judge(ROWS, bits, live, ok_anchor)
    print("  %s  正对照：真实表零问题" % ("PASS" if not base else "FAIL"))
    if base:
        fails += 1
        for p in base:
            print("        %s" % p)

    rows = copy.deepcopy(ROWS)
    rows[22]["claimed"] = 0
    case("负对照①：位从 1 改成 0（源码掩码不符）⇒ 红", rows, "B: bit22")

    rows = copy.deepcopy(ROWS)
    rows[13]["public_face"] = "stfs_xf_region_alloc"
    case("负对照②：位=0 却留着对外面 ⇒ 红（易用性缺陷）", rows, "仍有对外面")

    rows = copy.deepcopy(ROWS)
    rows[22]["ev_token"] = "NOPE-这条断言不存在"
    case("负对照③：位说有但证据锚点被删 ⇒ 红", rows, "证据锚点不存在")

    rows = copy.deepcopy(ROWS)
    _row(rows, 2)["verdict"] = "能用"      # bit2：位=0（零实现）
    case("负对照④：位=0 却说能用（低报）⇒ 红", rows, "低报")

    rows = copy.deepcopy(ROWS)
    rows[0]["verdict"] = "未验证"
    case("负对照⑤：位说有却标未验证 ⇒ 红", rows, "位与实测不一致")

    rows = copy.deepcopy(ROWS)
    _row(rows, 2)["verdict"] = "未验证"   # bit2 仍位=0；E 要的是原因
    _row(rows, 2)["why"] = ""
    case("负对照⑥：未验证没写原因 ⇒ 红", rows, "没写原因")

    # ---- 判据 H 自检：边界事实（仅测试可用 / 部分实现）有没有牙 ----
    rows = copy.deepcopy(ROWS)
    _row(rows, 13)["ev_token"] = "NOPE-边界锚点不存在"
    case("负对照⑪：仅测试可用的边界锚点被删 ⇒ 红", rows, "边界锚点不存在")

    rows = copy.deepcopy(ROWS)
    _row(rows, 13)["verdict"] = "未验证"
    case("负对照⑫：有边界事实却挂未验证 ⇒ 红（必须写成不能用）", rows, "必须是「不能用」")

    rows = copy.deepcopy(ROWS)
    _row(rows, 21)["claimed"] = 1
    case("负对照⑬：部分实现（bit21）却宣称=1 ⇒ 红", rows, "边界不成立时不能宣称")

    h_bad = check_test_only(ROWS, lambda pkg, toks: ["30-存储抽象层/storage_smart.c :: stfs_xf_table_init"])
    hit = any("仅测试可用" in p for p in h_bad)
    print("  %s  负对照⑭：「仅测试可用」的位在产品路径出现调用者 ⇒ 红" % ("PASS" if hit else "FAIL"))
    if not hit:
        fails += 1

    h_ok = check_test_only(ROWS)
    print("  %s  正对照：真实产品包对 60 公开符号零消费（仅测试可用成立）" % ("PASS" if not h_ok else "FAIL"))
    if h_ok:
        fails += 1
        for p in h_ok:
            print("        %s" % p)

    doc_ok = ["| %d | %s | %d | %d | x | y | z |" % (r["bit"], r["name"], r["was"], r["claimed"])
              for r in ROWS]
    problems = check_doc(ROWS, "\n".join(doc_ok))
    print("  %s  正对照：文档表自洽" % ("PASS" if not problems else "FAIL"))
    if problems:
        fails += 1
        for p in problems[:3]:
            print("        %s" % p)

    doc_bad = list(doc_ok)
    doc_bad[22] = "| 22 | STFS_CAP_CASE_PRESERVING | 0 | 0 | x | y | z |"
    problems = check_doc(ROWS, "\n".join(doc_bad))
    hit = any("改前/现 不符" in p for p in problems)
    print("  %s  负对照⑦：文档位值与代码表不符 ⇒ 红" % ("PASS" if hit else "FAIL"))
    if not hit:
        fails += 1

    # ---- 判据 G 自检：这条闸门有没有牙 ----
    real = parse_flag_families(_read(STFS_H))
    gp, _gw = check_dup_bits(real)
    print("  %s  正对照：真实 stfs.h 的同族重号全在白名单里" % ("PASS" if not gp else "FAIL"))
    if gp:
        fails += 1
        for p in gp:
            print("        %s" % p)

    gp, _gw = check_dup_bits({"MOUNT": [("STFS_MOUNT_AAA", 3), ("STFS_MOUNT_BBB", 3)]},
                              known=[])
    hit = any("同族重号 MOUNT bit3" in p for p in gp)
    print("  %s  负对照⑧：新造一处同族重号 ⇒ 红" % ("PASS" if hit else "FAIL"))
    if not hit:
        fails += 1

    # ⑨ 关键一条：把已知缺陷从白名单里摘掉 ⇒ **必须**抓到它（证明它没被忽略，只是登记了）
    gp, _gw = check_dup_bits(real,
                              known=[k for k in KNOWN_DUP_BITS if k["family"] != "MOUNT"])
    hit = any("同族重号 MOUNT bit6" in p for p in gp)
    print("  %s  负对照⑨：摘掉 MOUNT bit6 的白名单 ⇒ 红（这处真被抓到）" % ("PASS" if hit else "FAIL"))
    if not hit:
        fails += 1

    stale = [dict(k) for k in KNOWN_DUP_BITS]
    stale[1]["names"] = ("STFS_FILE_FLAG_CREATE", "STFS_FILE_FLAG_不存在")
    gp, _gw = check_dup_bits(real, known=stale)
    hit = any("白名单过期" in p for p in gp)
    print("  %s  负对照⑩：白名单条目与现实不符 ⇒ 红（过期条目不许留着）" % ("PASS" if hit else "FAIL"))
    if not hit:
        fails += 1

    print("自检：%d 项失败" % fails)
    return 1 if fails else 0


def main() -> int:
    ap = argparse.ArgumentParser(description="27 个能力位的宣称↔实测一致性判据")
    ap.add_argument("--self-test", action="store_true", help="判据自检（负对照必须红）")
    ap.add_argument("--md", action="store_true", help="只打印 markdown 表")
    args = ap.parse_args()

    if args.self_test:
        print("=== capability_bits 自检（判据有没有牙）===")
        return run_self_test()

    try:
        bits = parse_bits()
        live, where = declared_names()
    except CapError as e:
        print("  FAIL  capability_bits：源码申报点读不出来 ⇒ %s" % e)
        return 1

    if args.md:
        print_table(ROWS)
        return 0

    print("=== 27 位能力表：宣称 vs 实测 ===")
    print("宣称来源（现算）：%s" % where)
    mask = 0
    for b in sorted(bits):
        if bits[b] in live:
            mask |= (1 << b)
    print("实测 impl_caps = 0x%08X（%d 位：%s）"
          % (mask, bin(mask).count("1"), " ".join(str(b) for b in sorted(bits) if bits[b] in live)))
    print()
    print_table(ROWS)
    print()

    # 判据 G：位域族普查（与 A–F 分开算：它们只认 STFS_CAP_*，看不见挂载标志）
    fams = parse_flag_families(_read(STFS_H))
    dup_problems, dup_warnings = check_dup_bits(fams)
    print("=== 位域族普查（判据 G：同族重号）===")
    print("扫到 %d 族 / %d 个位：%s"
          % (len(fams), sum(len(v) for v in fams.values()),
             " ".join("%s(%d)" % (f, len(fams[f])) for f in sorted(fams))))
    cross = cross_family_bits(fams)
    if cross:
        print("跨族同位（正常，不同字段，只供人眼过）：bit %s"
              % _fmt_bit_ranges(sorted(cross)))
    for w in dup_warnings:
        print("  WARN  %s" % w)
    if not dup_problems:
        print("  OK    同族重号全部登记在案（%d 条：%d 缺陷 / %d 有意）"
              % (len(KNOWN_DUP_BITS),
                 sum(1 for k in KNOWN_DUP_BITS if k["status"] == "defect"),
                 sum(1 for k in KNOWN_DUP_BITS if k["status"] == "by-design")))
    print()

    problems = judge(ROWS, bits, live, anchor_exists)
    problems.extend(dup_problems)
    problems.extend(check_test_only(ROWS))
    if DOC.is_file():
        problems.extend(check_doc(ROWS, _read(DOC)))
    else:
        problems.append("F: %s 不存在（表必须留档）" % DOC.name)

    if problems:
        print("  FAIL  %d 处不一致：" % len(problems))
        for p in problems:
            print("        %s" % p)
        return 1
    print("  OK    27 位逐位一致：位说有⇒有能红的证据；位说没有⇒无对外面；未验证⇒有原因")
    return 0


if __name__ == "__main__":
    sys.exit(main())

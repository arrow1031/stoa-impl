#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
test_mkfs_selfdesc.py — d0_mkfs --whole-disk 分区**卷头（v3）**验收
====================================================================================
归属：tools/（共享工程工具测试，风格同 use_e2e.py）。

★2026-12-16（task-200）：本脚本从 v2「首扇区 VBR + 偏移 1024 精简超级块」迁到 **v3 卷头**
（docs/VOLHEAD-DESIGN-2026-12-09.md §3.1 的 512 B 结构）。判据随之更换（VOLHEAD §5 第 13 条）：
  · 首扇区**不是** BPB / 不是引导扇区：无 x86 跳转、无 55 AA、无 BPB 字段族；
  · 偏移 0 = magic "STFSHEAD"，偏移 1024 = 同一结构的**副本**（self_lba=2）；
  · 两段 CRC32C（head 覆盖 [0x000,0x02C)、tail 覆盖 [0x030,0x1F8)）；
  · reserved0 + reserved[296] + flags 必须全 0（且落在 tail CRC 内）；
  · tail_tag 定值 "STFS"（末两字节 'F','S'，**永不为 55 AA**）；
  · 版本 = 3；>3 或 incompat 位不认 ⇒ 如实拒（不是「盘坏了」）。

用例A（有牙）：镜像分区首扇区先埋仿真 NTFS 引导扇区 → 跑整套格式化 → 断言
  ① 首扇区不再含 NTFS 串；② 偏移 0 == "STFSHEAD"；③ 0x1FE/0x1FF == 'F','S'；
  ④ 偏移 0 不是 x86 跳转；⑤ LBA0 / LBA2 两个卷头**各自**按 v3 判据链独立复算全对
  （本脚本自带 CRC32C 独立复算——测试侧故意独立复算是允许且鼓励的，见 stfs_disk_layout.h R1 注释）。

用例B（脏盘 = 净盘）：两张镜像 —— A 全 0；B 埋 NTFS 引导 + 伪造 GPT 头 + 元数据区随机垃圾
  + 伪造 StFS 魔数 → 同一套格式化 → 断言结构区逐字节一致（白名单见 WHITELIST，仅有意随机项）。

用例C（有牙·v3 判据逐条）：拿用例B 的净盘，逐个字段篡改成"旧形态/怪值"或改一位，断言
  **红只来自该字段对应的那条判据**——凡被 CRC 覆盖的字段先按新值**重算 CRC** 使其自洽
  （否则红了也只说明 CRC 在兜，看不出该判据本身有没有牙）。

用法：python tools/test_mkfs_selfdesc.py   （自包含：开跑前自行调 build_d0_mkfs.py，内容指纹未变则秒过）
退出码：0 = 全绿；1 = 任一断言失败（完整输出不吞）。
"""

from __future__ import annotations

import random
import struct
import subprocess
import sys
from pathlib import Path

for _s in (sys.stdout, sys.stderr):
    try:
        _s.reconfigure(encoding="utf-8", errors="replace")  # type: ignore[attr-defined]
    except Exception:
        pass

HERE = Path(__file__).resolve().parent
EXE = HERE / "build" / ("d0_mkfs.exe" if sys.platform == "win32" else "d0_mkfs")
WORK = HERE / "build" / "selfdesc"

SECT = 512
START_LBA = 2048
PART_SECTORS = 262144           # 128 MiB（>= STFS_LAYOUT_MIN_PARTITION_SECTORS=136832）
DISK_SECTORS = START_LBA + PART_SECTORS
LABEL = "StFS-SELFDESC"
CLUSTER = 4096

# ---- v3 卷头的独立复算常量（照 docs/VOLHEAD-DESIGN-2026-12-09.md §3.1；测试侧允许字面量）----
VH_MAGIC = b"STFSHEAD"
VH_SIZE = 512
VH_VERSION = 3
VH_FEATURE_SET_SIZE = 24
VH_HEAD_CRC_FIRST, VH_HEAD_CRC_END = 0x000, 0x02C
VH_TAIL_CRC_FIRST, VH_TAIL_CRC_END = 0x030, 0x1F8
OFF_STRUCT_SIZE = 0x008
OFF_VERSION = 0x00C
OFF_FEATURE_SET_SIZE = 0x010
OFF_COMPAT = 0x014
OFF_INCOMPAT = 0x024
OFF_HEAD_CRC = 0x02C
OFF_SELF_LBA = 0x030
OFF_BPS = 0x034
OFF_CLUSTER = 0x038
OFF_TOTAL = 0x03C
OFF_FLAGS = 0x0BC
OFF_RESERVED0 = 0x0CC
OFF_RESERVED = 0x0D0
RESERVED_BYTES = 296
OFF_TAIL_CRC = 0x1F8
OFF_TAIL_TAG = 0x1FC
VH_TAIL_TAG = 0x53465453      # 小端 'S','T','F','S'
INCOMPAT_CHUNK_COMPRESSION = 0x1

PRIMARY_LBA = 0
COPY_LBA = 2
SUPER_OFF = 1024               # 副本所在字节偏移（= LBA 2）

LBA = dict(primary_ledger=65536, boot_table=66048,
           secondary_ledger=131072, boot_table_backup=131584)

PASS = 0
FAIL = 0


def ok(msg):
    global PASS
    PASS += 1
    print("  [PASS] " + msg)


def bad(msg):
    global FAIL
    FAIL += 1
    print("  [FAIL] " + msg)


# ---- CRC32C（Castagnoli，反射，poly 0x82F63B78）独立复算：仅测试用 ----
_CRC_TAB = []
for _i in range(256):
    _c = _i
    for _ in range(8):
        _c = (_c >> 1) ^ (0x82F63B78 if (_c & 1) else 0)
    _CRC_TAB.append(_c)


def crc32c(data):
    c = 0xFFFFFFFF
    for b in data:
        c = _CRC_TAB[(c ^ b) & 0xFF] ^ (c >> 8)
    return c ^ 0xFFFFFFFF


def rd32(b, off):
    return struct.unpack_from("<I", b, off)[0]


def rd64(b, off):
    return struct.unpack_from("<Q", b, off)[0]


def zero_image(p):
    with open(p, "wb") as f:
        z = bytes(1 << 20)
        for _ in range(DISK_SECTORS * SECT // (1 << 20)):
            f.write(z)


def run_mkfs(img):
    cmd = [str(EXE), "--whole-disk", "--image", str(img),
           "--label", LABEL, "--cluster", str(CLUSTER), "--verify"]
    r = subprocess.run(cmd, capture_output=True)
    out = r.stdout.decode("utf-8", "replace")
    err = r.stderr.decode("utf-8", "replace")
    sys.stdout.write(out)   # 纪律：失败必须打印完整输出（不吞 stdout/stderr）
    sys.stderr.write(err)
    if r.returncode != 0 or "result: D0_MKFS_OK" not in out:
        raise SystemExit("d0_mkfs 失败 rc=%d（完整输出如上）" % r.returncode)
    if "verify: volhead rc=0" not in out:
        raise SystemExit("d0_mkfs 内建校验未确认 v3 卷头（完整输出如上）")


def plant_ntfs_vbr(f, part_off):
    """仿真 NTFS 引导扇区：EB 52 90 + "NTFS    " + 非零垃圾 + 55 AA。"""
    rng = random.Random(0x4E544653)
    sec = bytearray(rng.randbytes(SECT))
    sec[0:3] = bytes([0xEB, 0x52, 0x90])
    sec[3:11] = b"NTFS    "
    sec[510:512] = bytes([0x55, 0xAA])
    f.seek(part_off)
    f.write(sec)


def read_at(p, off, n):
    with open(p, "rb") as f:
        f.seek(off)
        return f.read(n)


def volhead_check(sec, expect_self_lba):
    """v3 卷头的独立复算（同 stfs_volhead.h 的校验顺序）；返回问题列表（空 = 合规）。

    判据链：magic → struct_size → version → head CRC → feature_set_size → incompat 可接受性
            → tail CRC → tail_tag → flags/reserved 全 0 → self_lba → 几何。
    """
    probs = []
    if len(sec) != VH_SIZE:
        return ["扇区长度 %d != %d" % (len(sec), VH_SIZE)]
    if sec[:8] != VH_MAGIC:
        return ["magic 不是 STFSHEAD（实为 %r）" % (sec[:8],)]
    if rd32(sec, OFF_STRUCT_SIZE) < VH_SIZE:
        probs.append("struct_size 不符（盘上 %d，本版 %d）" % (rd32(sec, OFF_STRUCT_SIZE), VH_SIZE))
    ver = rd32(sec, OFF_VERSION)
    if ver > VH_VERSION:
        probs.append("版本不符（盘上 %d > 本版 %d）⇒ 如实拒" % (ver, VH_VERSION))
    if crc32c(sec[VH_HEAD_CRC_FIRST:VH_HEAD_CRC_END]) != rd32(sec, OFF_HEAD_CRC):
        probs.append("head CRC 不符（覆盖 [0x%03X,0x%03X)）" % (VH_HEAD_CRC_FIRST, VH_HEAD_CRC_END))
    feat = rd32(sec, OFF_FEATURE_SET_SIZE)
    if feat < VH_FEATURE_SET_SIZE:
        probs.append("feature_set_size 不符（盘上 %d，至少 %d）" % (feat, VH_FEATURE_SET_SIZE))
    incompat = rd64(sec, OFF_INCOMPAT)
    if incompat & INCOMPAT_CHUNK_COMPRESSION:
        probs.append("incompat 压缩位 ⇒ 本端不读（如实拒）")
    elif incompat & ~INCOMPAT_CHUNK_COMPRESSION:
        probs.append("未知 incompat 位 ⇒ 本端不读（如实拒）")
    if crc32c(sec[VH_TAIL_CRC_FIRST:VH_TAIL_CRC_END]) != rd32(sec, OFF_TAIL_CRC):
        probs.append("tail CRC 不符（覆盖 [0x%03X,0x%03X)）" % (VH_TAIL_CRC_FIRST, VH_TAIL_CRC_END))
    if rd32(sec, OFF_TAIL_TAG) != VH_TAIL_TAG:
        probs.append("tail_tag 不符（实为 0x%08X，应为 0x%08X）" % (rd32(sec, OFF_TAIL_TAG), VH_TAIL_TAG))
    nz = [i for i in range(OFF_RESERVED0, OFF_RESERVED0 + 4) if sec[i]]
    nz += [i for i in range(OFF_RESERVED, OFF_RESERVED + RESERVED_BYTES) if sec[i]]
    if rd32(sec, OFF_FLAGS) != 0:
        nz.append(OFF_FLAGS)
    if nz:
        probs.append("reserved/flags 非全 0（首个非零 @0x%03X = 0x%02X）" % (nz[0], sec[nz[0]]))
    sl = rd32(sec, OFF_SELF_LBA)
    if sl != expect_self_lba:
        probs.append("self_lba 不符（盘上 %d，该位置应为 %d）" % (sl, expect_self_lba))
    bps = rd32(sec, OFF_BPS)
    cluster = rd32(sec, OFF_CLUSTER)
    total = rd64(sec, OFF_TOTAL)
    if (bps not in (512, 4096) or cluster not in (4096, 16384, 65536) or
            cluster % bps or total == 0):
        probs.append("几何不合法（bps=%d cluster=%d total=%d）" % (bps, cluster, total))
    return probs


# ---------------------------------------------------------------- 用例 A
def case_a():
    print("=" * 72)
    print("用例A（有牙）：埋仿真 NTFS 引导扇区 → 格式化 → 断言卷头五件套（v3）")
    print("=" * 72)
    img = WORK / "caseA.img"
    zero_image(img)
    part_off = START_LBA * SECT
    with open(img, "r+b") as f:
        plant_ntfs_vbr(f, part_off)
    pre = read_at(img, part_off, SECT)
    assert pre[3:11] == b"NTFS    " and pre[510:512] == bytes([0x55, 0xAA])
    print("  埋雷确认：首扇区 OEM=%r 含 NTFS 串=%s" % (pre[3:11], b"NTFS" in pre))
    probs = volhead_check(pre, PRIMARY_LBA)
    print("  埋雷后读路径判定（独立复算）：%s ⇒ %s"
          % (probs if probs else "误认合规！",
             "按未格式化处理（正确）" if probs else "** 脏盘被误认 **"))
    if not probs:
        bad("脏盘（NTFS 残留）被读路径误认合规（规则⑤破）")
    else:
        ok("规则⑤：NTFS 残留盘被判不合规（按未格式化处理）")

    run_mkfs(img)
    head = read_at(img, part_off, SECT)
    copy = read_at(img, part_off + SUPER_OFF, SECT)

    if b"NTFS" not in head:
        ok("① 首扇区不再含 NTFS 串（整扇区已显式覆盖）")
    else:
        bad("① 首扇区仍含 NTFS 串（残留未清）")
    if head[:8] == VH_MAGIC:
        ok("② 偏移 0 == 'STFSHEAD'（v3 卷头，不是 BPB/OEM 形状）")
    else:
        bad("② 偏移 0 实为 %r" % head[:8])
    if head[0x1FE:0x200] == b"FS":
        ok("③ 末两字节 == 'F','S'（**不是 55 AA**：不把自己拖进引导语义）")
    else:
        bad("③ 末两字节实为 %r（应为 b'FS'）" % head[0x1FE:0x200])
    if head[0] not in (0xEB, 0xE9):
        ok("④ 偏移 0 不是 x86 跳转")
    else:
        bad("④ 偏移 0 是跳转 0x%02X（引导语义）" % head[0])
    p0 = volhead_check(head, PRIMARY_LBA)
    p2 = volhead_check(copy, COPY_LBA)
    if not p0 and not p2:
        ok("⑤ LBA0 主本 + LBA2 副本：v3 判据链（两段 CRC/tag/预留/self_lba/几何）全对")
    else:
        bad("⑤ 卷头独立复算不通过：主=%s 副=%s" % (p0, p2))
    if rd32(head, OFF_VERSION) == VH_VERSION and rd32(copy, OFF_VERSION) == VH_VERSION:
        ok("⑥ 两份卷头的自述版本都是 3")
    else:
        bad("⑥ 版本实为 %d/%d" % (rd32(head, OFF_VERSION), rd32(copy, OFF_VERSION)))
    if rd64(head, OFF_TOTAL) == PART_SECTORS and rd32(head, OFF_CLUSTER) == CLUSTER:
        ok("⑦ 卷头自述几何与分区参数一致（total_sectors=%d cluster=%d）"
           % (PART_SECTORS, CLUSTER))
    else:
        bad("⑦ 几何不符：total=%d cluster=%d" % (rd64(head, OFF_TOTAL), rd32(head, OFF_CLUSTER)))


# ---------------------------------------------------------------- 用例 B
WHITELIST = [
    # (分区相对 LBA, 扇区内偏移起, 止, 理由)
    (65537, 80, 88, "总账扩展 created_ns（v3 偏移 80..88，墙钟时间戳 ns）——主总账"),
    (65537, 240, 244, "总账扩展 crc32c（v3 覆盖 [0,240)，含 created_ns/next_obj_id ⇒ 联动）——主总账"),
    (131073, 80, 88, "同上——副总账（双份总账同一字段）"),
    (131073, 240, 244, "同上——副总账 crc32c"),
]


def masked(data):
    d = bytearray(data)
    base = START_LBA * SECT
    for lba, a, b, _why in WHITELIST:
        off = base + lba * SECT
        d[off + a: off + b] = bytes(b - a)
    return d


def case_b():
    print("=" * 72)
    print("用例B（脏盘 = 净盘）：A 全 0；B 埋 NTFS 引导 + 伪 GPT + 随机垃圾 + 伪造 StFS 魔数")
    print("=" * 72)
    a = WORK / "caseB_clean.img"
    b = WORK / "caseB_dirty.img"
    zero_image(a)
    zero_image(b)
    rng = random.Random(20261001)
    part_off = START_LBA * SECT
    with open(b, "r+b") as f:
        plant_ntfs_vbr(f, part_off)                                   # NTFS 引导残留
        gpt = bytearray(rng.randbytes(SECT))
        gpt[0:8] = b"EFI PART"                                        # 伪造 GPT 头
        f.seek(SECT)
        f.write(gpt)
        # 伪造 v3 卷头魔数（版本/CRC 全错）——脏盘免疫探针
        f.seek(part_off)
        f.write(VH_MAGIC + rng.randbytes(SECT - len(VH_MAGIC)))
        f.seek(part_off + SUPER_OFF)
        f.write(VH_MAGIC + rng.randbytes(SECT - len(VH_MAGIC)))
        # 元数据区随机垃圾（含事件区首扇区：验证"未写区域残留"不属结构区）
        for lba in (65536, 65537, 66048, 66049, 131072, 131073, 131584):
            f.seek(part_off + lba * SECT)
            f.write(rng.randbytes(SECT))
    probs = volhead_check(read_at(b, part_off, SECT), PRIMARY_LBA)
    print("  埋雷确认：伪造魔数盘的读路径判定 = %s ⇒ %s"
          % (probs, "按未格式化处理（正确）" if probs else "** 伪造魔数被误认 **"))
    if not probs:
        bad("伪造 StFS 魔数（版本/CRC 错）被读路径误认合规（规则⑤破）")
    else:
        ok("规则⑤：伪造魔数 + 错版本/CRC ⇒ 不合规（按未格式化处理）")

    run_mkfs(a)
    run_mkfs(b)

    # 结构区（= 格式化实际写入/拥有的全部区域；事件区不在其列，见模块 docstring）
    regions = [
        ("盘级 MBR + 清 GPT 头", 0, 2 * SECT),
        ("盘级末扇区（清备份 GPT）", (DISK_SECTORS - 1) * SECT, SECT),
        ("分区卷头（主本 + 保留 + 副本）", part_off, 3 * SECT),
        ("主总账区", part_off + LBA["primary_ledger"] * SECT, 512 * SECT),
        ("引导文件表（主）", part_off + LBA["boot_table"] * SECT, SECT),
        ("副总账区", part_off + LBA["secondary_ledger"] * SECT, 512 * SECT),
        ("引导文件表（副）", part_off + LBA["boot_table_backup"] * SECT, SECT),
    ]
    all_ok = True
    for name, off, n in regions:
        da = masked(bytearray(read_at(a, off, n)))
        db = masked(bytearray(read_at(b, off, n)))
        if da == db:
            ok("结构区逐字节一致：%s（%d B，已屏蔽白名单 %d 项）" % (name, n, len(WHITELIST)))
        else:
            all_ok = False
            nd = sum(1 for x, y in zip(da, db) if x != y)
            bad("结构区不一致：%s（%d 字节不同，且不在白名单内）" % (name, nd))
    if all_ok:
        ok("用例B 总结：脏盘与净盘格式化产出的结构区逐字节一致（仅白名单内有意随机项豁免）")


# ---------------------------------------------------------------- 用例 C
def case_c():
    print("=" * 72)
    print("用例C（有牙·v3 判据逐条）：对格式化好的卷头逐个字段篡改 → 每条判据必须自己红")
    print("=" * 72)
    img = WORK / "caseB_clean.img"          # 用例B 的净盘：已由 d0_mkfs 写成 v3
    if not img.is_file():
        bad("篡改矩阵缺前置镜像 %s（用例C 依赖用例B 先跑）" % img.name)
        return
    part_off = START_LBA * SECT
    base = bytearray(read_at(img, part_off, SECT))

    probs = volhead_check(bytes(base), PRIMARY_LBA)
    if probs:
        bad("前置不成立：**未篡改**的卷头就判不合规 %s ⇒ 下面的红都不可信" % probs)
        return
    ok("前置：未篡改的 v3 卷头通过全部判据（下面每条红只能来自各自判据）")

    def resign_head(b):
        b[OFF_HEAD_CRC:OFF_HEAD_CRC + 4] = struct.pack(
            "<I", crc32c(b[VH_HEAD_CRC_FIRST:VH_HEAD_CRC_END]))

    def resign_tail(b):
        b[OFF_TAIL_CRC:OFF_TAIL_CRC + 4] = struct.pack(
            "<I", crc32c(b[VH_TAIL_CRC_FIRST:VH_TAIL_CRC_END]))

    def put32(b, off, val):
        b[off:off + 4] = struct.pack("<I", val)

    def put64(b, off, val):
        b[off:off + 8] = struct.pack("<Q", val)

    def flip(b, off):
        b[off] ^= 0xFF

    def m_struct_size(b):
        put32(b, OFF_STRUCT_SIZE, 36)     # 退回旧形态的 36 字节长度
        resign_head(b)

    def m_version(b):
        put32(b, OFF_VERSION, 4)          # 未来版本
        resign_head(b)

    def m_feature_set_size(b):
        put32(b, OFF_FEATURE_SET_SIZE, 0)
        resign_head(b)

    def m_incompat_compression(b):
        put64(b, OFF_INCOMPAT, INCOMPAT_CHUNK_COMPRESSION)
        resign_head(b)

    def m_incompat_unknown(b):
        put64(b, OFF_INCOMPAT, 0x20)
        resign_head(b)

    def m_reserved(b):
        flip(b, OFF_RESERVED + 17)        # reserved 区非零（tail 重算自洽 ⇒ 只能由禁零抓）
        resign_tail(b)

    def m_flags(b):
        put32(b, OFF_FLAGS, 1)
        resign_tail(b)

    def m_self_lba(b):
        put32(b, OFF_SELF_LBA, COPY_LBA)  # 主本自称在 LBA2（主副互换）
        resign_tail(b)

    def m_cluster(b):
        put32(b, OFF_CLUSTER, 3000)       # 几何非法（tail 重算自洽）
        resign_tail(b)

    def m_tail_tag(b):
        b[OFF_TAIL_TAG] ^= 0x01           # 末两字节被踩

    def m_tail_crc(b):
        put32(b, OFF_TAIL_CRC, rd32(b, OFF_TAIL_CRC) ^ 0xDEADBEEF)

    cases = [
        ("struct_size 512→36（旧形态）", m_struct_size, "struct_size 不符", ()),
        ("version 3→4（未来版本）", m_version, "版本不符", ()),
        ("feature_set_size 24→0（head 已重算）", m_feature_set_size, "feature_set_size 不符", ()),
        ("incompat 压缩位（v4 语义）", m_incompat_compression, "incompat 压缩位", ()),
        ("incompat 未知位", m_incompat_unknown, "未知 incompat 位", ()),
        ("reserved 改一字节（tail 已重算）", m_reserved, "reserved/flags 非全 0", ()),
        ("flags 非 0（tail 已重算）", m_flags, "reserved/flags 非全 0", ()),
        ("self_lba 主本改 2（tail 已重算）", m_self_lba, "self_lba 不符", ()),
        ("cluster 4096→3000（tail 已重算）", m_cluster, "几何不合法", ()),
        ("tail_tag 首字节翻一位", m_tail_tag, "tail_tag 不符", ()),
        ("tail_crc 记录值与实算不符", m_tail_crc, "tail CRC 不符", ()),
    ]

    for name, mutate, expect, allow in cases:
        b = bytearray(base)
        mutate(b)
        probs = volhead_check(bytes(b), PRIMARY_LBA)
        if not any(expect in p for p in probs):
            bad("篡改「%s」⇒ 未红于「%s」，实得 %s" % (name, expect, probs))
            continue
        extra = [p for p in probs
                 if expect not in p and not any(a in p for a in allow)]
        if extra:
            bad("篡改「%s」⇒ 命中「%s」但另有 %s（红了但不是这条判据的功劳）"
                % (name, expect, extra))
        else:
            ok("篡改「%s」⇒ 红于「%s」" % (name, expect))


    # 设计三档语义（VOLHEAD §3.3）：compat 未知位 ⇒ **照常读写**（不参与可否读），
    # 但它落在 head CRC 覆盖内 ⇒ 改它必须重算 head CRC 才谈得上"被忽略"。
    b = bytearray(base)
    flip(b, OFF_COMPAT)
    resign_head(b)
    probs = volhead_check(bytes(b), PRIMARY_LBA)
    if probs:
        bad("compat 未知位 ⇒ 应照常读写（不参与判据），实得 %s" % probs)
    else:
        ok("design: compat 未知位 ⇒ 忽略（照常读写）")


def main():
    # 用例自包含：开跑前自行确保被测物最新（构建脚本内有内容指纹，未变则秒过；
    # 构建失败直接红，绝不拿陈旧 exe 跑出假绿）。
    r = subprocess.run([sys.executable, str(HERE / "build_d0_mkfs.py")])
    if r.returncode != 0:
        print("构建 d0_mkfs 失败 rc=%d（完整输出如上）" % r.returncode, file=sys.stderr)
        return r.returncode
    if not EXE.is_file():
        print("缺 %s —— 构建 rc=0 但产物缺失" % EXE, file=sys.stderr)
        return 1
    WORK.mkdir(parents=True, exist_ok=True)
    try:
        case_a()
        case_b()
        case_c()          # 依赖 case_b 产出的净盘（只读；逐条在内存里变异）
    except SystemExit as e:
        print("中止：%s" % e, file=sys.stderr)
        return 1
    print("=" * 72)
    print("汇总：PASS=%d FAIL=%d" % (PASS, FAIL))
    print("result:", "SELFDESC_OK" if FAIL == 0 else "SELFDESC_FAIL")
    return 0 if FAIL == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
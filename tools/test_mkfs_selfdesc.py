#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
test_mkfs_selfdesc.py — d0_mkfs --whole-disk 分区自述（首扇区 VBR + 偏移 1024 超级块）验收
====================================================================================
归属：tools/（共享工程工具测试，风格同 use_e2e.py）。

验收对象（任务书五条规则，设计裁定 + 两侧惯例）：
  ① 分区首扇区 = 与 NTFS 同构的 VBR（EB 52 90 / OEM "STFS    " / BPB / 55 AA）；
  ② 分区偏移 1024 = v2 超级块（struct_size=128；head/tail 双 CRC32C + 首扇区联动 CRC32C）；
  ③ 写首扇区前显式整扇区覆盖（清残留）；
  ④ 快速格式化只写元数据区，不全盘清零；
  ⑤ 脏盘免疫：读路径只信 magic+版本+CRC 三者全对的结构。

用例A（有牙）：镜像分区首扇区先埋仿真 NTFS 引导扇区（0x03 处 "NTFS" 串 + 55AA）
  → 跑整套格式化 → 断言：
  ① 首扇区不再含 NTFS 串；② 0x03 起 8 字节 == "STFS    "；③ 0x1FE == 55 AA；
  ④ 偏移 1024 处魔数 == STFS_LEDGER_MAGIC、struct_size == 128、版本 == 2、feature_set_size
     == 32，且两段 CRC 各自成立（head 覆盖 [0,32)、tail 覆盖 [40,struct_size)）、
     [128,512) 预埋区全 0、首扇区联动 CRC 成立
     （由本脚本独立复算 CRC32C —— 测试侧故意独立复算是允许且鼓励的，
     见 stfs_disk_layout.h R1 注释）。

用例B（脏盘 = 净盘）：两张镜像 —— A 全 0；B 埋 NTFS 引导 + 伪造 GPT 头（"EFI PART"）
  + 元数据区随机垃圾 + 伪造 StFS 魔数（版本/CRC 全错的假超级块）→ 同一套格式化 →
  断言结构区逐字节一致（白名单见 WHITELIST，仅有意随机项）。

结构区定义（= 格式化实际写入/拥有的全部区域，逐区域列出）：
  · 盘级：LBA0（MBR）、LBA1（已清 GPT 头）、末扇区（已清备份 GPT）；
  · 分区自述：分区相对 LBA 0..2（VBR + 保留 + 精简超级块）；
  · 主总账区（65536，512 扇区）、引导文件表主（66048）；
  · 副总账区（131072，512 扇区）、引导文件表副（131584）。
  不在断言内：事件区/借用区（66049..66369）——格式化不写它
  （追加式日志，逐记录 CRC32C 自校验：kind==0 为空槽，CRC 不过的占用槽视为损坏可覆盖，
   见 stfs_disk_layout.h §5 注释），脏盘残留的随机垃圾对读路径免疫，
   故该区域不属于"格式化产出的结构"。本脚本另行断言：读路径（d0_selfdesc_verify
   同口径的独立复算）对格式化前的脏盘 B 判"未格式化"。

用例C（有牙·v2 判据逐条）：拿用例B 格式化好的 v2 卷，逐个字段篡改成 v1 形态或改一位，
  断言"红只来自该字段对应的那条判据"——凡被 CRC 覆盖的字段，先按新值**重算 CRC**
  使其自洽（否则红了也只说明 CRC 在兜，看不出该判据本身有没有牙）。覆盖：
  struct_size 128→36 / version 2→1 / feature_set_size 32→0 / 特性位翻位（tail CRC）/
  reserved_ext 改一位（tail CRC）/ [128,512) 改一字节（无 CRC 覆盖，只能由禁零环抓）/
  cluster_size 改一位（head CRC）/ 联动 CRC 记录值与实算不符。

用法：python tools/test_mkfs_selfdesc.py     （用例自包含：开跑前自行调 build_d0_mkfs.py，
                                                内容指纹未变则秒过，变了则先重建再测）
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

# 单一事实源的独立复算（测试侧允许字面量，见 stfs_disk_layout.h R1 注释）：
STFS_LEDGER_MAGIC = 0x3147444C53465453   # "STFSLDG1"（stfs.h:154）
DISK_FORMAT_VERSION = 2                   # STFS_DISK_FORMAT_VERSION（stfs_disk_layout.h:54）
SUPER_OFF = 1024                          # 规则②：分区偏移 1024
# v2 头部尺寸与两段 CRC 的覆盖范围（stfs_disk_layout.h:88..91）
SUPER_HEAD = 128                          # STFS_SUPER_V2_STRUCT_SIZE（:88）—— v1 是 36，已退为"只用于认出旧卷"
SUPER_CRC_BYTES = 32                      # STFS_SUPER_V2_HEAD_CRC_BYTES：head 覆盖 [0,32)（:89）
SUPER_TAIL_CRC_FIRST = 40                 # STFS_SUPER_V2_TAIL_CRC_FIRST：tail 覆盖 [40,struct_size)（:90）
SUPER_FEATURE_SET_SIZE = 32               # STFS_SUPER_V2_FEATURE_SET_SIZE：feature_set_size 的定值（:91）
SUPER_RESERVED_BIG = 128                  # STFS_SUPER_OFF_RESERVED_BIG：[128,512) 不在 tail 覆盖内 ⇒ 必须显式禁零（:110）
# 字段偏移（stfs_disk_layout.h:94..102）
OFF_STRUCT_SIZE = 8                       # STFS_SUPER_OFF_STRUCT_SIZE
OFF_VERSION = 12                          # STFS_SUPER_OFF_VERSION
OFF_VBR_CRC32C = 28                       # STFS_SUPER_OFF_VBR_CRC32C
OFF_HEAD_CRC32C = 32                      # STFS_SUPER_OFF_HEAD_CRC32C
OFF_TAIL_CRC32C = 36                      # STFS_SUPER_OFF_TAIL_CRC32C
OFF_FEATURE_SET_SIZE = 40                 # STFS_SUPER_OFF_FEATURE_SET_SIZE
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
    if "verify: selfdesc rc=0" not in out:
        raise SystemExit("d0_mkfs 内建校验未确认分区自述（完整输出如上）")

def plant_ntfs_vbr(f, part_off):
    """仿真 NTFS 引导扇区：EB 52 90 + "NTFS    " + 非零垃圾 + 55 AA。"""
    rng = random.Random(0x4E544653)
    sec = bytearray(rng.randbytes(SECT))
    sec[0:3] = b"\xeb\x52\x90"
    sec[3:11] = b"NTFS    "
    sec[510:512] = b"\x55\xaa"
    f.seek(part_off)
    f.write(sec)

def read_at(p, off, n):
    with open(p, "rb") as f:
        f.seek(off)
        return f.read(n)

def struct_size_of(super_):
    return struct.unpack_from("<I", super_, OFF_STRUCT_SIZE)[0]

def head_crc_ok(super_):
    """head_crc32c 覆盖 [0,32)（与 v1 同口径、位置不变）。"""
    return (crc32c(super_[:SUPER_CRC_BYTES]) ==
            struct.unpack_from("<I", super_, OFF_HEAD_CRC32C)[0])

def tail_crc_ok(super_):
    """tail_crc32c 覆盖 [40, struct_size)。**按盘上 struct_size 取长，不假定 128。**

    struct_size 与本版不符时返回 None：区间没有定义，不拿 128 去冒充一个"算过了"的结论。
    """
    n = struct_size_of(super_)
    if n != SUPER_HEAD or n > len(super_) or n <= SUPER_TAIL_CRC_FIRST:
        return None
    return (crc32c(super_[SUPER_TAIL_CRC_FIRST:n]) ==
            struct.unpack_from("<I", super_, OFF_TAIL_CRC32C)[0])

def selfdesc_check(vbr, super_):
    """d0_selfdesc_verify 的独立复算（同口径判据链）；返回问题列表（空 = 合规）。

    判据链与 d0_selfdesc.c:159 逐条对应：
      magic → struct_size → version → head CRC → feature_set_size → tail CRC
            → vbr_crc32c → [128,512) 禁零（外加 VBR 的 55AA / OEM 两锚点）。
    长度一律按**盘上 struct_size** 判、不假定等长 —— 所以拿 v1 的 36 字节头来读必红。
    """
    probs = []
    if vbr[510:512] != b"\x55\xaa":
        probs.append("VBR 缺 55AA")
    if vbr[3:11] != b"STFS    ":
        probs.append("VBR OEM ID != 'STFS    '")
    if struct.unpack_from("<Q", super_, 0)[0] != STFS_LEDGER_MAGIC:
        probs.append("magic 不符")
    ss = struct_size_of(super_)
    if ss != SUPER_HEAD:
        probs.append("struct_size 不符（盘上 %d，本版 %d）" % (ss, SUPER_HEAD))
    ver = struct.unpack_from("<I", super_, OFF_VERSION)[0]
    if ver != DISK_FORMAT_VERSION:
        probs.append("版本不符（盘上 %d，本版 %d）" % (ver, DISK_FORMAT_VERSION))
    if not head_crc_ok(super_):
        probs.append("head CRC 不符（覆盖 [0,%d)）" % SUPER_CRC_BYTES)
    feat = struct.unpack_from("<I", super_, OFF_FEATURE_SET_SIZE)[0]
    if feat != SUPER_FEATURE_SET_SIZE:
        probs.append("feature_set_size 不符（盘上 %d，本版 %d）"
                     % (feat, SUPER_FEATURE_SET_SIZE))
    tail = tail_crc_ok(super_)
    if tail is None:
        probs.append("tail CRC 无从复算（struct_size 不合法，区间未定义）")
    elif not tail:
        probs.append("tail CRC 不符（覆盖 [%d,struct_size)）" % SUPER_TAIL_CRC_FIRST)
    if crc32c(vbr) != struct.unpack_from("<I", super_, OFF_VBR_CRC32C)[0]:
        probs.append("首扇区联动 CRC 不符")
    # [128,512) 预埋大区：**不在 tail 覆盖内** ⇒ 只能靠这条显式禁零抓（d0_selfdesc.c:212）
    nz = [i for i in range(SUPER_RESERVED_BIG, len(super_)) if super_[i]]
    if nz:
        probs.append("预埋区 [%d,512) 非全 0（首个非零 @%d = 0x%02X）"
                     % (SUPER_RESERVED_BIG, nz[0], super_[nz[0]]))
    return probs

# ---------------------------------------------------------------- 用例 A
def case_a():
    print("=" * 72)
    print("用例A（有牙）：埋仿真 NTFS 引导扇区 → 格式化 → 断言四件套")
    print("=" * 72)
    img = WORK / "caseA.img"
    zero_image(img)
    part_off = START_LBA * SECT
    with open(img, "r+b") as f:
        plant_ntfs_vbr(f, part_off)
    pre = read_at(img, part_off, SECT)
    assert pre[3:11] == b"NTFS    " and pre[510:512] == b"\x55\xaa"
    print("  埋雷确认：首扇区 OEM=%r 含 NTFS 串=%s" % (pre[3:11], b"NTFS" in pre))
    probs = selfdesc_check(pre, read_at(img, part_off + SUPER_OFF, SECT))
    print("  埋雷后读路径判定（独立复算）：%s ⇒ %s"
          % (probs if probs else "误认合规！",
             "按未格式化处理（正确）" if probs else "** 脏盘被误认 **"))
    if not probs:
        bad("脏盘（NTFS 残留）被读路径误认合规（规则⑤破）")
    else:
        ok("规则⑤：NTFS 残留盘被判不合规（按未格式化处理）")

    run_mkfs(img)
    vbr = read_at(img, part_off, SECT)
    super_ = read_at(img, part_off + SUPER_OFF, SECT)

    if b"NTFS" not in vbr:
        ok("① 首扇区不再含 NTFS 串（整扇区已显式覆盖）")
    else:
        bad("① 首扇区仍含 NTFS 串（残留未清）")
    if vbr[3:11] == b"STFS    ":
        ok("② 0x03 起 8 字节 == 'STFS    '（OEM ID 同构 NTFS）")
    else:
        bad("② OEM ID 实为 %r" % vbr[3:11])
    if vbr[0x1FE:0x200] == b"\x55\xaa":
        ok("③ 0x1FE == 55 AA")
    else:
        bad("③ 缺 55 AA")
    magic_ok = struct.unpack_from("<Q", super_, 0)[0] == STFS_LEDGER_MAGIC
    size_ok = struct_size_of(super_) == SUPER_HEAD
    ver_ok = struct.unpack_from("<I", super_, OFF_VERSION)[0] == DISK_FORMAT_VERSION
    head_ok = head_crc_ok(super_)
    feat_ok = struct.unpack_from("<I", super_, OFF_FEATURE_SET_SIZE)[0] == SUPER_FEATURE_SET_SIZE
    tail_ok = tail_crc_ok(super_)
    link_crc_ok = crc32c(vbr) == struct.unpack_from("<I", super_, OFF_VBR_CRC32C)[0]
    zero_ok = all(b == 0 for b in super_[SUPER_RESERVED_BIG:])
    if magic_ok and size_ok and ver_ok and head_ok and feat_ok and tail_ok and link_crc_ok and zero_ok:
        ok("④ 偏移 1024 魔数/struct_size=128/版本=2/head CRC/feature_set_size/tail CRC/"
           "首扇区联动 CRC/[128,512) 全 0 全对")
    else:
        bad("④ 超级块不合规 magic=%s size=%s ver=%s head_crc=%s feat=%s tail_crc=%s "
            "link_crc=%s zero=%s"
            % (magic_ok, size_ok, ver_ok, head_ok, feat_ok, tail_ok, link_crc_ok, zero_ok))
    probs = selfdesc_check(vbr, super_)
    if not probs:
        ok("读路径独立复算：格式化后 v2 判据链全对 ⇒ 认")
    else:
        bad("读路径独立复算不通过：%s" % probs)

# ---------------------------------------------------------------- 用例 B
# 有意随机项白名单（逐条列明；其余字节必须逐字节一致）：
# ★2026-11-19：偏移按**总账扩展 v3** 重算（不是手抄，是编译期 offsetof 实测，
#   探针：sizeof=248 / created_ns@80 / next_obj_id@224 / crc32c@240，
#   与 stfs_meta_layout.h 的 STFS_STATIC_ASSERT（:579 sizeof==248、:587 crc32c@240）逐项一致）。
#   旧表（192..200 / 216..220）是 v2 时代的偏移：v3 里 192 已是 cluster_size、216 是 boot_stage，
#   两者都**不随机** ⇒ 旧表既没豁免该豁免的（created_ns/crc32c 落到表外），又白送了两段牙齿。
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
        d[off + a: off + b] = b"\x00" * (b - a)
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
        # 伪造 StFS 魔数（版本/CRC 全错）——脏盘免疫探针
        f.seek(part_off + SUPER_OFF)
        f.write(struct.pack("<Q", STFS_LEDGER_MAGIC) + rng.randbytes(SECT - 8))
        # 元数据区随机垃圾（含事件区首扇区：验证"未写区域残留"不属结构区）
        for lba in (65536, 65537, 66048, 66049, 131072, 131073, 131584):
            f.seek(part_off + lba * SECT)
            f.write(rng.randbytes(SECT))
    probs = selfdesc_check(read_at(b, part_off, SECT),
                           read_at(b, part_off + SUPER_OFF, SECT))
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
        ("分区自述（VBR + 保留 + 超级块）", part_off, 3 * SECT),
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
    print("用例C（有牙·v2 判据逐条）：对格式化好的 v2 卷逐个字段篡改 → 每条判据必须自己红")
    print("=" * 72)
    img = WORK / "caseB_clean.img"          # 用例B 的净盘：已由 d0_mkfs 写成 v2
    if not img.is_file():
        bad("篡改矩阵缺前置镜像 %s（用例C 依赖用例B 先跑）" % img.name)
        return
    part_off = START_LBA * SECT
    vbr = read_at(img, part_off, SECT)
    base = read_at(img, part_off + SUPER_OFF, SECT)

    probs = selfdesc_check(vbr, base)
    if probs:
        bad("前置不成立：**未篡改**的 v2 卷就判不合规 %s ⇒ 下面的红都不可信" % probs)
        return
    ok("前置：未篡改的 v2 卷通过全部 v2 判据（下面每条红只能来自各自判据）")

    # ---- 变异工具：被 CRC 覆盖的字段，先按新值重算 CRC 使其自洽，
    #      否则"红了"只证明 CRC 在兜，看不出该判据本身有没有牙（同 c15dd8c 的手法）。
    def resign_head(b):
        b[OFF_HEAD_CRC32C:OFF_HEAD_CRC32C + 4] = struct.pack("<I", crc32c(b[:SUPER_CRC_BYTES]))

    def resign_tail(b):
        n = struct_size_of(b)
        b[OFF_TAIL_CRC32C:OFF_TAIL_CRC32C + 4] = struct.pack(
            "<I", crc32c(b[SUPER_TAIL_CRC_FIRST:n]))

    def put32(b, off, val):
        b[off:off + 4] = struct.pack("<I", val)

    def flip(b, off):
        b[off] ^= 0xFF

    def m_struct_size(b):          # 退回 v1 的 36 字节长度
        put32(b, OFF_STRUCT_SIZE, 36)
        resign_head(b)             # struct_size 在 head 覆盖内，先让 head 自洽

    def m_version(b):
        put32(b, OFF_VERSION, 1)   # 退回 v1 的版本号
        resign_head(b)             # version 同在 head 覆盖内

    def m_feature_set_size(b):
        put32(b, OFF_FEATURE_SET_SIZE, 0)
        resign_tail(b)             # 让 tail 自洽 ⇒ 红只能来自 feature_set_size 本身

    def m_compat_bit(b):
        flip(b, 44)                # compat_bits 首字节：**不重算 tail**，就该由 tail 抓

    def m_reserved_ext(b):
        flip(b, 100)               # reserved_ext 内一字节：同理由 tail 抓

    def m_reserved_big(b):
        flip(b, 400)               # [128,512)：没有任何 CRC 覆盖它

    def m_cluster_size(b):
        flip(b, 16)                # cluster_size 在 head 覆盖内：由 head 抓

    def m_link_crc(b):
        put32(b, OFF_VBR_CRC32C,
              struct.unpack_from("<I", b, OFF_VBR_CRC32C)[0] ^ 0xDEADBEEF)
        resign_head(b)             # 让 head 自洽 ⇒ 红必须来自"联动"这一项

    # (说明, 变异, 期望命中的判据关键词, 为什么这条判据必须自己红, 允许的连带问题)
    cases = [
        ("struct_size 128→36（v1 长度）", m_struct_size, "struct_size 不符",
         "按旧 36 字节读的卷在此现形", ("tail CRC 无从复算",)),
        ("version 2→1（v1 版本号）", m_version, "版本不符",
         "v1 卷不许被当成本版", ()),
        ("feature_set_size 32→0（tail 已重算自洽）", m_feature_set_size, "feature_set_size 不符",
         "该判据自己必须有牙，不能靠 tail CRC 兜", ()),
        ("compat_bits 翻一位（不重算 tail）", m_compat_bit, "tail CRC 不符",
         "特性位受 CRC 保护正是 v2 抬版本的理由", ()),
        ("reserved_ext 改一字节（不重算 tail）", m_reserved_ext, "tail CRC 不符",
         "预埋位一并受 tail 保护 ⇒ 将来启用它们不必再抬 version", ()),
        ("[128,512) 预埋区改一字节", m_reserved_big, "预埋区",
         "该区不在 tail 覆盖内：没有禁零环就会被静默通过", ()),
        ("cluster_size 翻一位（head 区）", m_cluster_size, "head CRC 不符",
         "head 仍只管 [0,32)", ()),
        ("vbr_crc32c 记录值与实算不符", m_link_crc, "首扇区联动 CRC 不符",
         "首扇区没动也能识破伪造的联动值", ()),
    ]

    for name, mutate, expect, why, allow in cases:
        b = bytearray(base)
        mutate(b)
        probs = selfdesc_check(vbr, bytes(b))
        if not any(expect in p for p in probs):
            bad("篡改「%s」⇒ 未红于「%s」，实得 %s（%s）" % (name, expect, probs, why))
            continue
        # 纪律：红只来自该判据 —— 除声明的连带项外不许有别的问题冒出来
        extra = [p for p in probs
                 if expect not in p and not any(a in p for a in allow)]
        if extra:
            bad("篡改「%s」⇒ 命中「%s」但另有 %s（红了但不是这条判据的功劳）"
                % (name, expect, extra))
        else:
            ok("篡改「%s」⇒ 红于「%s」（%s）" % (name, expect, why))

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
    case_a()
    case_b()
    case_c()          # 依赖 case_b 产出的 v2 净盘（只读，另存副本不必要：逐条在内存里变异）
    print("=" * 72)
    print("汇总：PASS=%d FAIL=%d" % (PASS, FAIL))
    print("result:", "SELFDESC_OK" if FAIL == 0 else "SELFDESC_FAIL")
    return 0 if FAIL == 0 else 1

if __name__ == "__main__":
    sys.exit(main())

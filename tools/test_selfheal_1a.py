#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
test_selfheal_1a.py — 半格式化补全（1a）的**端到端**验收：五步读数 + 负对照
=====================================================================================
归属：tools/（共享工程工具测试，风格同 test_mkfs_selfdesc.py / use_e2e.py）。

验收对象（`docs/SELFHEAL-1A-2026-12-14.md` 的判据）：
  · marker（意图记录）真的落在 LBA 3/7，LBA 精确可指；
  · 每个 k 状态（k=1/2/4/7，顺序=卷头→引导表→总账→日志头）走**五步**：① 按 LBA 精确造损坏 ② 修前读数 ③ 跑补全
    ④ 修后读数 ⑤ **负对照**（同一份损坏，不补/空跑 ⇒ 必须仍然红且零写）；
  · 「误认」负对照：外来镜像（有 STFS OEM + 假超级块）与旧 format minor ⇒ 拒绝且
    **零写入**（硬证据 = 镜像 sha256 前后相同）；
  · 执行点保护：只读介质 ⇒ 「拒绝执行：写保护」+ 零写；
  · 幂等：同一份 k 状态补两次，产出**逐字节相同**（两份镜像 sha256 相等）。

用法：python tools/test_selfheal_1a.py      （自包含：开跑前调 build_d0_mkfs.py）
退出码：0 = 全绿；1 = 任一断言失败（完整输出不吞）。

SPDX-License-Identifier: Apache-2.0
"""

from __future__ import annotations

import hashlib
import os
import shutil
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
WORK = HERE / "build" / "selfheal1a"

SECT = 512
START_LBA = 2048
PART_SECTORS = 262144
DISK_SECTORS = START_LBA + PART_SECTORS
CLUSTER = 4096
SPC = CLUSTER // SECT
LABEL = "StFS-SH1"
PART_OFF = START_LBA * SECT

# —— 单一事实源的独立复算（测试侧允许字面量；见 stfs_disk_layout.h R1 注释）——
MARKER_LBA = (3, 7)
MARKER_MAGIC = 0x31524D4653465453      # "STFSFMR1"（d0_format_marker.h）
MARKER_VERSION = 1
MARKER_STRUCT = 256
MARKER_CRC_OFF = 252
STATE_BEGIN = 1
STATE_CLEAR = 2
ORIGIN_TOOL = 1
LBA_BOOT = 66048                       # 主引导文件表
LBA_BOOT_BK = 131584                   # 副引导文件表
LBA_LED = 65536                        # 主总账（v1 @+0，EXT @+1）
LBA_LED_BK = 131072                    # 副总账
# 根日志区**不在**簇号线性位置：包 30 的几何把数据段起点放在
# STFS_STORAGE_DEFAULT_DATA_START_LBA（= 67393，30/stfs_storage_layout.h 的单一事实源），
# 簇号在**段内**连续 ⇒ 根日志区（簇 2，2 簇）落在 67393 + 2*SPC 起。
# 这条换算归包 30（工具侧用 stfs_st_cluster_lba 问它）；测试侧按下式复算。
DATA_START_LBA = 67393
LBA_JOURNAL = DATA_START_LBA + 2 * SPC  # 根日志区（簇 2 起，2 簇）
JOURNAL_SECTORS = 2 * SPC
STFS_LEDGER_MAGIC = 0x3147444C53465453
BOOT_MAGIC = 0x3142544253465453
HAS_SECONDARY_LEDGER = 2
JOURNAL_HEAD_MAGIC = 0x4A46584E
EXT_CLUSTER_SIZE_OFF = 192
EXT_CRC_OFF = 240
EXT_UUID_OFF = 112
EXT_LABEL_OFF = 128
EXT_STRUCT = 248
V1_FORMAT_MINOR_OFF = 96
V1_CRC_OFF = 100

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


def need(cond, msg):
    if cond:
        ok(msg)
    else:
        bad(msg)
    return cond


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


def sha(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def read_at(path, off, n):
    with open(path, "rb") as f:
        f.seek(off)
        return f.read(n)


def write_at(path, off, data):
    with open(path, "r+b") as f:
        f.seek(off)
        f.write(data)


def zero_vol(img, lba, n):
    f = open(img, "r+b")
    try:
        f.seek(PART_OFF + lba * SECT)
        f.write(bytes(n * SECT))
    finally:
        f.close()


def copy_vol(dst, src, lba, n):
    data = read_at(src, PART_OFF + lba * SECT, n * SECT)
    write_at(dst, PART_OFF + lba * SECT, data)


def fnv_uuid(label, count):
    seed = count ^ 0x9E3779B97F4A7C15
    for ch in label.encode("utf-8"):
        seed ^= ch
        seed = (seed * 0x100000001B3) & 0xFFFFFFFFFFFFFFFF
    out = bytearray(16)
    for i in range(16):
        out[i] = (seed >> ((i % 8) * 8)) & 0xFF
        seed = (seed * 6364136223846793005 + 1442695040888963407) & 0xFFFFFFFFFFFFFFFF
    out[6] = (out[6] & 0x0F) | 0x40
    out[8] = (out[8] & 0x3F) | 0x80
    return bytes(out)


GUID_BYTES = bytes.fromhex("13073c46c0da4696817f6d12902515e3")   # STFS_GPT_TYPE_GUID 的显示序


REF_UUID = b"\x00" * 16


def marker_bytes(state, overrides=None):
    """按 d0_format_marker.c §1 的偏移表构造一个 512 B 意图记录（独立复算）。"""
    label = LABEL.encode("utf-8")
    fields = dict(
        magic=MARKER_MAGIC,
        struct_size=MARKER_STRUCT,
        version=MARKER_VERSION,
        state=state,
        seq=1,
        origin=ORIGIN_TOOL,
        cluster_size=CLUSTER,
        total_sectors=PART_SECTORS,
        vol_attrs=HAS_SECONDARY_LEDGER,
        journal_total_bytes=65536,
        root_log_cluster=2,
        checkpoint_cluster=1,
        crossfile_start_cluster=10,   # d0_mkfs MK_CROSSFILE_START=10（2026-12-20 根日志区 2..9 放大后的几何）
        crossfile_clusters=8,
        label_len=len(label),
        format_flags=0,
    )
    if overrides:
        fields.update(overrides)
    sec = bytearray(SECT)
    struct.pack_into("<Q", sec, 0, fields["magic"])
    struct.pack_into("<I", sec, 8, fields["struct_size"])
    struct.pack_into("<I", sec, 12, fields["version"])
    struct.pack_into("<I", sec, 16, fields["state"])
    struct.pack_into("<I", sec, 20, fields["seq"])
    struct.pack_into("<I", sec, 24, fields["origin"])
    struct.pack_into("<I", sec, 28, fields["cluster_size"])
    struct.pack_into("<Q", sec, 32, fields["total_sectors"])
    struct.pack_into("<Q", sec, 40, fields["vol_attrs"])
    struct.pack_into("<Q", sec, 48, fields["journal_total_bytes"])
    struct.pack_into("<Q", sec, 56, fields["root_log_cluster"])
    struct.pack_into("<Q", sec, 64, fields["checkpoint_cluster"])
    struct.pack_into("<Q", sec, 72, fields["crossfile_start_cluster"])
    struct.pack_into("<I", sec, 80, fields["crossfile_clusters"])
    struct.pack_into("<I", sec, 84, fields["label_len"])
    struct.pack_into("<I", sec, 88, fields["format_flags"])
    # 卷 uuid 取**所有者自己写下的那份**（完整格式化镜像的 EXT，LBA 65537 + 112）：
    # 那是「格式化器算出的意图」，测试不复制它的算法（复制算法会掩盖漂移）。
    sec[96:112] = REF_UUID
    sec[112:128] = GUID_BYTES
    sec[128:128 + len(label)] = label
    struct.pack_into("<I", sec, MARKER_CRC_OFF, crc32c(bytes(sec[:MARKER_CRC_OFF])))
    return bytes(sec)


def run(args, must_print=True):
    r = subprocess.run([str(EXE)] + [str(a) for a in args], capture_output=True)
    out = r.stdout.decode("utf-8", "replace")
    err = r.stderr.decode("utf-8", "replace")
    if must_print:
        sys.stdout.write(out)
        sys.stderr.write(err)
    return r.returncode, out + err


def full_format(img):
    rc, out = run(["--whole-disk", "--image", img, "--label", LABEL,
                   "--cluster", CLUSTER, "--verify"])
    if rc != 0 or "result: D0_MKFS_OK" not in out:
        raise SystemExit("格式化前置失败 rc=%d（完整输出如上）" % rc)
    if "marker: S8 清意图记录 rc=0" not in out:
        raise SystemExit("格式化没有留下已清的意图记录（S8 未生效）")


def make_state(k, dst, ref):
    """把 **完整格式化过的参考镜像** 按 LBA 精确剪成状态 k（等价一次掉电）。"""
    shutil.copyfile(ref, dst)
    for lba, n in ((0, 3), (MARKER_LBA[0], 1), (MARKER_LBA[1], 1),
                   (LBA_JOURNAL, JOURNAL_SECTORS), (LBA_LED, 512),
                   (LBA_BOOT, 1), (LBA_LED_BK, 512), (LBA_BOOT_BK, 1)):
        zero_vol(dst, lba, n)
    # ★task-212：步序 = 真实落盘顺序（task-200 起 40 的 ledger_format 最先写卷头 LBA0/LBA2，
    # 再写引导表主/副、总账主/副；工具路径之后是根日志区头）。旧顺序（引导表在最前）已作废。
    steps = {
        1: [(0, 1)],
        2: [(0, 1), (2, 1)],
        3: [(0, 1), (2, 1), (LBA_BOOT, 1)],
        4: [(0, 1), (2, 1), (LBA_BOOT, 1), (LBA_BOOT_BK, 1)],
        5: [(0, 1), (2, 1), (LBA_BOOT, 1), (LBA_BOOT_BK, 1), (LBA_LED, 512)],
        6: [(0, 1), (2, 1), (LBA_BOOT, 1), (LBA_BOOT_BK, 1), (LBA_LED, 512), (LBA_LED_BK, 512)],
        7: [(0, 1), (2, 1), (LBA_BOOT, 1), (LBA_BOOT_BK, 1), (LBA_LED, 512),
            (LBA_LED_BK, 512), (LBA_JOURNAL, JOURNAL_SECTORS)],
    }
    steps[8] = steps[7]
    for lba, n in steps.get(k, []):
        copy_vol(dst, ref, lba, n)
    print("  ① 我在 LBA %d/%d 写意图记录（state=%s）；已恢复的前缀步骤：%s"
          % (MARKER_LBA[0], MARKER_LBA[1],
             "BEGIN" if k >= 1 else "无",
             {0: "无", 1: "S1(卷头主)", 2: "S1-S2(卷头两份)", 3: "S1-S3(+引导表主)",
              4: "S1-S4(+引导表副)", 5: "S1-S5(+总账主)", 6: "S1-S6(+总账副)",
              7: "S1-S7(+根日志区头)", 8: "S1-S8"}.get(k, "?")))
    if k >= 1:
        sec = marker_bytes(STATE_CLEAR if k >= 8 else STATE_BEGIN)
        for lba in MARKER_LBA:
            write_at(dst, PART_OFF + lba * SECT, sec)


def make_residue(dst, ref):
    """k=0′：主份有我们的魔数但 CRC 不过（残骸），备份全 0。"""
    make_state(0, dst, ref)
    bad_marker = bytearray(marker_bytes(STATE_BEGIN))
    bad_marker[20] ^= 0x02          # seq 改一位 ⇒ CRC 不过
    write_at(dst, PART_OFF + MARKER_LBA[0] * SECT, bytes(bad_marker))
    print("  ① 我在 LBA %d 写了**魔数对、CRC 不过**的残骸（k=0′）；备份 LBA %d 全 0"
          % (MARKER_LBA[0], MARKER_LBA[1]))


def verify(img):
    return run(["--partition", "--image", img, "--verify-only"])


def resume(img, extra=()):
    return run(["--partition", "--image", img, "--resume"] + list(extra))



# —— S9 的**绝对**口径（2026-12-20，隐式写普查 A1/B4）——
# 为什么不能只比 a↔b：determinism 只比两次产出的 sha，若两次都同样多写了一个事件扇区
# （例如两次都撞上 100 ms 写超时）sha 仍相等 ⇒ 抓不到。补全目标态 = 完整格式化后的纯净卷，
# 其 safepath 事件区（主 256 + 借 64 槽，LBA 66049..66368）必须**全 0 空槽**：这里独立算出
# 起始 LBA 并逐字节判 0。
EVENT_LOG_LBA = LBA_BOOT + 1                 # STFS_LAYOUT_EVENT_LOG_LBA = BOOT_TABLE_LBA + 1
EVENT_LOG_SLOTS = 256 + 64                   # 主区 256 + 紧急借用区 64


def event_area_nonzero(img):
    off = PART_OFF + EVENT_LOG_LBA * SECT
    data = read_at(img, off, EVENT_LOG_SLOTS * SECT)
    return sum(1 for b in data if b)


def marker_state_in(img):
    sec = read_at(img, PART_OFF + MARKER_LBA[0] * SECT, SECT)
    if struct.unpack_from("<Q", sec, 0)[0] != MARKER_MAGIC:
        return None
    return struct.unpack_from("<I", sec, 16)[0]


def case_k(k, expect_pre_red, ref):
    print("=" * 78)
    print("用例 k=%d（%s）" % (k, "修前必须红" if expect_pre_red else "修前已可用"))
    print("=" * 78)
    img = WORK / ("k%d.img" % k)
    make_state(k, img, ref)
    h0 = sha(img)

    rc2, out2 = verify(img)
    if expect_pre_red:
        need(rc2 != 0, "② 修前读数：--verify-only 必须红（rc=%d）" % rc2)
    else:
        need(rc2 == 0, "② 修前读数：k=7 已可用（完成证明 S7 已在盘上，rc=%d）" % rc2)
    need(sha(img) == h0, "② --verify-only 是只读的（sha256 未变）")

    neg = WORK / ("k%d-neg.img" % k)
    shutil.copyfile(img, neg)
    rcn, outn = resume(neg, ["--dry-run"])
    need(rcn == 0 and "resume: observed_k=" in outn,
         "⑤ 负对照：--dry-run 只判定、退出 0 且打印观测（rc=%d）" % rcn)
    need(sha(neg) == h0, "⑤ 负对照：--dry-run **零写**（sha256 与修前相同）")
    rcv, _ = verify(neg)
    need((rcv != 0) == bool(expect_pre_red),
         "⑤ 负对照：**不补**的同一份损坏镜像仍然%s（rc=%d）"
         % ("红" if expect_pre_red else "绿", rcv))

    rc3, out3 = resume(img)
    need(rc3 == 0 and "resume: DONE" in out3, "③ 跑补全：rc=0 且 DONE（rc=%d）" % rc3)
    if "resume: S9" in out3:
        need(event_area_nonzero(img) == 0,
             "③ 补全后事件区=全 0 空槽（绝对判据；非零字节=%d）" % event_area_nonzero(img))
    rc4, out4 = verify(img)
    # ★task-205：task-200 卷头落地后，自述校验那行由「verify: selfdesc rc=0」改成
    #   「verify: volhead rc=0（0=LBA0/LBA2 两个 v3 卷头各自校验全对）」（d0_mkfs verify 的
    #   唯一实现点改名，旧串不再输出）。判据口径不变：三件校验（总账 + 自述/卷头 + 引导表）
    #   都必须 rc=0；这里只跟实现点的输出文本对齐，断言强度不变。
    need(rc4 == 0 and "verify: 40 ledger rc=0" in out4 and
         ("verify: volhead rc=0" in out4 or "verify: selfdesc rc=0" in out4) and
         "verify: 40 boot_table rc=0" in out4,
         "④ 修后读数：--verify-only 三行全 OK（rc=%d）" % rc4)
    need(marker_state_in(img) == STATE_CLEAR,
         "④ 修后读数：marker 已置 CLEAR（state=%s）" % marker_state_in(img))
    h1 = sha(img)
    rc5, out5 = resume(img)
    need(rc5 == 0 and "nothing_to_do" in out5 and sha(img) == h1,
         "④ 再跑一次是 NOOP（幂等：sha256 未变）")
    return img


def case_determinism(ref):
    print("=" * 78)
    print("用例：幂等/确定性 —— 同一份 k=1 补两次，产出**逐字节相同**（C1）")
    print("=" * 78)
    a = WORK / "k1-a.img"
    b = WORK / "k1-b.img"
    make_state(1, a, ref)
    shutil.copyfile(a, b)
    h = sha(a)
    ra, oa = resume(a)
    rb, ob = resume(b)
    need(ra == 0 and rb == 0, "两次补全都成功（rc=%d/%d）" % (ra, rb))
    ha, hb = sha(a), sha(b)
    if ha != hb:
        # 2026-12-20 取证（判据不放宽）：final3 上这条曾在 gate 里偶发挂过一次（两次 resume 日志逐字相同、
        # rc=0/0，但镜像字节不同；本地 300+ 轮没复现）。失败时把现场留下来：两份镜像 + sha + 差异偏移。
        fd = WORK / "fail-det"
        fd.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(a, fd / "k1-a.img")
        shutil.copyfile(b, fd / "k1-b.img")
        print("  [取证] sha(a)=%s sha(b)=%s" % (ha, hb))
        da = a.read_bytes()
        db = b.read_bytes()
        CH = 256 * 1024
        blocks = [k // CH for k in range(0, len(da), CH) if da[k:k + CH] != db[k:k + CH]]
        print("  [取证] 差异块(256KiB) count=%d first=%s" % (len(blocks), blocks[:8]))
        if blocks:
            k0 = blocks[0] * CH
            i = next(j for j in range(CH) if da[k0 + j] != db[k0 + j])
            o = k0 + i
            print("  [取证] 首个差异字节 @%d(0x%x): A=%s B=%s" %
                  (o, o, da[o:o + 32].hex(), db[o:o + 32].hex()))
    need(ha == hb, "同一份损坏补两次 ⇒ 产出镜像 sha256 相同（= 字节级幂等）")
    need(sha(a) != h, "补全确实写了东西（sha256 与修前不同）")
    # 绝对口径（B4）：事件区必须空槽 —— 两次都多写同一扇区时 a↔b 仍相等，只有这条抓得到
    need("resume: S9" in oa and "resume: S9" in ob, "补全走了 S9（事件区规范化）")
    need(event_area_nonzero(a) == 0 and event_area_nonzero(b) == 0,
         "产出事件区=全 0 空槽（绝对判据；非零字节数 a=%d b=%d）"
         % (event_area_nonzero(a), event_area_nonzero(b)))


def case_foreign(ref):
    print("=" * 78)
    print("误认负对照 ①：外来镜像（STFS OEM + 假超级块、无 marker）⇒ 拒绝且零写")
    print("=" * 78)
    img = WORK / "foreign.img"
    make_state(0, img, ref)
    vbr = bytearray(SECT)
    vbr[0:3] = b"\xeb\x52\x90"
    vbr[3:11] = b"STFS    "
    vbr[510:512] = b"\x55\xaa"
    write_at(img, PART_OFF, bytes(vbr))
    fake = bytearray(SECT)
    struct.pack_into("<Q", fake, 0, STFS_LEDGER_MAGIC)
    struct.pack_into("<I", fake, 8, 128)
    struct.pack_into("<I", fake, 12, 2)
    write_at(img, PART_OFF + 2 * SECT, bytes(fake))
    print("  ① 我在 LBA 0 写 STFS OEM、LBA 2 写假超级块（CRC 是错的）；marker 不存在")
    h0 = sha(img)
    rc, out = resume(img)
    need(rc == 1 and "输入不存在" in out, "拒绝：算不出（rc=%d，原因写明）" % rc)
    need(sha(img) == h0, "**零写**：sha256 前后相同")


def case_old_minor(ref):
    print("=" * 78)
    print("误认负对照 ②：旧 format minor（奖励：不许顺手升级）⇒ NOT_SUPPORTED + 零写")
    print("=" * 78)
    img = WORK / "oldminor.img"
    make_state(5, img, ref)
    v1 = bytearray(read_at(img, PART_OFF + LBA_LED * SECT, 104))
    struct.pack_into("<I", v1, V1_FORMAT_MINOR_OFF, 0)
    struct.pack_into("<I", v1, V1_CRC_OFF, crc32c(bytes(v1[:V1_CRC_OFF])))
    write_at(img, PART_OFF + LBA_LED * SECT, bytes(v1))
    print("  ① 我在 LBA %d 把 v1 的 format_minor 改成 0 并重算 CRC（其余结构完好）" % LBA_LED)
    h0 = sha(img)
    rc, out = resume(img)
    need(rc == 6 and "旧档" in out, "拒绝：NOT_SUPPORTED（exit=%d，原因写明）" % rc)
    need(sha(img) == h0, "**零写**：sha256 前后相同")


def case_crosscheck(ref):
    print("=" * 78)
    print("误认负对照 ③：前缀 5 步（卷头+引导表+主总账）的 marker 与主总账**互相矛盾**（v1 的 checkpoint 被改）⇒ 拒绝 + 零写")
    print("=" * 78)
    img = WORK / "contradict.img"
    make_state(5, img, ref)
    v1 = bytearray(read_at(img, PART_OFF + LBA_LED * SECT, 104))
    struct.pack_into("<Q", v1, 32, 7)      # checkpoint_cluster：v1 有、EXT 没有 ⇒ 不会被「换代」逻辑吞掉
    struct.pack_into("<I", v1, V1_CRC_OFF, crc32c(bytes(v1[:V1_CRC_OFF])))
    write_at(img, PART_OFF + LBA_LED * SECT, bytes(v1))
    print("  ① 我在 LBA %d 把主总账 v1 的 checkpoint_cluster 改成 7 并重算 v1 CRC" % LBA_LED)
    h0 = sha(img)
    rc, out = resume(img)
    need(rc == 1 and "输入矛盾" in out and "checkpoint_cluster" in out,
         "拒绝：输入矛盾且**指明字段**（rc=%d）" % rc)
    need(sha(img) == h0, "**零写**：sha256 前后相同")


def case_geometry(ref):
    print("=" * 78)
    print("误认负对照 ④：marker 记的容量与介质容量不符 ⇒ 拒绝 + 零写")
    print("=" * 78)
    img = WORK / "geom.img"
    make_state(1, img, ref)
    sec = marker_bytes(STATE_BEGIN, {"total_sectors": PART_SECTORS + 8})
    for lba in MARKER_LBA:
        write_at(img, PART_OFF + lba * SECT, sec)
    print("  ① 我在 LBA 3/7 写 total_sectors=%d（介质是 %d）" % (PART_SECTORS + 8, PART_SECTORS))
    h0 = sha(img)
    rc, out = resume(img)
    need(rc == 1 and "容量" in out, "拒绝：几何不符（rc=%d）" % rc)
    need(sha(img) == h0, "**零写**：sha256 前后相同")


def case_readonly(ref):
    print("=" * 78)
    print("执行点保护：介质只读 ⇒ 「拒绝执行：写保护」+ 零写（暂时性，换权限可再来）")
    print("=" * 78)
    img = WORK / "readonly.img"
    make_state(5, img, ref)
    h0 = sha(img)
    os.chmod(img, 0o444)
    try:
        rc, out = resume(img)
    finally:
        os.chmod(img, 0o666)
    need(rc == 5 and "拒绝执行：写保护" in out,
         "拒绝执行：写保护（exit=%d，原因写明；不是笼统 NOT_SUPPORTED）" % rc)
    need(sha(img) == h0, "**零写**：sha256 前后相同")


def case_k0(ref):
    print("=" * 78)
    print("用例 k=0（没有任何 marker / 没有完成证明）⇒ 与我方无关：拒绝 + 零写")
    print("=" * 78)
    img = WORK / "k0.img"
    make_state(0, img, ref)
    h0 = sha(img)
    rc2, out2 = verify(img)
    need(rc2 != 0, "② 修前读数：红（rc=%d）" % rc2)
    rc, out = resume(img)
    need(rc == 1 and "输入不存在" in out, "拒绝：输入不存在（rc=%d）" % rc)
    need(sha(img) == h0, "**零写**（sha256 前后相同）")


def main():
    print("构建 d0_mkfs（内容指纹未变则秒过）…")
    r = subprocess.run([sys.executable, str(HERE / "build_d0_mkfs.py")])
    if r.returncode != 0 or not EXE.is_file():
        raise SystemExit("d0_mkfs 构建失败")
    WORK.mkdir(parents=True, exist_ok=True)

    ref = WORK / "ref.img"
    with open(ref, "wb") as f:
        f.truncate(DISK_SECTORS * SECT)
    full_format(ref)
    need(marker_state_in(ref) == STATE_CLEAR, "前置：完整格式化留下 CLEAR marker（LBA 3）")
    global REF_UUID
    REF_UUID = read_at(ref, PART_OFF + (LBA_LED + 1) * SECT + EXT_UUID_OFF, 16)
    need(REF_UUID != b"\x00" * 16, "前置：从参考镜像的主总账 EXT 取到卷 uuid %s" % REF_UUID.hex())

    case_k(1, True, ref)
    case_k(2, True, ref)
    case_k(4, True, ref)
    case_k(7, False, ref)
    case_k(8, False, ref)
    case_k0(ref)

    print("=" * 78)
    print("用例 k=0′（意图不可读：魔数在、CRC 不过）⇒ 禁止补全（但不许清残骸重来）")
    print("=" * 78)
    img = WORK / "k0p.img"
    make_residue(img, ref)
    h0 = sha(img)
    rc2, _ = verify(img)
    need(rc2 != 0, "② 修前读数：红（rc=%d）" % rc2)
    rc, out = resume(img)
    need(rc == 1 and "输入形状不对" in out, "拒绝：意图不可读（rc=%d）" % rc)
    need(sha(img) == h0, "**零写**：残骸一字节都不动（不猜、不清）")

    case_determinism(ref)
    case_foreign(ref)
    case_old_minor(ref)
    case_crosscheck(ref)
    case_geometry(ref)
    case_readonly(ref)

    print("=" * 78)
    print("== 结果：PASS=%d FAIL=%d ==" % (PASS, FAIL))
    print("=" * 78)
    return 0 if FAIL == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
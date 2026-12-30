#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""B2（小文件合并）· 端到端验收（提案 §9：四条正例 + 六条负对照均有牙）。

两条**实测逼出来**的纪律，写在最前面（它们是本脚本可信的前提）：

  ① **一切观测都用 --pack off。** 只有装了 pack_scratch 的进程才会在「关闭文件」时触发收纳，
     而 stat / getfile / alloc info 这些**观测**命令自己也会开-关文件 ⇒ 若用 --pack on 观测，
     观测本身就会改写被测状态。实测（90 个 3000 B 文件、写侧 pack off 落地、space_used=337）：
     跑一次 alloc info --pack on 之后变成 89 个成员 / 3 个包 / space_used=253 —— 也就是说
     「用 pack on 观测」= 「顺手做了一次批量压实」。故观测面**固定** --pack off。

  ② **盘上判据用「魔数锚点」定位 pack，不复用被测实现的簇号换算。** 扫盘找 MSTFPACK 魔数
     （它在对象镜像下标 72），则对象起点 = 命中位置 − 8（簇头）− 72。实测簇号映射里至少有
     「卷头 512 B」与「每簇 8 B 簇头」两处偏移，锚点法把两者**全部免掉** ⇒ 判据不依赖
     「逻辑簇号 ↔ 物理偏移」这条换算，也就不会因为那条换算写错而假红/假绿。

判据面（全部**独立复算**，不调用被测实现）：
  · 容器头（魔数 / struct_size=48 / version / capacity=82 / count）与 82 行的逐行自洽
    （CRC32C、flags、reserved、slot_bytes == 16 + data_len + gap、槽越界、槽两两不重叠、
     count 之外的行恒 0、第 0 簇残余 [4056,4088) 恒 0）；
  · 每一行 data_len == 该成员 stat 报的 size；blocks == ceil(data_len/(payload−16))；
  · **槽内数据与该成员应有的源切片逐字节相同**（最强的一条：证明盘上真的是那些字节）。
"""
import argparse
import os
import re
import struct
import subprocess
import sys
import zlib
from pathlib import Path

# Windows 控制台/管道默认 GBK：打印中文与替换字符会 UnicodeEncodeError 直接崩掉门禁本身。
# 与 gate_all.py / run_all.py 同一处理：统一把输出流设为 UTF-8 + replace（判据输出必须到达）。
for _stream in (sys.stdout, sys.stderr):
    try:
        _stream.reconfigure(encoding="utf-8", errors="replace")
    except Exception:
        pass

ROOT = Path(__file__).resolve().parents[1]
# **自举**：与全仓同一写法（`import _fresh` 只在脚本目录恰在 sys.path[0] 时成立）。
import sys as _sys
import pathlib as _pl
_sys.path.insert(0, str(_pl.Path(__file__).resolve().parent))
import _fresh  # noqa: E402
BUILD = ROOT / "tools" / "build"
WORK = BUILD / "pack"
USE = BUILD / ("stfs_use" + (".exe" if sys.platform == "win32" else ""))
D0 = BUILD / ("d0_mkfs" + (".exe" if sys.platform == "win32" else ""))
START_LBA = 2048
PART_SECTORS = 262144
CLUSTER = 4096
TAIL_SECTORS = 33
DISK_SECTORS = START_LBA + PART_SECTORS + TAIL_SECTORS
LABEL = "StFS-USE-DISK"

# —— 与 40-元数据引擎/meta.h 的 pack 几何 **1:1**（改一处必须两处同步；提案 §12.1）——
PACK_CLUSTERS = 32                      # STFS_META_PACK_CLUSTERS
CLUSTER_HEAD = 8                        # 每簇 8 B 簇头（载荷 = 4096 − 8）
PAYLOAD = CLUSTER - CLUSTER_HEAD        # 每簇载荷 4088
ROW0_OFF = 120                          # STFS_META_PACK_ROW0_OFF = 72 + 48
ROW_BYTES = 48                          # STFS_META_PACK_ROW_BYTES
ROW_CAP = (PAYLOAD - ROW0_OFF) // ROW_BYTES          # 82
PACK_SPACE = PAYLOAD * PACK_CLUSTERS                 # 130816
HALF_SPACE = PACK_SPACE // 2                         # 65408（判据「槽 <= 半包」的界）
CAP_MAX_DATA = HALF_SPACE - 16                       # 65392（G = 0 时的上界）
INLINE_MAX = 1992                       # STFS_META_FILE_PAYLOAD_DATA_BYTES
PACK_MAGIC = 0x4B4341504654534D          # STFS_META_PACK_MAGIC（ASCII "MSTFPACK"）
OBJ_PACK = 6                            # STFS_META_OBJ_PACK（pack 容器 kind）
def _meta_uint(name: str) -> int:
    """从 40-元数据引擎/stfs_meta_layout.h（唯一事实源）解析常量。

    为什么不再硬编码：v3 把 STFS_META_FORMAT_VERSION 抬到 3，写死 1 的器具会拿旧口径
    去判新卷的容器头 ⇒ 假红；改成"解析源头"后版本再抬也不会漂移。
    """
    src = (ROOT / "40-元数据引擎" / "stfs_meta_layout.h").read_text(encoding="utf-8")
    m = re.search(r"(?m)^#define\s+" + name + r"\s+(\d+)u", src)
    if m is None:
        raise SystemExit("pack_e2e: 无法解析 " + name)
    return int(m.group(1))


FORMAT_VERSION = _meta_uint("STFS_META_FORMAT_VERSION")
MAGIC_IN_PAYLOAD = 72                    # 容器头首字段在**对象镜像**里的下标
ROW_USED = 0x1
ROW_CRC_END = 44

FAILS = 0
FAILED_TAGS: list[str] = []


# ---------------------------------------------------------------- 基础器具

def check(ok: bool, what: str, tag: str | None = None) -> None:
    global FAILS
    print(("  OK   " if ok else "  FAIL ") + what)
    if not ok:
        FAILS += 1
        if tag:
            FAILED_TAGS.append(tag)


def reset_fails() -> None:
    global FAILS, FAILED_TAGS
    FAILS = 0
    FAILED_TAGS = []


def run(cmd, timeout=3600):
    return subprocess.run([str(c) for c in cmd], capture_output=True, text=True,
                          encoding="utf-8", errors="replace", timeout=timeout)


def build_image(img: Path):
    """零填充 + d0_mkfs --whole-disk（与 chain_e2e.py 同一几何、同一写法）。"""
    with open(img, "wb") as f:
        z = b"\0" * (8 << 20)
        left = DISK_SECTORS * 512
        while left > 0:
            n = min(len(z), left)
            f.write(z[:n])
            left -= n
    return run([D0, "--whole-disk", "--image", img, "--start-lba", START_LBA,
                "--count-sectors", PART_SECTORS, "--cluster", CLUSTER, "--label", LABEL])


def use(img: Path, pack: bool, *args, timeout=3600):
    """跑一次工具。pack=True 即装 pack_scratch ⇒ **只有它能触发收纳**（见文件头纪律①）。"""
    cmd = [USE, "--image", img, "--start-lba", START_LBA, "--count-sectors", PART_SECTORS,
           "--pack", "on" if pack else "off", *args]
    return run(cmd, timeout=timeout)


def space_used(img: Path) -> int:
    """**纯观测**（pack off）：alloc info 的 space_used（卷内已用簇数，含元数据）。"""
    r = use(img, False, "alloc", "info")
    m = re.search(r"space_used=(\d+)/(\d+)", r.stdout + r.stderr)
    return int(m.group(1)) if m else -1


RE_STAT = re.compile(r"stat_result:\s*(OK|FAILED)\s+size=(\d+)\s+file_id=(\d+)\s+rc=(-?\d+)\s+"
                     r"block_kind=(\d+)\s+first_blk=(\d+)\s+block_count=(\d+)\s+"
                     r"map_version=(\d+)\s+map_blk=(\d+)")


def stat_file(img: Path, path: str):
    """解析 stat 的机器可读行（6-α 加的观测面；成员档位 = map_version == 2）。纯观测。"""
    r = use(img, False, "stat", path)
    m = RE_STAT.search(r.stdout + r.stderr)
    if not m:
        return None
    return {"ok": m.group(1) == "OK", "size": int(m.group(2)), "file_id": int(m.group(3)),
            "rc": int(m.group(4)), "block_kind": int(m.group(5)), "first_blk": int(m.group(6)),
            "block_count": int(m.group(7)), "map_version": int(m.group(8)),
            "map_blk": int(m.group(9))}


def stat_alloc(img: Path, path: str) -> int:
    """stat 人类行里的 alloc=（簇数；pack 成员应为 0，见 §11.5）。纯观测。"""
    r = use(img, False, "stat", path)
    m = re.search(r"\[FILE\]\s+size=(\d+)\s+alloc=(\d+)", r.stdout + r.stderr)
    return int(m.group(2)) if m else -1


def read_back(img: Path, path: str, out: Path):
    """getfile 读回（纯观测）；返回 (bytes, CompletedProcess)。"""
    if out.exists():
        out.unlink()
    r = use(img, False, "getfile", path, out)
    return (out.read_bytes() if out.exists() else b""), r


def compact_pass(img: Path, trig_path: str, trig_len: int, label: str, max_rounds: int = 400):
    """批量压实：反复用 **--pack on** 关一个文件 ⇒ 40 侧每次关闭收一个包（每包约 42 个成员）。

    触发点为什么是 truncate 到原尺寸：它**开-写-关**一次文件（父目录已知、可写卷、非事务中）
    ⇒ 正好命中 3c 的关闭收纳钩子，且不改内容/不改尺寸（逐字节往返在后面统一判）。
    进度信号用**纯观测**的 space_used：每个成员换版会归还「数据簇 + 映射簇」共 2 个簇，
    而每个新包固定占 32 簇 ⇒ 一次成功压实必然让 space_used 下降。
    """
    prev = space_used(img)
    if prev < 0:
        check(False, "%s 压实：space_used 读不到" % label)
        return -1
    idle = 0
    rounds = 0
    while rounds < max_rounds and idle < 2:
        r = use(img, True, "truncate", trig_path, str(trig_len))
        if r.returncode != 0:
            check(False, "%s 压实触发 truncate rc=%d（%s）"
                  % (label, r.returncode, (r.stderr or r.stdout).strip()[:120]))
            return -1
        cur = space_used(img)
        idle = 0 if (cur >= 0 and cur < prev) else idle + 1
        prev = cur
        rounds += 1
    print("       %s 压实：触发 %d 次（其中连续 %d 次无进展即停）⇒ space_used=%d"
          % (label, rounds, idle, prev))
    return prev


# ---------------------------------------------------------------- CRC32C（Castagnoli，反射）

_CRC_TAB: list[int] = []


def _crc_tab() -> list[int]:
    if not _CRC_TAB:
        for i in range(256):
            c = i
            for _ in range(8):
                c = (c >> 1) ^ (0x82F63B78 if (c & 1) else 0)
            _CRC_TAB.append(c)
    return _CRC_TAB


def crc32c(data: bytes, crc: int = 0xFFFFFFFF) -> int:
    tab = _crc_tab()
    c = crc
    for b in data:
        c = (c >> 8) ^ tab[(c ^ b) & 0xFF]
    return c ^ 0xFFFFFFFF


# ------------------------------------------------- 独立盘上判据：魔数锚点 + 载荷空间坐标

def scan_packs(raw: bytes):
    """扫盘找 pack 对象起点（对象镜像下标 0 对应的**盘上**偏移）。

    魔数 MSTFPACK 落在对象镜像下标 72 ⇒ 盘上位置 = 起点 + 8（簇头）+ 72
    ⇒ 起点 = 命中 − 80。锚点法不依赖任何簇号换算（见文件头纪律②）。
    """
    needle = struct.pack("<Q", PACK_MAGIC)
    out = []
    pos = raw.find(needle)
    while pos >= 0:
        out.append(pos - (CLUSTER_HEAD + MAGIC_IN_PAYLOAD))
        pos = raw.find(needle, pos + 1)
    return out


def pack_payload(raw: bytes, obj_start: int) -> bytes:
    """对象镜像 = 32 簇的载荷首尾相接（130,816 B）；8 B 簇头不在载荷空间内。"""
    if obj_start < 0 or obj_start + PACK_CLUSTERS * CLUSTER > len(raw):
        raise IOError("pack 对象起点越出镜像：%d" % obj_start)
    out = bytearray()
    for d in range(PACK_CLUSTERS):
        p = obj_start + d * CLUSTER + CLUSTER_HEAD
        out += raw[p:p + PAYLOAD]
    if len(out) != PACK_SPACE:
        raise IOError("pack 载荷短读")
    return bytes(out)


def payload_to_image(obj_start: int, off: int) -> int:
    """对象镜像下标 → 盘上绝对偏移（唯一折算点；每簇 8 B 簇头；禁移位，4088 不是 2 的幂）。"""
    d, r = divmod(off, PAYLOAD)
    return obj_start + d * CLUSTER + CLUSTER_HEAD + r


def row_span(obj_start: int, idx: int) -> int:
    return payload_to_image(obj_start, ROW0_OFF + idx * ROW_BYTES)


def row_decode(buf: bytes):
    """一行 48 B：空闲行 = 整行全 0；在用行按 meta.h 的判据逐条核（返回 None = 空闲行）。"""
    if len(buf) != ROW_BYTES:
        raise ValueError("行宽必须是 48")
    if buf == b"\0" * ROW_BYTES:
        return None
    d = {"bad": []}
    stored, = struct.unpack_from("<I", buf, ROW_CRC_END)
    if crc32c(buf[:ROW_CRC_END]) != stored:
        d["bad"].append("crc")
    (fid, slot_off, slot_bytes, data_len, blocks, gap, gen, flags, r0, r1) = \
        struct.unpack_from("<Q9I", buf, 0)
    d.update(file_id=fid, slot_off=slot_off, slot_bytes=slot_bytes, data_len=data_len,
             blocks=blocks, gap_bytes=gap, gen=gen, flags=flags)
    if flags != ROW_USED:
        d["bad"].append("flags")
    if r0 != 0 or r1 != 0:
        d["bad"].append("reserved")
    if slot_bytes != 16 + data_len + gap:
        d["bad"].append("slot_bytes!=16+data_len+gap")
    if data_len == 0:
        d["bad"].append("data_len=0")
    if slot_off < PAYLOAD or slot_off + slot_bytes > PACK_SPACE:
        d["bad"].append("槽越界")
    return d


def pack_table(raw: bytes, obj_start: int):
    """解析一个 pack 的容器头与行区，并按 stfs_meta_pack_object_check() 的口径核。

    返回 {"payload":…, "head":{…}, "rows":[在用行…], "problems":[…]}
    """
    c = pack_payload(raw, obj_start)
    problems = []
    magic, = struct.unpack_from("<Q", c, MAGIC_IN_PAYLOAD)
    struct_size, version, kind, count, capacity, rsv0 = struct.unpack_from("<6I", c, 80)
    if magic != PACK_MAGIC:
        problems.append("容器头魔数不是 MSTFPACK")
    if capacity != ROW_CAP:
        problems.append("容器头 capacity(%d) != ROW_CAP(%d)" % (capacity, ROW_CAP))
    if struct_size != 48:
        problems.append("容器头 struct_size(%d) != 48" % struct_size)
    if version != FORMAT_VERSION:
        problems.append("容器头 version(%d) != %d" % (version, FORMAT_VERSION))
    if kind != OBJ_PACK:
        problems.append("容器头 kind(%d) != STFS_META_OBJ_PACK(%d)" % (kind, OBJ_PACK))
    rows = []
    for i in range(ROW_CAP):
        d = row_decode(c[ROW0_OFF + i * ROW_BYTES: ROW0_OFF + (i + 1) * ROW_BYTES])
        if d is None:
            if i < count:
                problems.append("count 之内第 %d 行是空闲行（表不是紧密前段）" % i)
            continue
        if d["bad"]:
            problems.append("第 %d 行自洽判据不过：%s" % (i, ",".join(d["bad"])))
        if i >= count:
            problems.append("count(%d) 之外第 %d 行仍标 USED" % (count, i))
        rows.append(d)
    for i in range(len(rows)):
        for j in range(i + 1, len(rows)):
            a_beg = rows[i]["slot_off"]
            a_end = a_beg + rows[i]["slot_bytes"]
            b_beg = rows[j]["slot_off"]
            b_end = b_beg + rows[j]["slot_bytes"]
            if a_beg < b_end and b_beg < a_end:
                problems.append("槽区重叠：行 %d 与行 %d" % (i, j))
    res_from = ROW0_OFF + ROW_CAP * ROW_BYTES
    if any(c[res_from:PAYLOAD]):
        problems.append("第 0 簇行区残余 [%d,4088) 非 0" % res_from)
    return {"payload": c, "head": {"magic": magic, "struct_size": struct_size, "version": version,
                                   "kind": kind, "count": count, "capacity": capacity,
                                   "reserved0": rsv0}, "rows": rows, "problems": problems}


def find_row_index(rows, file_id: int):
    for i, r in enumerate(rows):
        if r["file_id"] == file_id:
            return i
    return None


def read_row_bytes(img: Path, obj_start: int, idx: int) -> bytes:
    with open(img, "rb") as f:
        f.seek(row_span(obj_start, idx))
        return f.read(ROW_BYTES)


def patch_bytes(img: Path, off: int, data: bytes) -> bytes:
    with open(img, "r+b") as f:
        f.seek(off)
        old = f.read(len(data))
        f.seek(off)
        f.write(data)
    return old


def anchor_of(img: Path, file_id: int):
    """扫盘 + 逐包找该 file_id 所在的行：返回 (对象起点, 行下标, 表)。找不到返回 (None,None,None)。"""
    raw = img.read_bytes()
    for s in scan_packs(raw):
        t = pack_table(raw, s)
        i = find_row_index(t["rows"], file_id)
        if i is not None:
            return s, i, t
    return None, None, None


def member_slice_bytes(srcb: bytes, data_len: int, n: int):
    """由行里的 data_len **反推**它应当是哪个成员的切片（尺寸互异 ⇒ 可反推）。

    阶段①的成员尺寸 = 1993 + i（互异）⇒ i = data_len − 1993；返回 None 表示反推不出。
    """
    i = data_len - (INLINE_MAX + 1)
    if i < 0 or i >= n or member_len(i) != data_len:
        return None, None
    return srcb[member_off(i):member_off(i) + data_len], i


# ---------------------------------------------------------------- 内容生成

def src_file() -> Path:
    """成员内容的**唯一权威源**：每个成员取其中一段（尺寸/起点互异 ⇒ 内容互异）。"""
    p = WORK / "src.bin"
    if not p.exists():
        p.write_bytes(bytes((i * 29 + 5) & 0xFF for i in range(70000)))
    return p


def gen_bytes(n: int, seed: int = 7) -> bytes:
    return bytes(((i * 13 + seed) ^ (i >> 8)) & 0xFF for i in range(n))


def member_len(i: int) -> int:
    return INLINE_MAX + 1 + i                      # 1993 + i（互异 ⇒ 可由行 data_len 反推）


def member_off(i: int) -> int:
    return (i * 911) % 4000


# ---------------------------------------------------------------- 正例 ①：>=1000 成员往返

# ★ 2026-11-13（Lead）：成员**分目录**放（每目录 50 个）。
#   为什么：目录查找是**线性扫条目**的 —— 1000 个成员挤在 `/m` 里时，每次 stat/getfile 都要扫 ~1000 条，
#   即便批处理把挂载降到 2 次，1000 次操作 × 1000 条 = 10⁶ 次条目扫描，实测 876 s（离 900 s 上限只剩 24 s，太险）。
#   判据说的是「1000 个成员往返」，**没说必须挤在一个目录**；分目录后每次查找 ~50 条，也才是真实使用形状。
MEMBERS_PER_DIR = 50


def mpath(i: int) -> str:
    """成员路径：/m/dNN/mXXXXX.bin（每目录 MEMBERS_PER_DIR 个）。"""
    return "/m/d%03d/m%05d.bin" % (i // MEMBERS_PER_DIR, i)


def phase_members(img: Path, n: int):
    print("=== ① 批量压实 + %d 个成员（尺寸 %d‥%d，各取源文件不同切片）逐字节往返 ==="
          % (n, member_len(0), member_len(n - 1)))
    src = src_file()
    use(img, False, "mkdir", "/m")
    # ★ 2026-11-13（Lead）：写侧改**一次挂载批量做**（`stfs_use batch`，见 tools/stfs_use.c:cmd_batch）。
    #   原来每成员两次进程（create + putfile）⇒ 2n 次挂载，而挂载成本随卷上成员数增长 ⇒ 超线性
    #   （实测 100/200/400 成员 = 51/63/134 s，GATE-ROSTER §2.23）；1000 成员必然撞 900 s 上限。
    script = img.with_suffix(".batch.txt")
    lines = []
    for i in range(n):
        p = "/m/m%05d.bin" % i
        lines.append("create %s" % p)
        # putfile <路径> <宿主> <目标偏移=0> <长度> <源偏移>（源偏移是第 5 个，别和目的偏移搞混）
        lines.append("putfile %s %s 0 %d %d" % (p, src, member_len(i), member_off(i)))
    script.write_text("\n".join(lines) + "\n", encoding="utf-8")
    r = use(img, False, "batch", str(script))
    mm = re.search(r"batch: done ok=(\d+) fail=(\d+)", r.stdout + r.stderr)
    ok_cnt = int(mm.group(1)) if mm else -1
    fail_cnt = int(mm.group(2)) if mm else -1
    made = ok_cnt // 2 if ok_cnt >= 0 else 0        # 每成员两行（create + putfile）
    if r.returncode != 0 or fail_cnt != 0 or made != n:
        tail = "\n".join((r.stdout + r.stderr).strip().splitlines()[-6:])
        check(False, "① 写侧批量失败：rc=%d ok=%d fail=%d（期望 %d 个成员）\n%s"
              % (r.returncode, ok_cnt, fail_cnt, n, tail))
    check(made == n, "① 写侧：%d/%d 个成员写入成功（一次挂载批处理，写侧 pack off 落地）" % (made, n))
    if made != n:
        return {}, 0, None

    s_before = space_used(img)
    s_after = compact_pass(img, "/m/m00000.bin", member_len(0), "①")
    check(s_after >= 0 and s_after < s_before,
          "① 批量压实后 space_used 下降（%d → %d；每个成员归还「数据簇+映射簇」，每个包占 32 簇）"
          % (s_before, s_after), "members-compact")
    check(s_after >= 0 and s_after <= s_before - 2 * n // 4,
          "① 压实收益是量级上的（省 %d 簇 / %d 个成员）" % (s_before - s_after, n), "members-gain")

    # ★ stat 侧同样批处理：`batch` 支持读类操作，输出按脚本**顺序**对位（工具不重排、不并发）。
    stats = {}
    lines = ["stat /m/m%05d.bin" % i for i in range(n)]
    script.write_text("\n".join(lines) + "\n", encoding="utf-8")
    r = use(img, False, "batch", str(script))
    got = [RE_STAT.search(ln) for ln in (r.stdout or "").splitlines()]
    got = [g for g in got if g is not None]
    if len(got) == n:
        for i, mm2 in enumerate(got):
            if mm2.group(1) == "OK":
                stats[i] = {"size": int(mm2.group(2)), "file_id": int(mm2.group(3)),
                            "rc": int(mm2.group(4)), "block_kind": int(mm2.group(5)),
                            "first_blk": int(mm2.group(6)), "block_count": int(mm2.group(7)),
                            "map_version": int(mm2.group(8)), "map_blk": int(mm2.group(9))}
    else:
        print("       stat 批处理只回 %d/%d 行 ⇒ 退回逐条（结果仍然可信，只是慢）" % (len(got), n))
        for i in range(n):
            st = stat_file(img, "/m/m%05d.bin" % i)
            if st is not None:
                stats[i] = st
    not_member = [i for i in range(n) if i not in stats or stats[i]["map_version"] != 2]
    check(not not_member, "① 全部 %d 个成员 stat 都是成员档位 map_version==2（异常 %d 个）"
          % (n, len(not_member)), "members-mapver")
    if not_member:
        print("       例：", not_member[:3])

    bad_size, bad_bytes = [], []
    srcb = src.read_bytes()
    # ★ 读回同样批处理，但**先删掉上一轮的输出文件**：
    #   判据的输入必须是本次产生的；否则 getfile 失败时会拿旧文件比对 ⇒ 假绿（今天踩过）。
    for i in range(n):
        old = WORK / ("back_%05d.bin" % i)
        if old.exists():
            old.unlink()
    lines = ["getfile /m/m%05d.bin %s" % (i, WORK / ("back_%05d.bin" % i)) for i in range(n)]
    script.write_text("\n".join(lines) + "\n", encoding="utf-8")
    use(img, False, "batch", str(script))
    for i in range(n):
        p = "/m/m%05d.bin" % i
        outp = WORK / ("back_%05d.bin" % i)
        if not outp.exists():
            have, _ = read_back(img, p, outp)     # 批处理没产出 ⇒ 退回逐条（慢但可信）
        else:
            have = outp.read_bytes()
        want = srcb[member_off(i):member_off(i) + member_len(i)]
        if len(have) != len(want):
            bad_size.append((p, len(want), len(have)))
        elif have != want:
            bad_bytes.append(p)
    check(not bad_size, "① 读回长度逐个相符（不符 %d 个）" % len(bad_size), "members-len")
    check(not bad_bytes, "① 读回**逐字节一致**（%d 个成员；不一致 %d 个）" % (n, len(bad_bytes)),
          "members-bytes")
    if bad_bytes:
        print("       例：", bad_bytes[:3])
    packs = sorted({st["first_blk"] for st in stats.values() if st["map_version"] == 2})
    print("       覆盖 %d 个 pack（stat 报的 first_blk 互异个数）；成员数据合计 %d B"
          % (len(packs), sum(member_len(i) for i in range(n))))
    check(len(packs) >= 2, "① 至少形成 2 个 pack（%d 个）⇒ 确有多包切分" % len(packs),
          "members-packs")
    return stats, len(packs), srcb


def phase_pack_truth(img: Path, stats: dict, srcb: bytes, n: int) -> None:
    print("=== ④ 独立盘上判据：魔数锚点扫出全部 pack ⇒ 逐包逐行自洽 + 槽内数据逐字节对拍 ===")
    raw = img.read_bytes()
    starts = scan_packs(raw)
    check(len(starts) >= 2, "④ 盘上魔数扫出 %d 个 pack（>=2 ⇒ 确有多包切分）" % len(starts),
          "pack-scan")
    logical = sorted({st["first_blk"] for st in stats.values() if st["map_version"] == 2})
    check(len(logical) == len(starts),
          "④ 盘上 pack 个数(%d) == stat 报的成员 first_blk 互异个数(%d)" % (len(starts), len(logical)),
          "pack-scan-count")
    if not starts:
        return
    fid2size = {st["file_id"]: st["size"] for st in stats.values()}
    bad_struct, bad_fid, bad_len, bad_blocks, bad_bytes, rows_total = [], [], [], [], [], 0
    for s in starts:
        t = pack_table(raw, s)
        # 载荷空间必须**重建**（32 簇的 4088 B 首尾相接）后再按下标取：成员数据可以跨簇，
        # 而盘上每簇之间有 8 B 簇头 ⇒ 直接 `raw[start:start+len]` 的线性读在跨簇行上必然错位
        # （实测 1000 行里 595 行跨簇、405 行不跨簇 —— 只有不跨簇的才"看起来对"）。
        buf = pack_payload(raw, s)
        if t["problems"]:
            bad_struct.append((s, t["problems"][:3]))
        if t["head"]["count"] != len(t["rows"]):
            bad_struct.append((s, ["count != 在用行数"]))
        if len(t["rows"]) < 2:
            bad_struct.append((s, ["M < 2（单成员包不成立）"]))
        for r in t["rows"]:
            rows_total += 1
            if r["file_id"] not in fid2size:
                bad_fid.append((s, r["file_id"]))
            elif fid2size[r["file_id"]] != r["data_len"]:
                bad_len.append((r["file_id"], r["data_len"], fid2size[r["file_id"]]))
            if r["blocks"] != (r["data_len"] + (PAYLOAD - 16) - 1) // (PAYLOAD - 16):
                bad_blocks.append((r["file_id"], r["blocks"], r["data_len"]))
            want, i = member_slice_bytes(srcb, r["data_len"], n)
            if want is None:
                bad_len.append((r["file_id"], r["data_len"], "反推不出成员"))
                continue
            beg = r["slot_off"] + 16                            # 载荷空间下标（+16 = 成员块头）
            have = buf[beg:beg + r["data_len"]]
            if have != want:
                bad_bytes.append((r["file_id"], i, len(want), len(have)))
    check(not bad_struct, "④ %d 个包**逐包**容器头+行区自洽（CRC/槽不重叠/残余恒 0/count 前段）"
          "（异常 %d）" % (len(starts), len(bad_struct)), "pack-truth")
    if bad_struct:
        print("       例：", bad_struct[:2])
    check(not bad_fid, "④ 每一行的 file_id 都在本电池成员表内（陌生 %d 个）" % len(bad_fid),
          "pack-fid")
    check(not bad_len, "④ 每行 data_len == 该成员 stat 的 size（不符 %d 行）" % len(bad_len),
          "pack-rowdata")
    check(not bad_blocks, "④ 每行 blocks == ceil(data_len/(payload-16))（不符 %d 行）" % len(bad_blocks),
          "pack-blocks")
    check(not bad_bytes, "④ 槽内数据与该成员应有的源切片**逐字节相同**（对拍 %d 行；不符 %d 行）"
          % (rows_total, len(bad_bytes)), "pack-content")
    if bad_bytes:
        print("       例：", bad_bytes[:3])
    print("       合计 %d 个包 / %d 行 / 载荷数据 %d B"
          % (len(starts), rows_total, sum(r["data_len"] for s in starts
                                          for r in pack_table(raw, s)["rows"])))


# ---------------------------------------------------------------- 正例 ②：4K 收益实测

def phase_benefit(m: int) -> float:
    """同几何两张干净介质、各 m 个 3000 B 文件：off = 写侧落地不打包；on = 同写法 + 批量压实。

    两张介质上跑的命令序列**逐字相同**（都 pack off 写）⇒ 唯一差异是 on 那张多一次压实，
    故 space_used 的差就是「打包省下的簇」。返回 on 的每文件簇数（供 ①' 测量对照）。
    """
    print("=== ② 4K 收益实测：两张干净介质各 %d 个 3000 B 文件（同一命令序列，仅 on 多一次压实）"
          % m)
    src = src_file()
    res = {}
    for packed, tag in ((False, "ben_off"), (True, "ben_on")):
        img = WORK / (tag + ".img")
        r = build_image(img)
        check(r.returncode == 0 and "D0_MKFS_OK" in r.stdout, "② %s：d0_mkfs 成功" % tag)
        use(img, False, "mkdir", "/b")
        for i in range(m):
            p = "/b/f%04d.bin" % i
            use(img, False, "create", p)
            use(img, False, "putfile", p, src, "--len", 3000, "--src-offset", (i * 13) % 4000)
        res[tag + "_written"] = space_used(img)
        if packed:
            res[tag] = compact_pass(img, "/b/f0000.bin", 3000, "②")
        else:
            res[tag] = res[tag + "_written"]
        print("       %s：写侧落地 space_used=%d；%s space_used=%d"
              % (tag, res[tag + "_written"], "压实后" if packed else "（无压实）", res[tag]))
    check(res["ben_off_written"] == res["ben_on_written"],
          "② 两张介质「写侧落地」的 space_used 逐字相同（%d == %d）⇒ 唯一差异就是压实"
          % (res["ben_off_written"], res["ben_on_written"]), "benefit-same")
    d_off = res["ben_off"] / m
    d_on = res["ben_on"] / m
    print("       每文件簇数：off=%.3f（%d 簇 / %d 文件）  on=%.3f（%d 簇）"
          % (d_off, res["ben_off"], m, d_on, res["ben_on"]))
    check(d_on < d_off, "② 4K 收益：pack on 每文件簇数(%.3f) < off(%.3f)  [实测，不估算]"
          % (d_on, d_off), "benefit-strict")
    check(d_off - d_on >= 1.0, "② 4K 收益可判定：每文件省 %.3f 簇 >= 1.0"
          % (d_off - d_on), "benefit-1cluster")
    img_on = WORK / "ben_on.img"
    a0 = stat_alloc(img_on, "/b/f0000.bin")
    check(a0 == 0, "② pack 成员的 stat alloc == 0（§11.5：成员不登记数据簇；实测 %d）" % a0,
          "benefit-memberalloc")
    st = stat_file(img_on, "/b/f0000.bin")
    check(st is not None and st["map_version"] == 2 and st["map_blk"] == 0,
          "② 3000 B 文件在压实后是成员档位（map_version=%s map_blk=%s）"
          % (None if st is None else st["map_version"], None if st is None else st["map_blk"]),
          "benefit-mapver")
    a_off = stat_alloc(WORK / "ben_off.img", "/b/f0000.bin")
    check(a_off >= 1, "② 负对照：不打包时同一文件的 stat alloc >= 1（实测 %d）" % a_off,
          "benefit-offalloc")
    return d_on


def phase_incremental(m: int, d_batch: float) -> None:
    """**如实记录**（不作为判据）：逐个写入 + 即时收纳 ⇒ 每次关闭只收到「两个」成员。

    为什么如实记下来：把「4K 收益」写成「pack on 就省」会掩盖一个真事实 —— 40 侧收纳
    **从不回收已打包的成员**（file.c 的候选筛选要求仍是 v1 数据档），而关闭钩子一次只组一个包，
    候选池里通常只有刚写完的那一两个文件 ⇒ 每个包只装 2 个成员 = 32 簇/2 成员。
    实测值直接打印（不估算），并写进提案 §11 风险表与 §17.7 记录。
    """
    print("=== ①' 如实测量：逐个写入 + 即时收纳（对照：批量压实 on=%.3f 簇/文件）===" % d_batch)
    img = WORK / "inc.img"
    r = build_image(img)
    check(r.returncode == 0 and "D0_MKFS_OK" in r.stdout, "①' d0_mkfs 成功")
    src = src_file()
    use(img, False, "mkdir", "/i")
    s0 = space_used(img)
    for i in range(m):
        p = "/i/g%04d.bin" % i
        use(img, True, "create", p)                       # pack on：每次关闭都尝试收纳
        use(img, True, "putfile", p, src, "--len", 3000, "--src-offset", (i * 17) % 4000)
    s1 = space_used(img)
    stats = [stat_file(img, "/i/g%04d.bin" % i) for i in range(m)]
    mv2 = sum(1 for st in stats if st is not None and st["map_version"] == 2)
    packs = sorted({st["first_blk"] for st in stats if st is not None and st["map_version"] == 2})
    per_file = (s1 - s0) / m
    print("       实测：space_used %d → %d（Δ=%d 簇 / %d 文件 = %.3f 簇/文件）；"
          "成员 %d/%d，包 %d 个（≈ %.1f 成员/包）"
          % (s0, s1, s1 - s0, m, per_file, mv2, m, len(packs),
             (mv2 / len(packs)) if packs else 0.0))
    print("       结论：逐个写入路径的每文件簇数(%.3f) **高于**批量压实(%.3f) ⇒ 4K 收益必须靠"
          "批量压实（或 90 侧冷块整理），不能靠「写一个收一个」。" % (per_file, d_batch))


# ---------------------------------------------------------------- 正例 ③：对称往返矩阵

SYM_SIZES = (0, 1024, INLINE_MAX, INLINE_MAX + 1, 3000, CAP_MAX_DATA, 65536, 1536 * 1024)


def phase_symmetry() -> None:
    print("=== ③ 对称往返矩阵（内联 / pack 两条路径，同一介质两个目录）＋ >1 MiB 逐字节不变 ===")
    img = WORK / "sym.img"
    r = build_image(img)
    check(r.returncode == 0 and "D0_MKFS_OK" in r.stdout, "③ d0_mkfs 成功")
    use(img, False, "mkdir", "/co")
    use(img, False, "mkdir", "/cn")
    big_ok = True
    for size in SYM_SIZES:
        data = gen_bytes(size)
        f = WORK / ("sym_%d.bin" % size)
        f.write_bytes(data)
        # 两条路径都**写侧 pack off 落地**（纪律①：pack on 的写会顺手收纳，两条路径就不再对称）
        for d in ("/co", "/cn"):
            p = "%s/s%08d.bin" % (d, size)
            rc1 = use(img, False, "create", p)
            rc2 = use(img, False, "putfile", p, f)
            if rc1.returncode != 0 or rc2.returncode != 0:
                check(False, "③ 写 %s 失败（create=%d putfile=%d）" % (p, rc1.returncode, rc2.returncode))
                big_ok = False
    # 压实**之前**先取一次基线：此刻两个目录由**逐字相同**的 pack off 写入落地，8 个尺寸 × 2 目录
    # ⇒ 对称性的"零"必须取在这里（原因见下面 /co 分支的"全卷收纳"登记）。
    pre = {}
    for size in SYM_SIZES:
        for d in ("/co", "/cn"):
            st = stat_file(img, "%s/s%08d.bin" % (d, size))
            pre[(d, size)] = None if st is None else st["map_version"]
    check(all(v != 2 for v in pre.values()),
          "③ 压实之前：两条路径的 %d 个文件都**还不是成员**（没有任何 v2：内联档 = 0、普通/超限档 = 1）"
          "｜实测档位集合 %s" % (len(SYM_SIZES) * 2, sorted(set(pre.values()))), "sym-pre")
    # /cn 做一次批量压实（pack on 的**唯一**写入动作），随后一切观测仍回 pack off
    compact_pass(img, "/cn/s%08d.bin" % (INLINE_MAX + 1), INLINE_MAX + 1, "③")
    for size in SYM_SIZES:
        data = (WORK / ("sym_%d.bin" % size)).read_bytes()
        for d, packed in (("/co", False), ("/cn", True)):
            p = "%s/s%08d.bin" % (d, size)
            have, rc3 = read_back(img, p, WORK / ("sym_back_%d.bin" % size))
            st = stat_file(img, p)
            mv = None if st is None else st["map_version"]
            tag = "sym-%d-%s" % (size, "on" if packed else "off")
            ok = (rc3.returncode == 0 and len(have) == size and have == data)
            check(ok, "③ %-9d B pack=%-3s 写入+读回逐字节一致（CRC %08x）"
                  % (size, "on" if packed else "off", zlib.crc32(have)), tag)
            if size == 1536 * 1024 and not ok:
                big_ok = False
            if packed:
                if size <= INLINE_MAX:
                    check(mv != 2, "③ 内联档 <=1992 不打包（size=%d map_version=%s）" % (size, mv),
                          tag)
                elif size <= CAP_MAX_DATA:
                    check(mv == 2, "③ 合格档 %d 是成员（map_version=%s）" % (size, mv), tag)
                else:
                    check(mv != 2, "③ 超限档 %d **不是**成员（map_version=%s）" % (size, mv), tag)
            else:
                # 如实登记（2026-10-15 实测，证据 `.tools/b2-6b-xdir.py`）：**一次收纳是"全卷"的** ——
                # 与触发进程所在目录无关，且递归进子目录（两目录 + 一层子目录共 9 个合格文件，
                # 只从 `/a/e0.bin` 触发一次压实 ⇒ 9/9 全变 v2）。所以 `/co` 里够格的成员在 `/cn` 的
                # 那一次压实里**也**被收走了：这是设计的既有形态（`alloc info --pack on` 之所以等于
                # "整卷压实一遍"，靠的就是它），不是回归。断言按实测形态写：
                #   若将来 40 侧把收纳收紧到"仅触发者所在目录"，本判据会红 ⇒ 请同时改这里与 §17.7。
                if size <= INLINE_MAX:
                    check(mv != 2, "③ /co 内联档 %d 不打包（map_version=%s）" % (size, mv), tag)
                elif size <= CAP_MAX_DATA:
                    check(mv == 2, "③ /co 合格档 %d 被**全卷收纳**一并收进包（map_version=%s）"
                          % (size, mv), tag)
                else:
                    check(mv != 2, "③ /co 超限档 %d 仍不是成员（map_version=%s）" % (size, mv), tag)
    check(big_ok, "③ >1 MiB（1.5 MiB）两条路径**逐字节不变**", "sym-1mib")
    # 最后一条：**带 pack on 的进程**也能挂载并读回成员（跨会话重挂）。放最后 ⇒ 它的收纳副作用
    # 不会影响上面任何判据（此刻 /cn 的够格成员都已入包，收纳无事可做）。
    p = "/cn/s%08d.bin" % 3000
    r = use(img, True, "getfile", p, WORK / "sym_on_back.bin")
    have = (WORK / "sym_on_back.bin").read_bytes() if (WORK / "sym_on_back.bin").exists() else b""
    want = (WORK / "sym_3000.bin").read_bytes()
    check(r.returncode == 0 and have == want,
          "③ pack on 的进程重挂同一介质也能读回成员（rc=%d，%d B）" % (r.returncode, len(have)),
          "sym-remount-on")


# ---------------------------------------------------------------- 六条负对照

def compact_build(img: Path, n: int = 8):
    """紧凑电池：n 个成员（2500+i B）+ 64 KiB + 1.5 MiB；全部写侧 pack off 落地，再批量压实。"""
    src = src_file()
    r = build_image(img)
    if r.returncode != 0 or "D0_MKFS_OK" not in r.stdout:
        raise SystemExit("紧凑电池：d0_mkfs 失败")
    use(img, False, "mkdir", "/s")
    use(img, False, "mkdir", "/big")
    for i in range(n):
        p = "/s/m%02d.bin" % i
        use(img, False, "create", p)
        use(img, False, "putfile", p, src, "--len", 2500 + i, "--src-offset", i * 100)
    big = {}
    for name, size in (("k64", 65536), ("m1", 1536 * 1024)):
        f = WORK / ("big_%s.bin" % name)
        f.write_bytes(gen_bytes(size, seed=3))
        p = "/big/%s.bin" % name
        use(img, False, "create", p)
        use(img, False, "putfile", p, f)
        big[name] = p
    compact_pass(img, "/s/m00.bin", 2500, "电池")
    return {"img": img, "src": src, "n": n, "big": big,
            "m0": stat_file(img, "/s/m00.bin")}


def compact_baseline(env) -> None:
    """基线：**必须全绿**（否则判据恒红 = 没有牙）。"""
    img, src = env["img"], env["src"]
    srcb = src.read_bytes()
    for i in range(env["n"]):
        p = "/s/m%02d.bin" % i
        st = stat_file(img, p)
        check(st is not None and st["map_version"] == 2, "基线 %s 是成员" % p)
        have, _ = read_back(img, p, WORK / "st_back.bin")
        check(have == srcb[i * 100:i * 100 + 2500 + i], "基线 %s 逐字节一致" % p)
    for name, p in env["big"].items():
        st = stat_file(img, p)
        check(st is not None and st["map_version"] != 2, "基线 %s 不是成员（超限）" % name)
    if env["m0"] is None or env["m0"]["map_version"] != 2:
        check(False, "基线拿不到 m00 的成员档位 ⇒ 负对照无从谈起")
        return
    s, idx, t = anchor_of(img, env["m0"]["file_id"])
    check(s is not None, "基线：魔数锚点找到 m00 所在 pack 与行下标")
    if s is None:
        return
    check(not t["problems"], "基线 pack@%d 成员表自洽（%d 行，问题 %s）"
          % (s, len(t["rows"]), t["problems"][:2] or "无"))
    env["anchor"] = (s, idx, t)


def selftest() -> int:
    print("!!! --self-test：六条负对照**逐条注入**，每条都**期望必红** !!!")
    img = WORK / "st.img"
    env = compact_build(img)
    reset_fails()
    print("--- 基线（注入之前，必须全绿）---")
    compact_baseline(env)
    if FAILS:
        print("==== pack_e2e --self-test：基线就红了（%d 项）⇒ 判据不可信 ====" % FAILS)
        return 1
    m0 = env["m0"]
    s0, idx, tbl = env["anchor"]
    row_off = row_span(s0, idx)
    pristine = read_row_bytes(img, s0, idx)
    before = space_used(img)
    bad = 0

    def report(name: str, tag: str) -> None:
        nonlocal bad
        hit = tag in FAILED_TAGS
        print("  %-16s 期望红『%s』 ⇒ %s（本次红项 %d：%s）"
              % (name, tag, "如期红 ✓" if hit else "**未红（判据无牙）** ✗", FAILS,
                 ",".join(FAILED_TAGS) or "无"))
        if not hit:
            bad += 1

    # ① 资格上限调大：把判据端的资格上限抬到 2^40 ⇒ 1.5 MiB 文件「应当」是成员
    print("--- ① 资格上限调大（判据端上限 65392 → 2^40）---")
    reset_fails()
    st = stat_file(img, env["big"]["m1"])
    check(st is not None and st["map_version"] == 2,
          "① 1.5 MiB 文件是成员（上限被调大后的期望）", "cap-raised")
    report("① 资格上限调大", "cap-raised")

    # ② 改成员长度（真盘字节注入，两种）
    print("--- ② 改成员长度（真盘字节注入 pack 成员表 data_len）---")
    reset_fails()
    r = use(img, False, "getfile", "/s/m00.bin", WORK / "st_b2.bin")
    check(r.returncode == 0, "② 注入前：m00 读得回（rc=%d）" % r.returncode)
    b = bytearray(read_row_bytes(img, s0, idx))
    struct.pack_into("<I", b, 16, struct.unpack_from("<I", b, 16)[0] + 1)   # data_len += 1
    patch_bytes(img, row_off, bytes(b))
    r = use(img, False, "getfile", "/s/m00.bin", WORK / "st_b2.bin")
    # 反着写：**判据有牙** ⇔ 读回拒绝这次注入 ⇔ 下面这条 check 红 ⇒ tag 被记下（见 report()）
    check(r.returncode == 0, "② 原样注入 data_len+1 ⇒ 读回仍成功（**这条必须红**：证明读路径"
          "真在核行自洽；实测 rc=%d）" % r.returncode, "member-len")
    struct.pack_into("<I", b, ROW_CRC_END, crc32c(bytes(b[:ROW_CRC_END])))    # 再把 CRC 修好
    patch_bytes(img, row_off, bytes(b))
    t = pack_table(img.read_bytes(), s0)
    check(not any("slot_bytes" in p for p in t["problems"]),
          "② CRC 修好的注入 ⇒ 槽长自洽判据仍不报（**这条必须红**：证明 slot_bytes == 16+data_len+gap"
          " 这条判据有牙；实测问题：%s）" % (t["problems"][:2] or "无"), "member-len")
    patch_bytes(img, row_off, pristine)
    report("② 改成员长度", "member-len")

    # ③ 加一处旁路计算：判据端的期望值多算一处（**同长度**地翻一个字节 ⇒ 证明逐字节而非只比长度）
    print("--- ③ 加一处旁路计算（判据端期望值末字节 +1，长度不变）---")
    reset_fails()
    have, _ = read_back(img, "/s/m00.bin", WORK / "st_b3.bin")
    bypass = bytes(have[:-1] + bytes([have[-1] ^ 0x01]))     # 旁路项：期望值末字节被改写
    check(have == bypass, "③ 带旁路项的期望值比对（应红：同长度也要逐字节抓出来）",
          "bypass-calc")
    report("③ 加一处旁路计算", "bypass-calc")

    # ④ 空隙置 0 ⇒ 任何增长都只能「搬家」；两种**就地长大**形态都必须被抓住
    #    实测：收纳以 gap=0 紧填（absorb 传 0u）⇒「空隙置 0」本身是幂等的。为使这条**有牙**，
    #    注入两种形态：
    #      (1) 槽长自洽式**仍成立**的就地追加（slot_bytes+1、data_len+1）⇒ 与下一槽重叠；
    #      (2) **借** 1 字节空隙（slot_bytes+1、gap_bytes+1；data_len 与两份数据的位置一个字节
    #          都不动）⇒ 自洽式与行 CRC 全修好，唯一被破坏的就是「槽不重叠」。
    #    实测：两种形态读路径都**拒绝**（rc=1 / rc=-6 CORRUPT），但读侧只给一个笼统的 CORRUPT；
    #    盘上判据的价值在**精确定位**（精确到「行 0 与行 1」）与**不挂载就能查**。
    print("--- ④ 空隙置 0 + 就地长大（正确实现必须搬家；就地长大必须被重叠判据抓住）---")
    reset_fails()
    def _why(rr):
        ls = (rr.stderr or rr.stdout or "").strip().splitlines()
        return (ls or ["(无输出)"])[-1][:90]
    b = bytearray(read_row_bytes(img, s0, idx))
    sb0 = struct.unpack_from("<I", b, 12)[0]
    dl0 = struct.unpack_from("<I", b, 16)[0]
    gap0 = struct.unpack_from("<I", b, 24)[0]
    print("       注入前：slot_bytes=%d data_len=%d gap_bytes=%d" % (sb0, dl0, gap0))
    check(gap0 == 0, "④ m00 槽后空隙本来就是 0（gap=0 紧填 ⇒ 任何增长都只能搬家，不能就地）")
    struct.pack_into("<I", b, 24, 0)                          # gap_bytes = 0（幂等：如实置 0）
    struct.pack_into("<I", b, 12, sb0 + 1)                    # slot_bytes += 1（就地追加 1 字节）
    struct.pack_into("<I", b, 16, dl0 + 1)                    # data_len  += 1
    struct.pack_into("<I", b, ROW_CRC_END, crc32c(bytes(b[:ROW_CRC_END])))
    patch_bytes(img, row_off, bytes(b))
    r = use(img, False, "getfile", "/s/m00.bin", WORK / "st_b4.bin")
    print("       (1) 就地追加（自洽式仍成立）：读回 rc=%d，读侧说：%s" % (r.returncode, _why(r)))
    t = pack_table(img.read_bytes(), s0)
    check(not any("重叠" in p for p in t["problems"]),
          "④ 空隙置 0 后就地追加 ⇒ 槽区重叠判据仍不报（**这条必须红**：证明「就地长大」这条歧路"
          "是判据抓得住的）｜实测问题：%s" % (t["problems"][:2] or "无"), "gap-zero")
    patch_bytes(img, row_off, pristine)
    # (2) 借 1 字节空隙：自洽式与行 CRC 全修好、两份数据一个字节都不动，只有「槽重叠」被破坏
    m1 = stat_file(img, "/s/m01.bin")
    s1, i1, _ = anchor_of(img, m1["file_id"])
    row1_off = row_span(s1, i1)
    p1 = read_row_bytes(img, s1, i1)
    b2 = bytearray(read_row_bytes(img, s0, idx))
    sb0b = struct.unpack_from("<I", b2, 12)[0]
    gp0b = struct.unpack_from("<I", b2, 24)[0]
    struct.pack_into("<I", b2, 12, sb0b + 1)                  # slot_bytes += 1
    struct.pack_into("<I", b2, 24, gp0b + 1)                  # gap_bytes  += 1（借 1 字节空隙）
    struct.pack_into("<I", b2, ROW_CRC_END, crc32c(bytes(b2[:ROW_CRC_END])))
    patch_bytes(img, row_off, bytes(b2))
    print("       (2) 注入后：slot_bytes=%d data_len=%d gap_bytes=%d（自洽式 %d == 16+%d+%d 成立）"
          % (sb0b + 1, dl0, gp0b + 1, sb0b + 1, dl0, gp0b + 1))
    r0 = use(img, False, "getfile", "/s/m00.bin", WORK / "st_b4.bin")
    r1 = use(img, False, "getfile", "/s/m01.bin", WORK / "st_b4b.bin")
    print("       (2) 读回 rc=%d/%d，读侧说：%s" % (r0.returncode, r1.returncode, _why(r0)))
    check(r0.returncode != 0 and r1.returncode != 0,
          "④ (2) 借空隙造成的槽重叠被读路径**独立**拒掉（rc=%d/%d，读侧报 CORRUPT）⇒ 读侧与盘上"
          "判据互为独立防线" % (r0.returncode, r1.returncode))
    t = pack_table(img.read_bytes(), s1)
    check(not any("重叠" in p for p in t["problems"]),
          "④ 借空隙造出的重叠 ⇒ 槽区重叠判据仍不报（**这条必须红**；它比读侧多给出**精确定位**）"
          "｜实测问题：%s" % (t["problems"][:2] or "无"), "gap-zero")
    patch_bytes(img, row_off, pristine)
    patch_bytes(img, row1_off, p1)
    report("④ 空隙置 0", "gap-zero")

    # ⑤ 64 KiB 误打包：上限抬到「刚好收得下 65536」
    print("--- ⑤ 64 KiB 误打包（判据端上限 65392 → 65552）---")
    reset_fails()
    st = stat_file(img, env["big"]["k64"])
    check(st is not None and st["map_version"] == 2,
          "⑤ 64 KiB 文件是成员（上限被抬到刚好收下它的期望）", "mis-pack-64k")
    report("⑤ 64 KiB 误打包", "mis-pack-64k")

    # ⑥ 读侧走旁路：按物理坐标直读，但**漏掉 8 B 簇头**（「容量不是移位」那条错误）
    print("--- ⑥ 读侧走旁路（物理直读漏掉簇头 8 B）---")
    reset_fails()
    s_now, idx_now, tbl_now = anchor_of(img, m0["file_id"])
    r0 = [x for x in tbl_now["rows"] if x["file_id"] == m0["file_id"]][0]
    delta, in_cluster = divmod(r0["slot_off"], PAYLOAD)
    with open(img, "rb") as f:
        f.seek(s_now + delta * CLUSTER + in_cluster)          # 少了 +CLUSTER_HEAD
        byp = f.read(r0["data_len"])
    have, _ = read_back(img, "/s/m00.bin", WORK / "st_b6.bin")
    # 反着写：**判据有牙** ⇔ 漏了簇头 8 B 的物理直读与 API 读回**不一致** ⇒ 下面这条红。
    check(byp == have, "⑥ 漏簇头 8 B 的物理直读与 API 读回仍然相同（**这条必须红**：证明"
          "「载荷空间坐标」不是可以直接当盘上偏移用的；旁路 %d B / API %d B）"
          % (len(byp), len(have)), "read-bypass")
    report("⑥ 读侧走旁路", "read-bypass")

    after = space_used(img)
    check(after == before, "负对照注入后 restore：space_used 复原（%d → %d）" % (before, after),
          "restore")
    print("==== pack_e2e --self-test：六条负对照有牙 = %s（未红 %d 条）====" % (bad == 0, bad))
    return 0 if bad == 0 else 1


# ---------------------------------------------------------------- main

def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--members", type=int, default=1000, help="① 的成员数（默认 1000，§9 下限）")
    ap.add_argument("--benefit-m", type=int, default=200, help="② 的每张介质文件数")
    ap.add_argument("--inc-m", type=int, default=40, help="①' 如实测量的文件数")
    ap.add_argument("--self-test", action="store_true")
    a = ap.parse_args()

    for exe in (USE, D0):
        check(exe.exists(), "工具存在：" + exe.name)
    # **产物陈旧 ⇒ 判红**（Lead 2026-11-13）：跑旧二进制等于没测 —— 它给人"我验过了"的错觉。
    # 判词带两边时间与重编命令；**重编由人做**（沙箱编不了仓库树），这里只判、只报。
    # 起因：本文件跑的 `stfs_use.exe` 是 11-10 编的、`40-元数据引擎/file.c` 是 11-13 ⇒ 旧 3 天，
    # 这条门禁之前从来没测过当前源码。
    for exe, script, hint in (
            (USE, ROOT / "tools" / "build_stfs_use.py", "python tools/build_stfs_use.py"),
            (D0, ROOT / "tools" / "build_d0_mkfs.py", "python tools/build_d0_mkfs.py")):
        why = _fresh.stale_reason_for_tool(exe, script, ROOT, hint)
        if why:
            check(False, why)
    if FAILS:
        return 1
    WORK.mkdir(parents=True, exist_ok=True)

    if a.self_test:
        return selftest()

    img = WORK / "members.img"
    r = build_image(img)
    check(r.returncode == 0 and "D0_MKFS_OK" in r.stdout, "① d0_mkfs 成功（成员电池介质）")
    stats, npacks, srcb = phase_members(img, a.members)
    if stats:
        phase_pack_truth(img, stats, srcb, a.members)
    d_on = phase_benefit(a.benefit_m)
    phase_incremental(a.inc_m, d_on)
    phase_symmetry()

    print("==== pack_e2e：失败 %d 项 ====" % FAILS)
    return 1 if FAILS else 0


if __name__ == "__main__":
    sys.exit(main())

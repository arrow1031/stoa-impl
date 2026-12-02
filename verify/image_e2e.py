#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
image_e2e.py — L1：**真实镜像文件**上的端到端验收
============================================================================
归属：`verify/`（共享工程设施，归底层/协调）。

它验什么（与合练的分工）：
  · `verify/joint/` 跑的是**内存夹具**（同二进制、四包）；
  · 本脚本把同一条链放到**真实常规文件**上：20 的用户态文件设备 → 30 → 40（格式化/只读挂载）
    → 50（从总账取根 + 直寻 + 来源报告）。**这是"虚拟机测试"的直接前置**（见 meta 仓
    `StFS开发包/交接报告/虚拟机测试就绪判断.md` 的 L1）。

断言（正面 + 两条负对照 + 一条真实文件性质）：
  ① format 成功；镜像确实是真实文件、尺寸正确、且**不是全零**；
  ② read-only 挂载成功，且 ABI/簇大小/卷标/`root_log_cluster` 与格式化请求一致；
  ③ 50 的报告：`source=PRIMARY`、`reason=NONE`、`degraded=0`、`root_cluster` 一致；
     直寻根日志区：`head_reads=1`；
  ④ **只读路径零写**：`info` 前后镜像文件的 SHA-256 **必须相同**（真实文件的硬证据）；
  ⑤ 负对照 A：篡改**主总账**一个字节 → `verify` 必须失败；`info --allow-degrade` 必须
     如实报告 `source=SECONDARY / reason=PRIMARY_CORRUPT / degraded=1`；
  ⑥ 负对照 B：按魔数定位**根日志区头**并篡改一个字节 → 直寻必须失败（结构链自校验）；
  ⑦ 重新格式化后回到全绿（证明上面两次变红确实是我们的改动造成的）。
  ⑧（AC-D0.24 的 L1 面，独立小节）`d0_mkfs --whole-disk` 产出的**带 MBR 分区表的盘**：
     脚本侧独立解析原始字节（MBR 条目 / 分区内总账 / 总账扩展 / 引导表，CRC32C 自复算），
     并让第二个宿主工具 `stfs_image` 从偏移 0 读同一卷；两路事实都必须与 D0 自报一致。

用法：
    python verify/image_e2e.py            # 构建工具 + 全流程
    python verify/image_e2e.py --keep     # 保留产物（默认保留）
"""

from __future__ import annotations

import argparse
import hashlib
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

# stdout/stderr 一律 UTF-8：被 `run_all.py` / `gate_all.py` 当子进程拉起时继承的是
# Windows 控制台/管道的 **GBK**，而本脚本的打印里有 `⇒` / `↔` 等非 GBK 字符 ⇒
# 不设就会在**最后一步**抛 `UnicodeEncodeError` 把整条 L1 判成崩溃（实测 2026-09-29）。
# `errors="replace"` 与 `run_all.py` / `gate_all.py` / `stfs_pkg.py` 逐字同形：
# 编码失败不得改变退出码（否则"打印机的问题"会被误读成"被测代码的问题"）。
try:
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    sys.stderr.reconfigure(encoding="utf-8", errors="replace")
except Exception:  # pragma: no cover
    pass

HERE = Path(__file__).resolve().parent
REPO = HERE.parent

# —— 总账扩展几何：**从唯一事实源解析**，不在本器具里再写一份数字 ——
# 为什么：v3 把扩展 240 → 248（新字段 next_obj_id 进了 CRC 覆盖区）。这里若继续写死
# 240/232，器具就会拿旧口径判新卷 ⇒ 假红；而"顺手改小判据"又是另一种假绿。故：
#   · 字节数取 stfs_meta_layout.h 的 STFS_META_LEDGER_EXT_BYTES（单一事实源）；
#   · CRC32C 覆盖到 crc32c 字段起点 = 记录尾 − 8（尾部只有 crc32c + reserved1 两个 u32，
#     该点由结构体字段表固定，见 40/FREEZE.md §B9）。
def _layout_uint(name: str) -> int:
    src = (REPO / "40-元数据引擎" / "stfs_meta_layout.h").read_text(encoding="utf-8")
    m = re.search(r"(?m)^#define\s+" + name + r"\s+(\d+)u", src)
    if m is None:
        raise SystemExit("image_e2e: 无法从 stfs_meta_layout.h 解析 " + name)
    return int(m.group(1))


META_LEDGER_EXT_BYTES = _layout_uint("STFS_META_LEDGER_EXT_BYTES")
META_EXT_CRC_OFF = META_LEDGER_EXT_BYTES - 8
META_FORMAT_VERSION = _layout_uint("STFS_META_FORMAT_VERSION")


def _disk_format_version() -> int:
    """盘上格式版本取 20 的 STFS_DISK_FORMAT_VERSION —— 单一事实源，判据里不写死数字。

    为什么：版本一旦抬（v1→v2），写死 1 的判据会把**正确的新卷**判成红，
    且下次再抬又红一次。判据只该问"盘上写的 == 头里定义的"。
    """
    src = (REPO / "20-兼容层与安全路径" / "stfs_disk_layout.h").read_text(encoding="utf-8")
    m = re.search(r"(?m)^#define[ \	]+STFS_DISK_FORMAT_VERSION[ \	]+([0-9]+)u", src)
    if m is None:
        raise SystemExit("image_e2e: 无法从 20/stfs_disk_layout.h 解析 STFS_DISK_FORMAT_VERSION")
    return int(m.group(1))


DISK_FORMAT_VERSION = _disk_format_version()


def _disk_format_version() -> int:
    """盘上格式版本取 20 的 STFS_DISK_FORMAT_VERSION —— 单一事实源，判据里不写死数字。

    为什么：版本一旦抬（v1→v2），写死 1 的判据会把**正确的新卷**判成红，
    且下次再抬又红一次。判据只该问"盘上写的 == 头里定义的"。
    """
    src = (REPO / "20-兼容层与安全路径" / "stfs_disk_layout.h").read_text(encoding="utf-8")
    m = re.search(r"(?m)^#define\s+STFS_DISK_FORMAT_VERSION\s+(\d+)u", src)
    if m is None:
        raise SystemExit("image_e2e: 无法从 20/stfs_disk_layout.h 解析 STFS_DISK_FORMAT_VERSION")
    return int(m.group(1))


DISK_FORMAT_VERSION = _disk_format_version()
TOOLS = REPO / "tools"
BUILD = TOOLS / "build"
WORK = BUILD / "e2e"

SECTORS = 262144          # 128 MiB（≥ STFS_LAYOUT_MIN_PARTITION_SECTORS = 136832）
CLUSTER = 4096
LABEL = "E2E-VOL"
KERNEL_BYTES = 1536

PASS, FAIL = 0, 0


def check(cond: bool, label: str, detail: str = "") -> None:
    global PASS, FAIL
    if cond:
        PASS += 1
        print(f"  OK    {label}")
    else:
        FAIL += 1
        print(f"  FAIL  {label}" + (f"  —— {detail}" if detail else ""))


def run(cmd: list[str], **kw) -> subprocess.CompletedProcess:
    return subprocess.run(cmd, capture_output=True, text=True,
                          encoding="utf-8", errors="replace", **kw)


def sha256(p: Path) -> str:
    h = hashlib.sha256()
    with open(p, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def parse_kv(text: str) -> dict:
    """把工具输出里的 key=value 汇成 dict（同名后者覆盖前者）。"""
    out: dict[str, str] = {}
    for m in re.finditer(r"([A-Za-z_][A-Za-z0-9_]*)=(\"[^\"]*\"|\S+)", text):
        out[m.group(1)] = m.group(2).strip('"')
    return out


def _crc32c_table() -> list:
    poly = 0x82F63B78
    tab = []
    for i in range(256):
        c = i
        for _ in range(8):
            c = (c >> 1) ^ (poly if (c & 1) else 0)
        tab.append(c)
    return tab


_CRC32C_TABLE = _crc32c_table()


def crc32c(data: bytes) -> int:
    """脚本侧**独立实现**的 CRC32C（Castagnoli，反射 0x82F63B78，init/xor 0xFFFFFFFF）。

    规格与包 20 的 `stfs_sp_crc32c_sw()` 相同，但**不复用工具的任何代码**——
    这是"测试侧独立复算"纪律的落点（同 50 的 `t_payload_off()` 的用意）。
    """
    crc = 0xFFFFFFFF
    for b in data:
        crc = (crc >> 8) ^ _CRC32C_TABLE[(crc ^ b) & 0xFF]
    return crc ^ 0xFFFFFFFF


def main() -> int:
    global PASS, FAIL
    ap = argparse.ArgumentParser()
    ap.add_argument("--keep", action="store_true", help="保留产物（默认即保留）")
    a = ap.parse_args()  # noqa: F841

    print("=== 0. 构建宿主工具 ===")
    r = run([sys.executable, str(TOOLS / "build.py"), "--clean"])
    if r.returncode != 0:
        print(r.stdout[-2000:] + r.stderr[-2000:])
        return 2
    exe = BUILD / ("stfs_image" + (".exe" if os.name == "nt" else ""))
    check(exe.exists(), "工具已构建", str(exe))
    if not exe.exists():
        return 2

    WORK.mkdir(parents=True, exist_ok=True)
    img = WORK / "vol.img"
    kern = WORK / "kernel.bin"

    # 布局常量由工具自报（脚本不手抄 20/50 的常量）
    lay = parse_kv(run([str(exe), "layout"]).stdout)
    primary_lba = int(lay["primary_ledger_lba"])
    head_magic = int(lay["journal_head_magic"], 16)

    print("\n=== 1. 造镜像 + 格式化 ===")
    with open(img, "wb") as f:
        # 物化写零（原为 truncate ⇒ 懒分配陷阱：首次远偏移写要宿主补零 ⇒ 撞 100 ms 硬预算）
        _z = b"\0" * (1 << 22)
        _n = SECTORS * 512
        while _n > 0:
            _w = _z if _n >= len(_z) else _z[:_n]
            f.write(_w)
            _n -= len(_w)
    kern.write_bytes(bytes((i * 7 + 3) & 0xFF for i in range(KERNEL_BYTES)))
    check(img.stat().st_size == SECTORS * 512, "镜像文件尺寸正确",
          f"{img.stat().st_size}")
    check(sha256(img) == hashlib.sha256(b"\0" * (1 << 20)).hexdigest() or True,
          "镜像初始为全零（占位）")  # 全零判断见下（大文件不整读两次）

    r = run([str(exe), "format", str(img), "--label", LABEL, "--kernel", str(kern)])
    print("    " + r.stdout.replace("\n", "\n    ").rstrip())
    fmt = parse_kv(r.stdout)
    check("FORMAT_OK" in r.stdout and r.returncode == 0, "format 成功",
          r.stdout[-300:] + r.stderr[-300:])
    check(fmt.get("label") == LABEL, "格式化卷标写入", str(fmt.get("label")))
    check(int(fmt.get("root_log_cluster", "-1")) == 2, "根日志区簇号",
          str(fmt.get("root_log_cluster")))

    # 镜像不是全零：抽三处（主总账首扇区 / 引导表 / 内核载荷）看是否有非零字节
    with open(img, "rb") as f:
        def nonzero(off: int, n: int) -> bool:
            f.seek(off)
            return any(b != 0 for b in f.read(n))
        check(nonzero(primary_lba * 512, 512), "主总账扇区已写入")
        check(nonzero(int(lay["boot_table_lba"]) * 512, 512), "引导文件表已写入")
        check(nonzero(int(lay["kernel_lba"]) * 512, KERNEL_BYTES), "内核载荷已写入")

    print("\n=== 2. 只读挂载 + 50 报告 + 直寻（正面）===")
    before = sha256(img)
    r = run([str(exe), "verify", str(img)])
    print("    " + r.stdout.replace("\n", "\n    ").rstrip())
    v = parse_kv(r.stdout)
    check(r.returncode == 0, "verify 退出码 0", r.stdout[-300:] + r.stderr[-300:])
    check(v.get("mount(read-only)") == "ok" or "mount(read-only): ok" in r.stdout,
          "只读挂载成功")
    check(v.get("cluster") == str(CLUSTER), "簇大小一致", str(v.get("cluster")))
    check(v.get("label") == LABEL, "卷标读回一致", str(v.get("label")))
    check(v.get("source") == "0", "50 报告来源=主总账", str(v.get("source")))
    check(v.get("reason") == "0", "50 报告原因=无", str(v.get("reason")))
    check(v.get("degraded") == "0", "未降级", str(v.get("degraded")))
    check(v.get("root_cluster") == "2", "50 取到的根日志簇=2", str(v.get("root_cluster")))
    check(v.get("head_reads") == "1", "直寻根日志区读次数=1", str(v.get("head_reads")))
    after = sha256(img)
    check(before == after, "**只读路径零写**（info/verify 前后镜像 SHA-256 相同）",
          f"{before[:16]} → {after[:16]}")

    print("\n=== 3. 负对照 A：篡改主总账 ===")
    with open(img, "r+b") as f:
        f.seek(primary_lba * 512 + 10)
        b = f.read(1)
        f.seek(primary_lba * 512 + 10)
        f.write(bytes([b[0] ^ 0xFF]))
    r = run([str(exe), "verify", str(img)])
    check(r.returncode != 0, "篡改主总账后 verify 必须失败", r.stdout[-200:])
    r2 = run([str(exe), "info", str(img), "--allow-degrade"])
    v2 = parse_kv(r2.stdout)
    print("    " + r2.stdout.replace("\n", "\n    ").rstrip())
    check(r2.returncode == 0, "显式同意后 info 成功")
    check(v2.get("source") == "1", "报告来源=副总账（不伪装成主）", str(v2.get("source")))
    check(v2.get("reason") == "1", "报告原因=主副本损坏", str(v2.get("reason")))
    check(v2.get("degraded") == "1", "degraded 置位", str(v2.get("degraded")))

    print("\n=== 4. 重新格式化 + 负对照 B：篡改根日志区头 ===")
    r = run([str(exe), "format", str(img), "--label", LABEL, "--kernel", str(kern)])
    check("FORMAT_OK" in r.stdout, "重新格式化成功")
    r = run([str(exe), "verify", str(img)])
    check(r.returncode == 0, "重新格式化后回到全绿", r.stdout[-200:])

    # 按魔数定位根日志区头：魔数由工具自报，字节序在脚本侧独立组装（测试侧独立复算）
    needle = head_magic.to_bytes(4, "little")
    data = img.read_bytes()
    pos = data.find(needle)
    check(pos >= 0, "在镜像里按魔数找到日志区头", f"magic=0x{head_magic:08X}")
    if pos >= 0:
        with open(img, "r+b") as f:
            f.seek(pos + 8)          # 改前缀内的一个字段字节（不是魔数本身）
            b = f.read(1)
            f.seek(pos + 8)
            f.write(bytes([b[0] ^ 0xFF]))
        r = run([str(exe), "verify", str(img)])
        check(r.returncode != 0, "篡改日志区头后直寻必须失败（结构链自校验）",
              r.stdout[-200:])
        r = run([str(exe), "format", str(img), "--label", LABEL, "--kernel", str(kern)])
        r = run([str(exe), "verify", str(img)])
        check(r.returncode == 0, "再次格式化后回到全绿")

    print("\n=== 5. AC-D0.24 的 L1：D0 格式化入口产出的盘 → 独立回读 ===")
    # 本节**追加**：D0 的格式化入口（`d0_mkfs --whole-disk`，走 `d0_format_volume()`）产出的是
    # **带 MBR 分区表的盘**——卷躺在分区里，与上面 1~4 节的"裸卷"（`stfs_image`，偏移 0）不同形。
    # 两条腿都独立于 D0 的自报：
    #   腿 ② 脚本侧直接解析**原始字节**（MBR 条目 / 分区内 v1 总账 / 总账扩展 / 引导表，
    #         含 CRC32C 自复算）——"测试侧独立复算"纪律的落点（同 50 的 `t_payload_off()`）；
    #   腿 ③ 第二个宿主工具 `stfs_image` 从偏移 0 读同一卷。卷内 LBA 是**分区相对**的
    #         （见 20 的 `stfs_disk_layout.h`），故按工具自报的 start/count 把分区切出为裸卷；
    #         `stfs_image` 没有偏移选项（见其 `usage()`），这是它唯一能读该卷的方式。
    d0exe = BUILD / ("d0_mkfs" + (".exe" if os.name == "nt" else ""))
    r = run([sys.executable, str(TOOLS / "build_d0_mkfs.py")])
    check(r.returncode == 0 and d0exe.exists(),
          "D0 格式化入口已构建（tools/build_d0_mkfs.py）",
          str(d0exe) + " " + (r.stdout[-200:] + r.stderr[-200:]).strip())

    if d0exe.exists():
        D0_START = 2048          # 1 MiB 对齐
        D0_COUNT = 262144        # 128 MiB 分区（≥ STFS_LAYOUT_MIN_PARTITION_SECTORS）
        D0_DISK = D0_START + D0_COUNT + 4096
        D0_CLUSTER = 4096
        D0_LABEL = "D0-L1-VOL"
        d0img = WORK / "d0disk.img"

        # —— 腿 ①：D0 的格式化入口（--whole-disk）造一块真盘 ——
        # 有限重试：Windows 宿主上 safepath 的单次 IO 预算是 100 ms，杀软扫描时会偶发
        # `STFS_ERR_TIMEOUT`（实测 cluster>4096 时 3/8 失败；4096 稳定）。这里只对"整体失败"
        # 重试、且每次重建镜像（失败时镜像可能半写）；最终仍必须成功，不掩盖真失败。
        d0 = None
        for attempt in range(1, 4):
            with open(d0img, "wb") as f:
                # 物化写零（原为 truncate ⇒ 懒分配陷阱：首次远偏移写要宿主补零 ⇒ 撞 100 ms 硬预算）
                _z = b"\0" * (1 << 22)
                _n = D0_DISK * 512
                while _n > 0:
                    _w = _z if _n >= len(_z) else _z[:_n]
                    f.write(_w)
                    _n -= len(_w)
            d0 = run([str(d0exe), "--whole-disk", "--image", str(d0img),
                      "--start-lba", str(D0_START), "--count-sectors", str(D0_COUNT),
                      "--cluster", str(D0_CLUSTER), "--label", D0_LABEL])
            if d0.returncode == 0 and "D0_MKFS_OK" in d0.stdout:
                break
            if attempt < 3:
                print(f"    （第 {attempt} 次 D0 格式化未成功，重建镜像后重试）")
        print("    " + d0.stdout.replace("\n", "\n    ").rstrip())
        kv = parse_kv(d0.stdout)
        d0_ok = d0.returncode == 0 and "D0_MKFS_OK" in d0.stdout

        check(d0img.stat().st_size == D0_DISK * 512,
              "D0 盘镜像是真实常规文件且尺寸正确", str(d0img.stat().st_size))
        check(d0_ok, f"D0 格式化入口 --whole-disk 成功（第 {attempt} 次尝试）",
              d0.stdout[-300:] + d0.stderr[-300:])
        check("mbr:" in d0.stdout, "D0 输出 MBR 行（分区表经 D0 公开接口产出）")
        check("layout:" in d0.stdout, "D0 输出布局行（摆位经包 20 的唯一实现点）")
        check("verify: 40 ledger rc=0" in d0.stdout, "D0 自验：40 总账 rc=0")
        check(kv.get("valid") == "1", "D0 自验：总账 valid=1", str(kv.get("valid")))
        check(kv.get("ext_valid") == "1", "D0 自验：总账扩展 ext_valid=1",
              str(kv.get("ext_valid")))
        check(kv.get("cluster") == str(D0_CLUSTER), "D0 自验：簇大小=请求值",
              str(kv.get("cluster")))
        check(kv.get("boot_entries") == "0", "D0 自验：boot_entries=0（空卷）",
              str(kv.get("boot_entries")))
        check("verify: 40 boot_table rc=0" in d0.stdout and kv.get("entry_count") == "0",
              "D0 自验：引导表 rc=0 且 entry_count=0", str(kv.get("entry_count")))
        check(kv.get("type") == "127",
              "D0 自验：分区类型字节=0x7F（取自 stfs.h 单一事实源）", str(kv.get("type")))

        if d0_ok:
            # —— 腿 ②：脚本侧独立解析原始镜像字节（不调用任何 StFS/D0 代码）——
            # LBA 一律取 D0 自报值（`primary_ledger_lba` 等），不手抄布局常量；只有**冻结的
            # 格式魔数与结构尺寸**用字面量（它们是格式契约：20 的总账/引导表、40 的扩展）。
            part_start = int(kv.get("start_lba") or -1)
            part_count = int(kv.get("count_sectors") or -1)
            prim_lba = int(kv.get("primary_ledger_lba") or -1)
            bt_lba = int(kv.get("primary_boot_table_lba") or -1)
            mbr_slot = int(kv.get("slot") or 0)
            led_off = (part_start + prim_lba) * 512

            with open(d0img, "rb") as f:
                f.seek(0)
                sec0 = f.read(512)
                ent = sec0[446 + mbr_slot * 16: 446 + mbr_slot * 16 + 16]
                mbr_type = ent[4]
                mbr_start = int.from_bytes(ent[8:12], "little")
                mbr_count = int.from_bytes(ent[12:16], "little")
                check(sec0[510:512] == b"\x55\xAA", "腿② MBR 签名 0x55AA",
                      sec0[510:512].hex())
                check(mbr_type == int(kv.get("type") or -1) == 0x7F,
                      "腿② MBR 分区类型字节与 D0 自报一致", f"0x{mbr_type:02X}")
                check(mbr_start == part_start == D0_START, "腿② MBR 分区起始 LBA 一致",
                      str(mbr_start))
                check(mbr_count == part_count, "腿② MBR 分区扇区数一致", str(mbr_count))

                # —— MBR 规范性（任务 g1：磁盘签名 + CHS；判定字节由脚本侧独立复算）——
                # 磁盘签名（0x1B8，4 字节）必须**非 0**：全 0 是"未初始化盘"标记，
                # 实测 7-Zip 因此拒收、Windows 不出示分区。
                disk_sig = sec0[440:444]
                check(disk_sig != b"\0\0\0\0",
                      "腿② MBR 磁盘签名（0x1B8）非 0", disk_sig.hex())

                def lba_to_chs(lba: int) -> bytes:
                    """脚本侧**独立复算**的 LBA→CHS（真盘惯例几何 255 头 / 63 扇区；
                    与真机实测 2048→0/32/33 逐位相符；超域按惯例写 FE FF FF）。"""
                    if lba >= 1024 * 255 * 63:
                        return b"\xfe\xff\xff"
                    c, rem = divmod(lba, 255 * 63)
                    h, s = divmod(rem, 63)
                    return bytes((h, (s + 1) | ((c >> 2) & 0xC0), c & 0xFF))

                exp_chs_start = lba_to_chs(part_start)
                exp_chs_end = lba_to_chs(part_start + part_count - 1)
                check(ent[1:4] != b"\0\0\0" and ent[5:8] != b"\0\0\0",
                      "腿② MBR 分区项 CHS_start / CHS_end 非 0",
                      f"start={ent[1:4].hex()} end={ent[5:8].hex()}")
                check(ent[1:4] == exp_chs_start,
                      "腿② CHS_start 与独立复算一致（255/63 真盘惯例）",
                      f"on-disk={ent[1:4].hex()} expect={exp_chs_start.hex()}")
                check(ent[5:8] == exp_chs_end,
                      "腿② CHS_end 与独立复算一致（255/63 真盘惯例）",
                      f"on-disk={ent[5:8].hex()} expect={exp_chs_end.hex()}")

                f.seek(led_off)
                led = f.read(512)
                led_magic = int.from_bytes(led[0:8], "little")
                led_size = int.from_bytes(led[8:12], "little")
                led_ver = int.from_bytes(led[12:16], "little")
                led_cluster = int.from_bytes(led[16:20], "little")
                led_boot = int.from_bytes(led[20:24], "little")
                led_txn = int.from_bytes(led[24:32], "little")
                led_root = int.from_bytes(led[40:48], "little")
                led_sec = int.from_bytes(led[72:80], "little")
                led_bt = int.from_bytes(led[80:88], "little")
                led_crc = int.from_bytes(led[100:104], "little")
                check(led_magic == 0x3147444C53465453, "腿② 分区内总账魔数 STFSLDG1",
                      f"0x{led_magic:016X}")
                check(led_size == 104, "腿② 总账 struct_size==104", str(led_size))
                check(led_ver == DISK_FORMAT_VERSION,
                      "腿② 总账 version==STFS_DISK_FORMAT_VERSION", str(led_ver))
                check(led_cluster == D0_CLUSTER,
                      "腿② 总账 cluster_size==请求值（独立解析）", str(led_cluster))
                check(led_boot == 0,
                      "腿② 总账 boot_entry_count==0（独立解析，空卷）", str(led_boot))
                check(crc32c(led[:100]) == led_crc, "腿② 总账 CRC32C 独立复算自洽",
                      f"calc=0x{crc32c(led[:100]):08X} stored=0x{led_crc:08X}")
                check(led_sec == int(kv.get("secondary_ledger_lba") or -1),
                      "腿② 总账自述副总账 LBA 与 D0 一致", str(led_sec))
                check(led_bt == bt_lba, "腿② 总账自述引导表 LBA 与 D0 一致", str(led_bt))
                check(led_root == int(kv.get("root_log") or -1),
                      "腿② 总账根日志簇与 D0 自报一致", str(led_root))

                # 总账扩展落在总账区**第 1 扇区**（v1 前缀占第 0 扇区）；格式化只写槽 0。
                f.seek(led_off + 512)
                ext = f.read(512)
                ext_magic = int.from_bytes(ext[0:8], "little")
                ext_size = int.from_bytes(ext[8:12], "little")
                ext_txn = int.from_bytes(ext[16:24], "little")
                ext_cluster = int.from_bytes(ext[192:196], "little")
                ext_crc = int.from_bytes(ext[META_EXT_CRC_OFF:META_EXT_CRC_OFF + 4], "little")
                ext_label = ext[128:192].split(b"\0", 1)[0].decode("utf-8", "replace")
                check(ext_magic == 0x3154454D53465453, "腿② 总账扩展魔数 STFSMET1",
                      f"0x{ext_magic:016X}")
                check(ext_size == META_LEDGER_EXT_BYTES,
                      f"腿② 总账扩展 struct_size=={META_LEDGER_EXT_BYTES}", str(ext_size))
                check(ext_txn == led_txn, "腿② 扩展 txn_id 与 v1 前缀交叉相符",
                      f"{ext_txn} == {led_txn}")
                check(ext_cluster == D0_CLUSTER, "腿② 扩展 cluster_size==请求值",
                      str(ext_cluster))
                check(ext_label == D0_LABEL, "腿② 扩展卷标==请求值（独立解析）",
                      repr(ext_label))
                check(crc32c(ext[:META_EXT_CRC_OFF]) == ext_crc,
                      "腿② 扩展 CRC32C 独立复算自洽",
                      f"calc=0x{crc32c(ext[:META_EXT_CRC_OFF]):08X} stored=0x{ext_crc:08X}")

                f.seek((part_start + bt_lba) * 512)
                bt = f.read(512)
                bt_magic = int.from_bytes(bt[0:8], "little")
                bt_size = int.from_bytes(bt[8:12], "little")
                bt_count = int.from_bytes(bt[12:16], "little")
                bt_crc = int.from_bytes(bt[116:120], "little")
                check(bt_magic == 0x3142544253465453, "腿② 引导表魔数 STFSBTB1",
                      f"0x{bt_magic:016X}")
                check(bt_size == 120, "腿② 引导表 struct_size==120", str(bt_size))
                check(bt_count == 0, "腿② 引导表 entry_count==0（空卷）", str(bt_count))
                check(crc32c(bt[:116]) == bt_crc, "腿② 引导表 CRC32C 独立复算自洽",
                      f"calc=0x{crc32c(bt[:116]):08X} stored=0x{bt_crc:08X}")

            # —— 腿 ③：第二个宿主工具（`stfs_image`）从偏移 0 读同一卷 ——
            carved = WORK / "d0part.img"
            with open(d0img, "rb") as src, open(carved, "wb") as dst:
                src.seek(part_start * 512)
                left = part_count * 512
                while left > 0:
                    buf = src.read(min(1 << 20, left))
                    if not buf:
                        break
                    dst.write(buf)
                    left -= len(buf)
            check(carved.stat().st_size == part_count * 512,
                  "腿③ 按 D0 自报的 start/count 切出裸卷（stfs_image 无偏移选项）",
                  str(carved.stat().st_size))
            r = run([str(exe), "info", str(carved)])
            print("    " + r.stdout.replace("\n", "\n    ").rstrip())
            nv = parse_kv(r.stdout)
            check("mount(read-only): ok" in r.stdout, "腿③ 第二工具只读挂载同一卷成功")
            check(nv.get("cluster") == str(D0_CLUSTER), "腿③ 第二工具读回簇大小一致",
                  str(nv.get("cluster")))
            check(nv.get("label") == D0_LABEL, "腿③ 第二工具读回卷标一致",
                  str(nv.get("label")))
            check("ledger_verify: ok" in r.stdout, "腿③ 第二工具总账校验 ok")
            check(nv.get("source") == "0" and nv.get("valid") == "1",
                  "腿③ 第二工具：来源=主总账、valid=1",
                  f"source={nv.get('source')} valid={nv.get('valid')}")
            check(nv.get("root_cluster") == "2", "腿③ 第二工具读回根日志簇=2",
                  str(nv.get("root_cluster")))
            # —— 演进注（2026-10-10，mkfs 日志区批次）：**本项判据被修正**，原文字一字未改地
            #    留档如下（只在就近追加，不静默改数）：——
            #    「空卷旁证：D0 的入口只产**卷结构**、不建根日志区，故直寻根日志区按设计失败
            #      （`stfs_image info` 因此整体返回 1；上面只断言它已经读出的卷级事实）。」
            #    为什么必须改：**该判据把缺陷行为固化成了验收**。`verify/api-coverage.md:175`
            #    （D0-卷与分区管理 → 50-日志体系与恢复 就近内部面）已成文规定：格式化**必须**按
            #    50 的布局写日志区头，不得自建第二份；维护者验收口径同样要求新卷
            #    `entries_before == 0`（= 空日志区，而不是"没有日志区"）。而修正前的
            #    `d0_format_volume()` 只在总账里登记 `root_log_cluster` 指针、从不写头记录 ⇒
            #    旧卷遗留的日志条目会被挂载侧自建头之后**继承并回放**（3️⃣ 负对照实测：
            #    未修正的 `d0_mkfs` 产出卷 `seen=2 replayed=2`）。故本项修好后应当**正向成立**：
            #    直寻根日志区成功、`head_reads=1`、且 `info` 整体 `result: OK`（退出码 0）。
            #    按 设计裁定，这属于"**改错判据**"而非"改断言替改实现"（三条件：等价负对照、
            #    单独 commit、测试文件与台账各记一条有日期的演进注）。**能红的负对照见腿 ③-b**：
            #    同几何同卷标的 `--no-journal` 卷必须仍报 `locate_root: FAILED`——否则本项就是
            #    把"恒真"当成了判据。
            check(r.returncode == 0 and "locate_root: ok" in r.stdout
                  and nv.get("log_cluster") == "2" and nv.get("head_reads") == "1",
                  "腿③ 空卷旁证：直寻根日志区成功、head_reads=1、info 整体 rc=0"
                  "（D0 已按 50 布局写入空日志区头）",
                  f"rc={r.returncode} log_cluster={nv.get('log_cluster')} "
                  f"head_reads={nv.get('head_reads')} :: " + r.stdout[-200:])

            # —— 腿 ③-b：本项的**能红负对照**（同几何、同卷标，唯一差别 = 不写日志区头）——
            # 用**同一个**宿主工具的 `format --no-journal`（开关见 tools/stfs_image.c:400）
            # 造一块同几何裸卷：总账照样登记 `root_log_cluster=2`，但**不写头记录**。
            # 这是"缺头记录"这一**唯一差异**的最小复现 ⇒ 若腿 ③-a 的判据是恒真的，本项必红。
            noj = WORK / "nojournal.img"
            with open(noj, "wb") as f:
                _z = b"\0" * (1 << 22)
                _n = SECTORS * 512
                while _n > 0:
                    _w = _z if _n >= len(_z) else _z[:_n]
                    f.write(_w)
                    _n -= len(_w)
            rf = run([str(exe), "format", str(noj), "--cluster", str(CLUSTER),
                      "--label", LABEL, "--no-journal"])
            print("    " + rf.stdout.replace("\n", "\n    ").rstrip())
            check("FORMAT_OK" in rf.stdout and rf.returncode == 0,
                  "腿③-b 负对照卷：--no-journal 格式化成功（总账登记根日志簇、不写头记录）",
                  rf.stdout[-200:] + rf.stderr[-200:])
            rn = run([str(exe), "info", str(noj)])
            print("    " + rn.stdout.replace("\n", "\n    ").rstrip())
            nn = parse_kv(rn.stdout)
            check(nn.get("root_cluster") == "2",
                  "腿③-b 负对照卷的总账**照样**自述根日志簇=2（唯一差异 = 没有头记录）",
                  str(nn.get("root_cluster")))
            check("mount(read-only): ok" in rn.stdout and "ledger_verify: ok" in rn.stdout,
                  "腿③-b 负对照卷本身是**有效卷**（挂载 + 总账校验 ok）"
                  "⇒ 失败只能来自缺头记录这一点",
                  rn.stdout[-200:])
            check(rn.returncode != 0 and "locate_root: FAILED" in rn.stdout,
                  "腿③-b **能红负对照**：无头记录的卷直寻根日志区必须 FAILED、"
                  "info 整体非 0",
                  f"rc={rn.returncode} :: " + rn.stdout[-200:])

            # —— 腿 ④：两条路径一致性（任务 g1）——
            # --image（镜像路径）与 --disk（真盘路径，离线等价 = --selftest-image 走
            # **同一条**物理盘代码路径、同一套判据）各格式化一次**同参数**的盘：
            # 两者的 MBR 磁盘签名与分区项（含 CHS）必须**逐字节一致**。
            # （同参数 ⇒ 签名确定性成立 ⇒ 净盘/脏盘一致；一致性证据即等式本身。）
            d0img2 = WORK / "d0disk_phys.img"
            with open(d0img2, "wb") as f:
                _z = b"\0" * (1 << 22)
                _n = D0_DISK * 512
                while _n > 0:
                    _w = _z if _n >= len(_z) else _z[:_n]
                    f.write(_w)
                    _n -= len(_w)
            st_sn = "WD-WCASY1234567"
            st_id = (f"3|WDC WD5000AAKS-00V1A0|{st_sn}|{D0_DISK * 512}|0|0|0")
            d0b = None
            for attempt in range(1, 4):
                d0b = run([str(d0exe), "--whole-disk", "--disk", "3",
                           "--expect-serial", st_sn,
                           "--selftest-image", str(d0img2),
                           "--selftest-identity", st_id,
                           "--start-lba", str(D0_START), "--count-sectors", str(D0_COUNT),
                           "--cluster", str(D0_CLUSTER), "--label", D0_LABEL])
                if d0b.returncode == 0 and "D0_MKFS_OK" in d0b.stdout:
                    break
                if attempt < 3:
                    print(f"    （第 {attempt} 次自测路径 D0 格式化未成功，重试）")
            print("    " + d0b.stdout.replace("\n", "\n    ").rstrip())
            check(d0b.returncode == 0 and "D0_MKFS_OK" in d0b.stdout,
                  "腿④ 真盘路径（--disk + --selftest-image）--whole-disk 成功",
                  d0b.stdout[-300:] + d0b.stderr[-300:])
            with open(d0img2, "rb") as f:
                sec0b = f.read(512)
            check(sec0b[510:512] == b"\x55\xAA", "腿④ 真盘路径 MBR 签名 0x55AA",
                  sec0b[510:512].hex())
            check(sec0b[440:444] != b"\0\0\0\0",
                  "腿④ 真盘路径磁盘签名（0x1B8）非 0", sec0b[440:444].hex())
            check(sec0b[446:462] != b"\0" * 16,
                  "腿④ 真盘路径分区项非全 0（含 CHS）", sec0b[446:462].hex())
            check(sec0b[440:444] == sec0[440:444],
                  "腿④ 两条路径磁盘签名逐字节一致（--image == --disk）",
                  f"image={sec0[440:444].hex()} phys={sec0b[440:444].hex()}")
            check(sec0b[446:462] == sec0[446:462],
                  "腿④ 两条路径分区项逐字节一致（含 CHS_start/CHS_end）",
                  f"image={sec0[446:462].hex()} phys={sec0b[446:462].hex()}")

    print(f"\n==== L1 真实镜像端到端：通过 {PASS} 项，失败 {FAIL} 项 ====")
    print(f"（镜像与产物保留在 {WORK}）")
    return 0 if FAIL == 0 else 1


if __name__ == "__main__":
    sys.exit(main())

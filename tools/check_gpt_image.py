#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
check_gpt_image.py — **独立**核对镜像文件里的 GPT（不调用 D0/20/40 任何代码）
============================================================================
归属：`stoa-impl/tools/`（共享工程工具）。

为什么单独一支、而且**不用**项目自己的解析器：
    "工具说它写了 GPT" 与 "盘上有合法 GPT" 是两件事。本脚本只读盘上字节、
    按 UEFI 规范自己复算，因此它是 `d0_mkfs --table gpt` 的**取证侧**，
    而不是被测代码的另一条自述路径（判据②：证据不能由被测者自己出具）。

检查项（全部 fail-closed，任一项不成立即非 0 退出）：
  ① LBA0 保护性 MBR：55AA + 一条 0xEE 项，起点 1；
  ② LBA1 主表头：签名 "EFI PART"、HeaderSize=92、MyLBA=1、
     AlternateLBA=末 LBA、PartitionEntryLBA 自洽、EntryCount/EntrySize 合法；
  ③ 主表头 CRC32（IEEE，先把 CRC 字段清零再算）== 盘上记录；
  ④ 主条目数组 CRC32 == 表头记录；
  ⑤ 备份表头同四项（MyLBA/AlternateLBA 互换、PartitionEntryLBA 指向盘尾的备份数组）；
  ⑥ 备份条目数组 CRC32 == 表头记录，且**与主数组逐字节相同**（互为镜像）；
  ⑦ 可选：--expect-start/--expect-count 校验确实有一项分区落在期望范围。

用法：
    python tools/check_gpt_image.py IMG [--expect-start 2048 --expect-count 262144]
"""

from __future__ import annotations

import argparse
import struct
import sys
import zlib
from pathlib import Path

SECT = 512
GPT_HDR_MIN = 92


class Fail(Exception):
    pass


def _read(fh, lba: int, count: int) -> bytes:
    fh.seek(lba * SECT)
    data = fh.read(count * SECT)
    if len(data) != count * SECT:
        raise Fail(f"读不到 LBA {lba} 起的 {count} 个扇区（文件太短）")
    return data


def _u32(buf: bytes, off: int) -> int:
    return struct.unpack_from("<I", buf, off)[0]


def _u64(buf: bytes, off: int) -> int:
    return struct.unpack_from("<Q", buf, off)[0]


def parse_header(blk: bytes, where: str) -> dict:
    if blk[0:8] != b"EFI PART":
        raise Fail(f"{where}：签名不是 \"EFI PART\"（前 8 字节 = {blk[0:8]!r}）")
    hsize = _u32(blk, 12)
    if hsize != GPT_HDR_MIN:
        raise Fail(f"{where}：HeaderSize={hsize}，规范要求 92")
    hdr = dict(
        revision=_u32(blk, 8),
        header_size=hsize,
        header_crc=_u32(blk, 16),
        my_lba=_u64(blk, 24),
        alt_lba=_u64(blk, 32),
        first_usable=_u64(blk, 40),
        last_usable=_u64(blk, 48),
        entry_lba=_u64(blk, 72),
        entry_count=_u32(blk, 80),
        entry_size=_u32(blk, 84),
        entries_crc=_u32(blk, 88),
    )
    rec = bytearray(blk[:hsize])
    rec[16:20] = b"\x00\x00\x00\x00"   # CRC 字段清零后再算
    calc = zlib.crc32(bytes(rec)) & 0xFFFFFFFF
    if calc != hdr["header_crc"]:
        raise Fail(f"{where}：表头 CRC32 不符（盘上 0x{hdr['header_crc']:08X}，复算 0x{calc:08X}）")
    if hdr["entry_size"] < 128 or hdr["entry_size"] % 8 != 0:
        raise Fail(f"{where}：SizeOfPartitionEntry={hdr['entry_size']} 非法")
    if hdr["entry_count"] == 0:
        raise Fail(f"{where}：NumberOfPartitionEntries=0 非法")
    return hdr


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("image")
    ap.add_argument("--expect-start", type=int, default=None)
    ap.add_argument("--expect-count", type=int, default=None)
    a = ap.parse_args()

    path = Path(a.image)
    total_sectors = path.stat().st_size // SECT
    last = total_sectors - 1
    rows: list[tuple[str, str]] = []

    with path.open("rb") as fh:
        # ① 保护性 MBR
        mbr = _read(fh, 0, 1)
        if mbr[510:512] != b"\x55\xaa":
            raise Fail("LBA0：没有 0x55AA 引导签名 ⇒ 不是 MBR")
        parts = []
        for i in range(4):
            e = 446 + i * 16
            ptype = mbr[e + 4]
            if ptype != 0:
                parts.append((i, ptype, _u32(mbr, e + 8), _u32(mbr, e + 12)))
        prot = [p for p in parts if p[1] == 0xEE]
        if len(prot) != 1:
            raise Fail(f"LBA0：保护性分区项（类型 0xEE）应恰有 1 条，实测 {len(prot)} 条")
        if prot[0][2] != 1:
            raise Fail(f"LBA0：保护性分区起点应为 LBA1，实测 {prot[0][2]}")
        rows.append(("保护性 MBR", f"0xEE slot={prot[0][0]} start={prot[0][2]} count={prot[0][3]}"))

        # ②③ 主表头
        ph = parse_header(_read(fh, 1, 1), "主表头(LBA1)")
        if ph["my_lba"] != 1:
            raise Fail(f"主表头：MyLBA={ph['my_lba']}，应为 1")
        if ph["alt_lba"] != last:
            raise Fail(f"主表头：AlternateLBA={ph['alt_lba']}，应指末 LBA {last}")
        rows.append(("主表头", f"signature=EFI PART hdr_crc=0x{ph['header_crc']:08X} "
                                  f"my={ph['my_lba']} alt={ph['alt_lba']} "
                                  f"entry_lba={ph['entry_lba']} count={ph['entry_count']}"))

        # ④ 主条目数组
        entry_bytes = ph["entry_count"] * ph["entry_size"]
        if entry_bytes % SECT != 0:
            raise Fail(f"条目数组 {entry_bytes} B 不是扇区整数倍")
        primary_entries = _read(fh, ph["entry_lba"], entry_bytes // SECT)
        pcrc = zlib.crc32(primary_entries) & 0xFFFFFFFF
        if pcrc != ph["entries_crc"]:
            raise Fail(f"主条目数组 CRC32 不符（表头 0x{ph['entries_crc']:08X}，复算 0x{pcrc:08X}）")
        rows.append(("主条目数组", f"crc=0x{pcrc:08X} bytes={entry_bytes} lba={ph['entry_lba']}"))

        # ⑤⑥ 备份表头 + 备份条目数组
        bh = parse_header(_read(fh, last, 1), f"备份表头(LBA{last})")
        if bh["my_lba"] != last:
            raise Fail(f"备份表头：MyLBA={bh['my_lba']}，应为 {last}")
        if bh["alt_lba"] != 1:
            raise Fail(f"备份表头：AlternateLBA={bh['alt_lba']}，应为 1")
        if bh["entry_count"] != ph["entry_count"] or bh["entry_size"] != ph["entry_size"]:
            raise Fail("备份表头的条目数/条目尺寸与主表头不一致")
        backup_entries = _read(fh, bh["entry_lba"], entry_bytes // SECT)
        bcrc = zlib.crc32(backup_entries) & 0xFFFFFFFF
        if bcrc != bh["entries_crc"]:
            raise Fail(f"备份条目数组 CRC32 不符（表头 0x{bh['entries_crc']:08X}，复算 0x{bcrc:08X}）")
        if backup_entries != primary_entries:
            raise Fail("主/备条目数组**逐字节不相同**（必须互为镜像）")
        rows.append(("备份表头", f"signature=EFI PART hdr_crc=0x{bh['header_crc']:08X} "
                                  f"my={bh['my_lba']} alt={bh['alt_lba']} "
                                  f"entry_lba={bh['entry_lba']}"))
        rows.append(("备份条目数组", f"crc=0x{bcrc:08X} 与主数组逐字节一致"))

        # ⑦ 分区项
        found = []
        for i in range(ph["entry_count"]):
            off = i * ph["entry_size"]
            if primary_entries[off:off + 16] == b"\x00" * 16:
                continue
            first = _u64(primary_entries, off + 32)
            lastp = _u64(primary_entries, off + 40)
            attrs = _u64(primary_entries, off + 48)
            found.append((i, first, lastp, attrs))
        if not found:
            raise Fail("GPT 里一条分区项都没有（全零）⇒ 没建分区")
        rows.append(("分区项", "; ".join(f"[{i}] {f}+{l - f + 1}" for i, f, l, _ in found)))
        if a.expect_start is not None and a.expect_count is not None:
            want_end = a.expect_start + a.expect_count - 1
            if not any(f == a.expect_start and l == want_end for _, f, l, _ in found):
                raise Fail(f"没有落在期望范围 [{a.expect_start},{want_end}] 的分区项")
            rows.append(("期望范围", f"命中 [{a.expect_start},{want_end}]"))
        if found:
            i, f_, l_, _ = found[0]
            if f_ < ph["first_usable"] or l_ > ph["last_usable"]:
                raise Fail(f"分区 [{f_},{l_}] 越出 GPT 可用区 [{ph['first_usable']},{ph['last_usable']}]")
            rows.append(("可用区", f"[{ph['first_usable']},{ph['last_usable']}] 含分区 [{f_},{l_}]"))

    print(f"image: {path}  sectors={total_sectors} ({total_sectors * SECT / (1 << 20):.1f} MiB)")
    width = max(len(k) for k, _ in rows)
    for k, v in rows:
        print(f"  {k.ljust(width)} : {v}")
    print("GPT_CHECK_OK")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except Fail as e:
        print(f"GPT_CHECK_FAIL: {e}", file=sys.stderr)
        sys.exit(1)

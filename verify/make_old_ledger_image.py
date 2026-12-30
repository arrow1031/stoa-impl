#!/usr/bin/env python3
"""make_old_ledger_image.py -- 把一张 v5 StFS 镜像的两份总账扩展槽降写为 v3(248)/v4(264)，供 task-247 迁移/拒挂判据用。

用法: python verify/make_old_ledger_image.py <img> <3|4>
前提: <img> 是 stfs_image format 产出的 v5 raw 镜像（整卷 512B 线性 LBA）。
改四槽: 主总账 65536 + EXT 偏移 1 + slot0/1；副总账 secondary_lba + 1 + slot0/1；
secondary_lba = (total_sectors/2) & ~(1024-1)（20 包 stfs_layout_secondary_ledger_lba）。
每槽只动 [0,512)：v4=前264 B + CRC([0,256))@256 + 尾零；v3=前248 B + 改232/236零 + CRC([0,240))@240 + 尾零。
"""
import pathlib
import struct
import sys


def crc32c(data: bytes) -> int:
    crc = 0xFFFFFFFF
    for b in data:
        crc ^= b
        for _ in range(8):
            crc = (crc >> 1) ^ (0x82F63B78 if (crc & 1) else 0)
    return (~crc) & 0xFFFFFFFF


def main():
    if len(sys.argv) != 3 or sys.argv[2] not in ("3", "4"):
        raise SystemExit("usage: make_old_ledger_image.py <img> <3|4>")
    path = pathlib.Path(sys.argv[1])
    ver = int(sys.argv[2])
    data = bytearray(path.read_bytes())
    if len(data) % 512 != 0:
        raise SystemExit("image not 512-byte aligned")
    total = len(data) // 512
    sec_lba = (total // 2) & ~1023
    areas = (65536, sec_lba)
    changed = 0
    for area in areas:
        for slot in range(2):
            off = (area + 1 + slot) * 512
            sec = bytearray(data[off:off + 512])
            sz, v = struct.unpack_from("<II", sec, 8)
            stored = struct.unpack_from("<I", sec, 256)[0]
            if not any(sec):
                continue   # 另一双缓冲槽未用（全零）：不伪造记录
            if crc32c(bytes(sec[:256])) != stored:
                raise SystemExit(f"v5 CRC mismatch at area={area} slot={slot} sz={sz} v={v}; not a v5 image?")
            if ver == 4:
                struct.pack_into("<I", sec, 8, 264)
                struct.pack_into("<I", sec, 12, 4)
                struct.pack_into("<I", sec, 256, crc32c(bytes(sec[:256])))
                sec[264:] = b"\x00" * (512 - 264)
            else:
                rec = bytearray(sec[:248])
                struct.pack_into("<I", rec, 8, 248)
                struct.pack_into("<I", rec, 12, 3)
                struct.pack_into("<I", rec, 232, 0)
                struct.pack_into("<I", rec, 236, 0)
                struct.pack_into("<I", rec, 240, crc32c(bytes(rec[:240])))
                struct.pack_into("<I", rec, 244, 0)
                sec = bytearray(512)
                sec[:248] = rec
            data[off:off + 512] = sec
            changed += 1
    path.write_bytes(data)
    print(f"patched {path} to old ext v{ver}: {changed} active slot(s) (primary 65536, secondary {sec_lba})")


if __name__ == "__main__":
    main()

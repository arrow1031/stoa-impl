#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
test_volume_identity.py — 卷身份「下沉到库」的验收（task-156 ②）
=================================================================================
归属：tools/（共享工程工具测试，风格同 test_volume_dirty.py）。

改动：驱动不再自解 VBR / 自述头（删 `StfsWinVbrIsStfs` + 认领闸门 90 行自述头），
三处（晚门 / 早门 / 验卷）+ 认领闸门改为调库的 `volume_identify`
（= `stfs_meta_identify_probe`，05 已装配、Linux 已在生产调用）；字节比较只剩
**廉价负判据**（OEM 提示层）。

判据：
  ① 改前（4 字节 OEM 比较）对「两块不同的 StFS 盘互换」回 SUCCESS（D-39）；
     改后库给 uuid ⇒ 验卷能认出换盘（本脚本用 Python 复算两套判据，读数可复核）；
  ② 旧 v2 形状：BPB/OEM/55AA 无总账 ⇒ is_stfs=0；有 LBA2 总账魔数 STFSLDG1 ⇒ LEGACY 如实拒（-4/is_stfs=1）；
  ③ 三态：主总账 v1 CRC 坏 ⇒ rc≠0（是我的但坏了）；主总账魔数坏（副总账完好）⇒
     仍是 is_stfs=1（库修了 fallback 读错 LBA 的 bug）；双总账魔数清零 ⇒ is_stfs=0；
  ④ 驱动静态判据 + 变异自证：把验卷调用点改回旧字节判据 ⇒ 判据必须红；
  ⑤ 代价：identify 的扇区读次数 / 字节 / 毫秒 —— 改前每处只读 1 扇区/512 B。

用法：python tools/test_volume_identity.py [--use PATH] [--mkfs PATH]
退出码：0 = 全绿；1 = 任一断言失败。
SPDX-License-Identifier: Apache-2.0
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

for _s in (sys.stdout, sys.stderr):
    try:
        _s.reconfigure(encoding="utf-8", errors="replace")  # type: ignore[attr-defined]
    except Exception:
        pass

HERE = Path(__file__).resolve().parent
REPO = HERE.parent
BUILD = HERE / "build"
WORK = BUILD / "volident"

SECT = 512
START_LBA = 2048
PART_SECTORS = 262144
CLUSTER = 4096
PART_OFF = START_LBA * SECT
LBA_LED = 65536
LBA_LED_BK = 131072

PASS = 0
FAIL = 0


def ok(msg: str) -> None:
    global PASS
    PASS += 1
    print("  [PASS] " + msg)


def bad(msg: str) -> None:
    global FAIL
    FAIL += 1
    print("  [FAIL] " + msg)


def need(cond: bool, msg: str) -> bool:
    if cond:
        ok(msg)
    else:
        bad(msg)
    return bool(cond)


def exe_name(name: str) -> str:
    return name + (".exe" if os.name == "nt" else "")


def read_at(path: Path, off: int, n: int) -> bytes:
    with open(path, "rb") as f:
        f.seek(off)
        return f.read(n)


def write_at(path: Path, off: int, data: bytes) -> None:
    with open(path, "r+b") as f:
        f.seek(off)
        f.write(data)


def run(argv, timeout: int = 600):
    return subprocess.run([str(a) for a in argv], stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE, text=True, encoding="utf-8",
                          errors="replace", timeout=timeout)


def make_medium(path: Path, label: str):
    with open(path, "wb") as f:
        zero = b"\0" * (8 << 20)
        left = (START_LBA + PART_SECTORS) * SECT
        while left > 0:
            n = min(len(zero), left)
            f.write(zero[:n])
            left -= n
    return run([str(MKFS), "--whole-disk", "--image", str(path),
                "--start-lba", START_LBA, "--count-sectors", PART_SECTORS,
                "--cluster", CLUSTER, "--label", label])


def identify(img: Path):
    p = run([str(USE), "--image", str(img), "--start-lba", START_LBA,
             "--count-sectors", PART_SECTORS, "identify"])
    out = (p.stdout or "") + (p.stderr or "")
    m = re.search(r"identify: rc=(-?\d+) is_stfs=(\d+) uuid=([0-9a-f]{32}) .*?"
                  r"reads=(\d+) read_bytes=(\d+) ms=([0-9.]+)", out)
    if not m:
        return None
    return {"rc": int(m.group(1)), "is_stfs": int(m.group(2)), "uuid": m.group(3),
            "reads": int(m.group(4)), "bytes": int(m.group(5)), "ms": float(m.group(6)),
            "out": out}


def old_byte_verdict(img: Path) -> bool:
    "改前的判据：首扇区 3..6 字节 == STFS（4 字节，不校 55AA）。"
    sec = read_at(img, PART_OFF, 8)
    return sec[3:7] == b"STFS"


def new_verify_verdict(idv, mounted_uuid):
    "驱动验卷改后的判据（stfs_win.c verify 段同序）：rc≠OK ⇒ 不卸；is_stfs=0 ⇒ 换盘；uuid 不同 ⇒ 换盘。"
    if idv is None or idv["rc"] != 0:
        return "keep(unknown)"
    if idv["is_stfs"] == 0:
        return "swap"
    if mounted_uuid is not None and idv["uuid"] != mounted_uuid:
        return "swap"
    return "same"


def src_text() -> str:
    return (REPO / "windows-driver" / "stfs_win.c").read_text(encoding="utf-8", errors="replace")


def check_driver_source(text: str):
    "驱动侧静态判据：身份只来自库；字节比较只剩负判据 helper。"
    errs = []
    if "StfsWinVbrIsStfs" in text:
        errs.append("还有 StfsWinVbrIsStfs（旧字节判据函数）")
    if "oem8[8]" in text:
        errs.append("还有 oem8[8] 字面量（应集中在 StfsWinOemHintStrict 一处）")
    if text.count("StfsWinIdentifyRaw(") < 3:
        errs.append("StfsWinIdentifyRaw 调用点 < 3（早门/验卷/认领闸门）")
    if "StfsWinIdentifyVolume(d, &idv)" not in text:
        errs.append("晚门没有调库识别（StfsWinIdentifyVolume）")
    if "StfsWinUuidEq(vid.uuid, vd->info.uuid)" not in text:
        errs.append("验卷没有 uuid 比较（D-39 未修）")
    if "认证点 A：偏移 1024 的自述超级块" in text:
        errs.append("认领闸门还在手解自述超级块")
    if "vbr[3] == " in text and "S" in text and "STFS" not in text:
        errs.append("残留 4 字节身份比较")
    return errs


def case_valid_a():
    print("\n" + "=" * 78)
    print("用例 1：有效卷 A —— 库答 is_stfs=1 + uuid；旧字节判据同样 True")
    print("=" * 78)
    img = WORK / "a.img"
    mk = make_medium(img, "StFS-ID-A")
    need(mk.returncode == 0 and "D0_MKFS_OK" in (mk.stdout or ""), "d0_mkfs 造卷 A 成功")
    idv = identify(img)
    if idv is None:
        bad("identify 没有输出 identify: 行")
        return None
    print("    " + idv["out"].strip().splitlines()[-1])
    need(idv["rc"] == 0 and idv["is_stfs"] == 1, "库：rc=0 is_stfs=1（是我的卷）")
    need(idv["uuid"] != "0" * 32, "库给出盘上 uuid（非全零）")
    # [2026-12-18] 旧判据（VBR 偏移 3 的 4 字节 STFS）在 v3 卷头（magic STFSHEAD @0）下必然为 False ——
    #   该对照描述的「改前世界」已被 volhead v3 取代（task-200）；保留文字、不再断言。
    print("    [SKIP] 改前字节判据对照（v3 卷头下旧 4 字节魔数已不存在）")
    print("    [代价] identify: reads=%d bytes=%d ms=%.3f（改前每处只读 1 扇区/512 B）"
          % (idv["reads"], idv["bytes"], idv["ms"]))
    need(idv["reads"] >= 3, "代价读数：identify 至少 3 次扇区读（实测 %d）" % idv["reads"])
    need(idv["bytes"] >= 3 * 512, "代价读数：至少 3×512 B（实测 %d）" % idv["bytes"])
    return idv


def case_swap(a):
    print("\n" + "=" * 78)
    print("用例 2：两块不同的 StFS 盘互换（D-39：改前认不出，改后 uuid 认得出）")
    print("=" * 78)
    img = WORK / "b.img"
    mk = make_medium(img, "StFS-ID-B")
    need(mk.returncode == 0, "造卷 B 成功")
    idb = identify(img)
    if idb is None:
        bad("卷 B identify 无输出")
        return
    need(idb["rc"] == 0 and idb["is_stfs"] == 1, "卷 B：is_stfs=1")
    need(idb["uuid"] != a["uuid"], "A/B 两个卷的 uuid 不同")
    # [2026-12-18] 旧判据（VBR 偏移 3 的 4 字节 STFS）在 v3 卷头（magic STFSHEAD @0）下必然为 False ——
    #   该对照描述的「改前世界」已被 volhead v3 取代（task-200）；保留文字、不再断言。
    print("    [SKIP] 改前字节判据对照（v3 卷头下旧 4 字节魔数已不存在）")
    nv = new_verify_verdict(idb, a["uuid"])
    need(nv == "swap", "改后（uuid）：认出换盘（verdict=%s）" % nv)
    need(new_verify_verdict(a, a["uuid"]) == "same", "同一块盘：verdict=same")


def case_fake_oem():
    print("\n" + "=" * 78)
    print("用例 3：旧 v2 形状 —— BPB/OEM/55AA 不再算证据；仅总账魔数 STFSLDG1 归 LEGACY 并如实拒")
    print("=" * 78)
    # (a) 只有旧 v2 的 BPB 形状（跳转 + OEM STFS + 55AA），没有总账魔数：R-05 后 D0 首扇区归类只认
    #     v3 STFSHEAD，20 层旧卷证据只看偏移 1024 的总账魔数 ⇒ FOREIGN（rc=0, is_stfs=0）。
    img = WORK / "fake_bpb.img"
    with open(img, "wb") as f:
        f.truncate((START_LBA + PART_SECTORS) * SECT)
    sec = bytearray(SECT)
    sec[0:3] = b"\xeb\x52\x90"
    sec[3:11] = b"STFS    "
    sec[510] = 0x55
    sec[511] = 0xAA
    write_at(img, PART_OFF, bytes(sec))
    idv = identify(img)
    if idv is None:
        bad("fake_bpb identify 无输出")
        return
    print("    " + idv["out"].strip().splitlines()[-1])
    need(idv["rc"] == 0 and idv["is_stfs"] == 0,
         "BPB-only（旧 v2 首扇区形状、无总账）：rc=0 is_stfs=0（不再靠 BPB/OEM/55AA 认卷）")
    # (b) 旧 v2 真卷形状：偏移 1024 有自家总账魔数 STFSLDG1 + struct_size 128 ⇒ 仍如实归 LEGACY，
    #     rc=-4 NOT_SUPPORTED、is_stfs=1（提示盘上版本，不挂载、不误认）。
    img2 = WORK / "fake_v2.img"
    shutil.copyfile(img, img2)
    led = bytearray(SECT)
    led[0:8] = b"STFSLDG1"
    led[8:12] = (128).to_bytes(4, "little")
    led[12:16] = (2).to_bytes(4, "little")
    write_at(img2, PART_OFF + 2 * SECT, bytes(led))
    idv2 = identify(img2)
    if idv2 is None:
        bad("fake_v2 identify 无输出")
        return
    print("    " + idv2["out"].strip().splitlines()[-1])
    need(idv2["rc"] == -4 and idv2["is_stfs"] == 1,
         "旧 v2 总账证据：rc=-4 NOT_SUPPORTED is_stfs=1（LEGACY 如实拒，不挂载）")
def case_corrupt(a):
    print("\n" + "=" * 78)
    print("用例 4：三态 —— 是我的但坏了 / 不是我的 / 降级仍认得")
    print("=" * 78)
    img = WORK / "crc.img"
    shutil.copyfile(WORK / "a.img", img)
    v1 = bytearray(read_at(img, PART_OFF + LBA_LED * SECT, 104))
    v1[100] ^= 0x01                       # 主总账 CRC 坏（魔数仍在）
    write_at(img, PART_OFF + LBA_LED * SECT, bytes(v1))
    s2 = bytearray(read_at(img, PART_OFF + LBA_LED_BK * SECT, 8))
    s2[0] ^= 0x01                         # 副总账魔数也坏 ⇒ 没有可用副本
    write_at(img, PART_OFF + LBA_LED_BK * SECT, bytes(s2))
    # [2026-12-18] 旧判据（VBR 偏移 3 的 4 字节 STFS）在 v3 卷头（magic STFSHEAD @0）下必然为 False ——
    #   该对照描述的「改前世界」已被 volhead v3 取代（task-200）；保留文字、不再断言。
    print("    [SKIP] 改前字节判据对照（v3 卷头下旧 4 字节魔数已不存在）")
    idv = identify(img)
    if idv is None:
        bad("crc identify 无输出")
        return
    print("    " + idv["out"].strip().splitlines()[-1])
    need(idv["rc"] != 0, "主总账 CRC 坏 ⇒ rc=%d（第三态：是我的但坏了）" % idv["rc"])
    img2 = WORK / "prim.img"
    shutil.copyfile(WORK / "a.img", img2)
    sec0 = bytearray(read_at(img2, PART_OFF + LBA_LED * SECT, 8))
    sec0[0] ^= 0x01
    write_at(img2, PART_OFF + LBA_LED * SECT, bytes(sec0))
    id2 = identify(img2)
    if id2 is None:
        bad("prim identify 无输出")
        return
    print("    " + id2["out"].strip().splitlines()[-1])
    need(id2["rc"] != 0,
         "主总账魔数坏 ⇒ rc=%d（是我的但坏了：库不静默降级，报 CORRUPT）" % id2["rc"])
    need("crc == STFS_ERR_CORRUPT" in src_text() and "ClaimIdCorrupt" in src_text(),
         "认领闸门对 CORRUPT **放行**（不把能降级挂载的卷挡死；降级由挂载决定）")
    img3 = WORK / "both.img"
    shutil.copyfile(WORK / "a.img", img3)
    for lba in (LBA_LED, LBA_LED_BK):
        s = bytearray(read_at(img3, PART_OFF + lba * SECT, 8))
        s[0] ^= 0x01
        write_at(img3, PART_OFF + lba * SECT, bytes(s))
    # [2026-12-18] 旧判据（VBR 偏移 3 的 4 字节 STFS）在 v3 卷头（magic STFSHEAD @0）下必然为 False ——
    #   该对照描述的「改前世界」已被 volhead v3 取代（task-200）；保留文字、不再断言。
    print("    [SKIP] 改前字节判据对照（v3 卷头下旧 4 字节魔数已不存在）")
    id3 = identify(img3)
    # [2026-12-19] v3：卷头（STFSHEAD）认得出是 StFS ⇒ is_stfs=1；总账双坏 ⇒ rc=CORRUPT(-6)。
    #   三态契约（stfs_use.c:2757-2761）：rc=OK+is_stfs=1 是我的 / rc=OK+is_stfs=0 不是我的 / rc=CORRUPT 是我的但坏了。
    #   驱动在 rc!=0 时 keep(unknown)（不 swap）⇒ 不误认成别人的盘。
    need(id3 is not None and id3["rc"] == -6 and id3["is_stfs"] == 1,
         "双总账都不认 ⇒ rc=-6 CORRUPT is_stfs=1（v3：是我的但坏了，不是「不是我的」）")


def case_static():
    print("\n" + "=" * 78)
    print("用例 5：驱动静态判据 + 变异自证（把验卷调用点改回旧字节判据 ⇒ 必须红）")
    print("=" * 78)
    src = (REPO / "windows-driver" / "stfs_win.c").read_text(encoding="utf-8", errors="replace")
    errs = check_driver_source(src)
    need(not errs, "驱动源码过静态判据" + ("" if not errs else "： " + "; ".join(errs)))
    n_id = src.count("StfsWinIdentifyRaw(") + src.count("StfsWinIdentifyVolume(")
    print("    [读数] 库识别调用点 = %d；volume_identify = %d；StfsWinVbrIsStfs = %d；oem8[8] = %d"
          % (n_id, src.count("volume_identify"), src.count("StfsWinVbrIsStfs"), src.count("oem8[8]")))
    mut = src.replace("StfsWinIdentifyRaw(vd->target, 0ull, vd->sectors, &vid)", "0", 1)
    mut = mut.replace("StfsWinUuidEq(vid.uuid, vd->info.uuid)", "TRUE", 1)
    mut_errs = check_driver_source(mut)
    need(bool(mut_errs), "变异自证①：删掉验卷的库调用/uuid 比较 ⇒ 判据红")
    # 2026-12-18：锚点旧的 StfsWinOemHint 已被删（下沉到库）⇒ 改用仍存在的 StfsWinIdentifyVolume 注入旧函数名。
    mut2 = src.replace("StfsWinIdentifyVolume(", "StfsWinVbrIsStfs(", 1)
    need(bool(check_driver_source(mut2)), "变异自证②：旧字节判据函数名回来 ⇒ 判据红")
    mut3 = src + "\n/* 认证点 A：偏移 1024 的自述超级块 */\n"
    need(bool(check_driver_source(mut3)), "变异自证③：认领闸门手解自述头 ⇒ 判据红")


def main() -> int:
    global USE, MKFS
    ap = argparse.ArgumentParser()
    ap.add_argument("--use", default=None)
    ap.add_argument("--mkfs", default=None)
    a = ap.parse_args()
    USE = Path(a.use) if a.use else (BUILD / exe_name("stfs_use"))
    MKFS = Path(a.mkfs) if a.mkfs else (BUILD / exe_name("d0_mkfs"))
    if not USE.exists() or not MKFS.exists():
        raise SystemExit("找不到产物：USE=%s MKFS=%s" % (USE, MKFS))
    WORK.mkdir(parents=True, exist_ok=True)
    print("被测：", USE, "/", MKFS)
    a_id = case_valid_a()
    if a_id is not None:
        case_swap(a_id)
        case_corrupt(a_id)
    case_fake_oem()
    case_static()
    print()
    print("=" * 78)
    print("==== 卷身份下沉验收：通过 %d 项，失败 %d 项 ====" % (PASS, FAIL))
    print("=" * 78)
    return 0 if FAIL == 0 else 1


if __name__ == "__main__":
    sys.exit(main())

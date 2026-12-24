#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
test_volume_dirty.py — `FSCTL_IS_VOLUME_DIRTY` 的**库侧判定**端到端验收
=================================================================================
归属：tools/（共享工程工具测试，风格同 test_selfheal_1a.py / use_e2e.py）。

裁定（人类 2026-12-14 23:54）：「不要把那么多事情推给驱动这个薄层，库得补补课」。
⇒ 判定的**唯一实现点**在 40 的挂载面；驱动只做一次库调用 + 把答案填进 FSCTL 输出。

验收对象（docs/FUNCTION-MATRIX-2026-12-14.md 的 P-07 / B-01）：
  ① 改前读数：同一份「上次崩了」的镜像，改前恒 0（假绿）；改后库答 FROM_CRASH；
  ② 判据：主总账不可用 / 两份副本不同代 / 副总账读不回 / 扩展读不回 ⇒ FROM_CRASH；
     干净卷 ⇒ CLEAN；**显式跳过恢复** ⇒ UNKNOWN + needs_replay=1（不许声称干净）；
  ③ 变异自证：`-DSTFS_META_TEST_DIRTY_VERDICT_CLEAN` 把**库**的判定改成恒干净 ⇒
     同一份损坏镜像回 CLEAN/0（驱动只转发，所以输出必然跟着变 0）；
  ④ 清除负对照：可写挂载会就地修好落後的副副本，**同一挂载期内**库仍答 FROM_CRASH；
     盘修好之后的下一次挂载才回 CLEAN（状态跟着盘上事实走，没有"自动清位"）。
  ⑤ 静态转发判据：`stfs_win.c` 的 FSCTL 分支必须只有 `volume_state()` + `*v = vs.dirty`，
     **不许**再出现 `STFS_VOLATTR_DIRTY_FROM_CRASH` 的位测试（= 判断跑回了驱动）。

「模拟上次崩」的构造（可复核，按 LBA 精确改字节 + 重算 CRC32C）：
  · 主总账 v1 前缀：分区内 LBA 65536，魔数改 1 位 ⇒ CRC 不过；
  · 扩展记录：LBA 65537 / 65538（主）与 131073 / 131074（副）魔数清零；
  · 半写窗口：v1 `txn_id`(+24) 与扩展 `txn_id`(+16) 各 +1 并重算两处 CRC，
    副总账（LBA 131072）保持旧代。

用法：
    python tools/test_volume_dirty.py              # 构建基线 + 变异体，跑全部用例
    python tools/test_volume_dirty.py --no-build   # 用现有产物
    python tools/test_volume_dirty.py --no-build --exe <改前产物>   # 改前读数（老产物）
退出码：0 = 全绿；1 = 任一断言失败（完整输出不吞）。

SPDX-License-Identifier: Apache-2.0
"""

from __future__ import annotations

import argparse
import hashlib
import os
import re
import shutil
import struct
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parent
BUILD = HERE / "build"
WORK = BUILD / "volumedirty"

SECT = 512
START_LBA = 2048
PART_SECTORS = 262144
CLUSTER = 4096
LABEL = "StFS-DIRT"
PART_OFF = START_LBA * SECT

LBA_LED = 65536
LBA_LED_BK = 131072

V1_BYTES = 104
V1_TXN_OFF = 24
V1_CRC_OFF = 100
EXT_TXN_OFF = 16
EXT_CRC_OFF = 240

DIRTY_CLEAN = 0
DIRTY_FROM_CRASH = 1
DIRTY_UNKNOWN = 2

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


_CRC = []
for _i in range(256):
    _c = _i
    for _ in range(8):
        _c = (_c >> 1) ^ (0x82F63B78 if (_c & 1) else 0)
    _CRC.append(_c)


def crc32c(data: bytes) -> int:
    c = 0xFFFFFFFF
    for b in data:
        c = _CRC[(c ^ b) & 0xFF] ^ (c >> 8)
    return c ^ 0xFFFFFFFF


def read_at(path: Path, off: int, n: int) -> bytes:
    with open(path, "rb") as f:
        f.seek(off)
        return f.read(n)


def write_at(path: Path, off: int, data: bytes) -> None:
    with open(path, "r+b") as f:
        f.seek(off)
        f.write(data)


def sha(path: Path) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def exe_name(name: str) -> str:
    return name + (".exe" if os.name == "nt" else "")


def run(argv):
    return subprocess.run([str(a) for a in argv], stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE, text=True, encoding="utf-8",
                          errors="replace", timeout=600)


def make_medium(path: Path, part_sectors: int = PART_SECTORS):
    """物化零填充镜像再 d0_mkfs（懒镜像会撞 20 的 100 ms 超时）。"""
    disk_sectors = START_LBA + part_sectors
    with open(path, "wb") as f:
        zero = b"\0" * (8 << 20)
        left = disk_sectors * SECT
        while left > 0:
            n = min(len(zero), left)
            f.write(zero[:n])
            left -= n
    return run([BUILD / exe_name("d0_mkfs"), "--whole-disk", "--image", path,
                "--start-lba", START_LBA, "--count-sectors", part_sectors,
                "--cluster", CLUSTER, "--label", LABEL])


def use(exe: Path, img: Path, *args: str, part_sectors: int = PART_SECTORS):
    return run([exe, "--image", img, "--start-lba", START_LBA,
                "--count-sectors", part_sectors, *args])


def parse(text: str):
    """返回 (vol_attrs, verdict, dirty, needs_replay)。老产物没有库结论行 ⇒ None。"""
    attrs = None
    verdict = None
    dirty = None
    replay = None
    for line in text.splitlines():
        s = line.strip()
        if "vol_attrs=0x" in s and attrs is None:
            attrs = int(s.split("vol_attrs=0x", 1)[1].split()[0], 16)
        if s.startswith("dirty: verdict=") or s.startswith("volinfo-lib: verdict="):
            body = s.split(":", 1)[1]   # "dirty: verdict=… dirty=… reasons=… needs_replay=…"
            parts = dict(kv.split("=", 1) for kv in body.split() if "=" in kv)
            verdict = int(parts.get("verdict", "0"))
            dirty = int(parts.get("dirty", "0"))
            replay = int(parts.get("needs_replay", "0"))
    return attrs, verdict, dirty, replay


def probe(exe: Path, img: Path, *extra: str, part_sectors: int = PART_SECTORS, rw: bool = False):
    """跑一次挂载并读结论。返回 dict。"""
    if rw:
        p = use(exe, img, "volinfo", "rw", *extra, part_sectors=part_sectors)
    else:
        p = use(exe, img, "probe", *extra, part_sectors=part_sectors)
    out = (p.stdout or "") + (p.stderr or "")
    attrs, verdict, dirty, replay = parse(out)
    if dirty is None:
        # 老产物（改前）：驱动侧的旧判断 = 两个 vol_attrs 位的并集。
        dirty = 1 if (attrs is not None and (attrs & ((1 << 10) | (1 << 12)))) else 0
    return {"rc": p.returncode, "attrs": attrs, "verdict": verdict,
            "dirty": dirty, "needs_replay": replay, "out": out}


def fix_v1_crc(sec: bytearray) -> None:
    struct.pack_into("<I", sec, V1_CRC_OFF, crc32c(bytes(sec[:V1_CRC_OFF])))


def fix_ext_crc(sec: bytearray) -> None:
    struct.pack_into("<I", sec, EXT_CRC_OFF, crc32c(bytes(sec[:EXT_CRC_OFF])))


def corrupt_primary_v1(img: Path) -> None:
    sec = bytearray(read_at(img, PART_OFF + LBA_LED * SECT, V1_BYTES))
    sec[0] ^= 0x01
    write_at(img, PART_OFF + LBA_LED * SECT, bytes(sec))


def corrupt_all_ext(img: Path) -> None:
    for lba in (LBA_LED, LBA_LED_BK):
        for slot in (1, 2):
            write_at(img, PART_OFF + (lba + slot) * SECT, b"\0" * 8)


def make_torn(img: Path) -> int:
    v1 = bytearray(read_at(img, PART_OFF + LBA_LED * SECT, V1_BYTES))
    txn = struct.unpack_from("<Q", v1, V1_TXN_OFF)[0]
    struct.pack_into("<Q", v1, V1_TXN_OFF, txn + 1)
    fix_v1_crc(v1)
    write_at(img, PART_OFF + LBA_LED * SECT, bytes(v1))
    ext = bytearray(read_at(img, PART_OFF + (LBA_LED + 1) * SECT, 248))
    struct.pack_into("<Q", ext, EXT_TXN_OFF, txn + 1)
    fix_ext_crc(ext)
    write_at(img, PART_OFF + (LBA_LED + 1) * SECT, bytes(ext))
    return txn


def case_clean(exe: Path, mutant, base: Path) -> None:
    print("\n" + "=" * 78)
    print("用例 1：干净卷（必须 CLEAN/0；probe 零写）")
    print("=" * 78)
    img = WORK / "clean.img"
    shutil.copyfile(base, img)
    h0 = sha(img)
    r = probe(exe, img)
    print("    " + r["out"].strip().replace("\n", "\n    ")[-500:])
    need(r["rc"] == 0, "probe 挂载成功")
    need(r["dirty"] == 0, "库答 dirty=0（verdict=%s）" % r["verdict"])
    need(r["verdict"] in (None, DIRTY_CLEAN), "verdict=CLEAN（或老产物无此字段）")
    need(sha(img) == h0, "probe 零写：镜像 sha256 未变")
    if mutant:
        rm = probe(mutant, img)
        need(rm["dirty"] == 0, "变异档（库判定恒干净）在干净卷上同样 0（负对照）")


def case_primary_corrupt(exe: Path, mutant, base: Path) -> None:
    print("\n" + "=" * 78)
    print("用例 2：主总账 v1 前缀 CRC 不过（「上次崩了」最直白形态）")
    print("=" * 78)
    img = WORK / "ledbad.img"
    shutil.copyfile(base, img)
    corrupt_primary_v1(img)
    r = probe(exe, img)
    print("    " + r["out"].strip().replace("\n", "\n    ")[-700:])
    need(r["rc"] == 0, "允许降级时仍挂上")
    need(r["dirty"] == 1, "库答 dirty=1（verdict=%s）" % r["verdict"])
    if mutant:
        img2 = WORK / "ledbad-m.img"
        shutil.copyfile(base, img2)
        corrupt_primary_v1(img2)
        rm = probe(mutant, img2)
        need(rm["dirty"] == 0,
             "变异自证：库判定改成恒干净 ⇒ 同一份损坏回 0（驱动只转发）")


def case_ext_corrupt(exe: Path, mutant, base: Path) -> None:
    print("\n" + "=" * 78)
    print("用例 3：两份扩展记录都读不回（探测失败 ⇒ 不许声称干净）")
    print("=" * 78)
    img = WORK / "extbad.img"
    shutil.copyfile(base, img)
    corrupt_all_ext(img)
    r = probe(exe, img)
    print("    " + r["out"].strip().replace("\n", "\n    ")[-700:])
    need(r["rc"] == 0, "扩展读不回时仍能挂上（只读降级）")
    need(r["dirty"] == 1, "库答 dirty=1（verdict=%s）" % r["verdict"])
    need(r["verdict"] in (None, DIRTY_FROM_CRASH), "verdict=FROM_CRASH（或老产物）")
    if mutant:
        img2 = WORK / "extbad-m.img"
        shutil.copyfile(base, img2)
        corrupt_all_ext(img2)
        rm = probe(mutant, img2)
        need(rm["dirty"] == 0, "变异自证：库判定恒干净 ⇒ 回 0")


def case_torn(exe: Path, mutant, base: Path) -> None:
    print("\n" + "=" * 78)
    print("用例 4：半写窗口（主总账已到下一代、副总账仍旧代）")
    print("=" * 78)
    img = WORK / "torn.img"
    shutil.copyfile(base, img)
    txn = make_torn(img)
    print("    构造：v1/扩展 txn_id %d→%d（两处 CRC 已重算），副总账保持旧代" % (txn, txn + 1))
    r = probe(exe, img)
    print("    " + r["out"].strip().replace("\n", "\n    ")[-700:])
    need(r["rc"] == 0, "只读挂载成功（分叉只报警、不拒挂）")
    need(r["dirty"] == 1, "库答 dirty=1（verdict=%s）" % r["verdict"])
    if mutant:
        img2 = WORK / "torn-m.img"
        shutil.copyfile(base, img2)
        make_torn(img2)
        rm = probe(mutant, img2)
        need(rm["dirty"] == 0, "变异自证：库判定恒干净 ⇒ 回 0")


def case_secondary_corrupt(exe: Path, mutant, base: Path) -> None:
    print("\n" + "=" * 78)
    print("用例 5：副总账 v1 读不回（冗余副本整块不可用）")
    print("=" * 78)
    img = WORK / "ledbkbad.img"
    shutil.copyfile(base, img)
    sec = bytearray(read_at(img, PART_OFF + LBA_LED_BK * SECT, V1_BYTES))
    sec[0] ^= 0x01
    write_at(img, PART_OFF + LBA_LED_BK * SECT, bytes(sec))
    r = probe(exe, img)
    print("    " + r["out"].strip().replace("\n", "\n    ")[-700:])
    need(r["rc"] == 0, "只读挂载成功（主副本可信）")
    need(r["dirty"] == 1, "库答 dirty=1（verdict=%s）" % r["verdict"])
    if mutant:
        img2 = WORK / "ledbkbad-m.img"
        shutil.copyfile(base, img2)
        sec2 = bytearray(read_at(img2, PART_OFF + LBA_LED_BK * SECT, V1_BYTES))
        sec2[0] ^= 0x01
        write_at(img2, PART_OFF + LBA_LED_BK * SECT, bytes(sec2))
        rm = probe(mutant, img2)
        need(rm["dirty"] == 0, "变异自证：库判定恒干净 ⇒ 回 0")


def case_skip_recovery(exe: Path, mutant, base: Path) -> None:
    print("\n" + "=" * 78)
    print("用例 6：**显式跳过恢复** ⇒ 库答 UNKNOWN + needs_replay=1（NEEDS_REPLAY 的生产者）")
    print("=" * 78)
    img = WORK / "skiprec.img"
    shutil.copyfile(base, img)
    r = probe(exe, img, "--skip-recovery")
    print("    " + r["out"].strip().replace("\n", "\n    ")[-600:])
    need(r["rc"] == 0, "跳过恢复仍能挂上（不把用户数据锁死）")
    need(r["dirty"] == 1, "库答 dirty=1（跳过恢复 ⇒ 不许声称干净）")
    need(r["verdict"] in (None, DIRTY_UNKNOWN), "verdict=UNKNOWN（或老产物无此字段）")
    need(r["needs_replay"] in (None, 1), "needs_replay=1（未重放）")
    if mutant:
        rm = probe(mutant, img, "--skip-recovery")
        need(rm["dirty"] == 0, "变异自证：库判定恒干净 ⇒ 跳过恢复也回 0")


def case_repair_does_not_clear(exe: Path, base: Path) -> None:
    print("\n" + "=" * 78)
    print("用例 7：清除负对照 —— RW 挂载就地修好副副本，**同一挂载期内不许回 CLEAN**")
    print("=" * 78)
    img = WORK / "torn-rw.img"
    shutil.copyfile(base, img)
    make_torn(img)
    r = probe(exe, img, rw=True)
    print("    " + r["out"].strip().replace("\n", "\n    ")[-900:])
    need(r["rc"] == 0, "volinfo rw：可写挂载成功")
    need(r["dirty"] == 1, "修完之后同一挂载期仍 dirty=1（verdict=%s）" % r["verdict"])
    r2 = probe(exe, img)
    need(r2["rc"] == 0, "修好之后的下一次挂载成功")
    need(r2["dirty"] == 0 and r2["verdict"] in (None, DIRTY_CLEAN),
         "盘修好之后的下一次挂载 CLEAN（状态跟盘走，不是清位）")


def case_static_forward() -> None:
    print("\n" + "=" * 78)
    print("用例 8：静态转发判据（驱动的 FSCTL 分支里不许再有判断）")
    print("=" * 78)
    src = (REPO / "windows-driver" / "stfs_win.c").read_text(encoding="utf-8", errors="replace")
    m = re.search(r"if \(code == FSCTL_IS_VOLUME_DIRTY\) \{(.*?)\n        \} else if \(code == FSCTL_MARK_VOLUME_DIRTY\)",
                  src, re.S)
    need(m is not None, "找得到 FSCTL_IS_VOLUME_DIRTY 分支")
    if m is None:
        return
    body = m.group(1)
    need("volume_state(" in body, "分支里有**一次库调用**（volume_state）")
    need("*v = vs.dirty;" in body, "答案直接取自库的字段（*v = vs.dirty）")
    need("STFS_VOLATTR_DIRTY_FROM_CRASH" not in body,
         "分支里**没有** vol_attrs 位测试（判断没有跑回驱动）")
    need("NEEDS_REPLAY" not in body, "分支里没有 NEEDS_REPLAY 位合并")


def build_all(exe_override):
    py = sys.executable
    print("=== 0. 构建（基线 + 变异体 + d0_mkfs）===")
    for script in ("build_stfs_use.py", "build_d0_mkfs.py"):
        r = run([py, HERE / script])
        if r.returncode != 0:
            print((r.stdout or "")[-2000:])
            raise SystemExit(2)
    exe = BUILD / exe_name("stfs_use")
    mutant = BUILD / exe_name("stfs_use_libclean")
    old = os.environ.get("STFS_BUILD_OUT")
    os.environ["STFS_BUILD_OUT"] = str(mutant)
    r = run([py, HERE / "build_stfs_use.py", "--define", "STFS_META_TEST_DIRTY_VERDICT_CLEAN"])
    if old is None:
        del os.environ["STFS_BUILD_OUT"]
    else:
        os.environ["STFS_BUILD_OUT"] = old
    if r.returncode != 0:
        print((r.stdout or "")[-2000:])
        raise SystemExit(2)
    print("基线  =", exe)
    print("变异体 =", mutant, "（-DSTFS_META_TEST_DIRTY_VERDICT_CLEAN）")
    return exe, mutant


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--no-build", action="store_true")
    ap.add_argument("--exe", default=None, help="被测产物（默认为 tools/build/stfs_use）")
    a = ap.parse_args()

    if a.no_build:
        exe = Path(a.exe).resolve() if a.exe else BUILD / exe_name("stfs_use")
        mutant = None if a.exe else BUILD / exe_name("stfs_use_libclean")
        if mutant is not None and not mutant.exists():
            mutant = None
    else:
        exe, mutant = build_all(a.exe)
    if not exe.exists():
        raise SystemExit("找不到被测产物：%s" % exe)

    WORK.mkdir(parents=True, exist_ok=True)
    base = WORK / "base.img"
    if not base.exists():
        print("=== 1. 造基准介质（d0_mkfs --whole-disk）===")
        mk = make_medium(base)
        if mk.returncode != 0 or "D0_MKFS_OK" not in (mk.stdout or ""):
            print("d0_mkfs 失败：", (mk.stdout or "")[-1500:])
            return 2

    print("被测产物：", exe)
    print("变异档  ：", mutant)
    case_clean(exe, mutant, base)
    case_primary_corrupt(exe, mutant, base)
    case_ext_corrupt(exe, mutant, base)
    case_torn(exe, mutant, base)
    case_secondary_corrupt(exe, mutant, base)
    case_skip_recovery(exe, mutant, base)
    if mutant and a.exe is None:
        case_repair_does_not_clear(exe, base)
    case_static_forward()

    print()
    print("=" * 78)
    print("==== 卷脏位（库侧判定）验收：通过 %d 项，失败 %d 项 ====" % (PASS, FAIL))
    print("=" * 78)
    return 0 if FAIL == 0 else 1


if __name__ == "__main__":
    sys.exit(main())

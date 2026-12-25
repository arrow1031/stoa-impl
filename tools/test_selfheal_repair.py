#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
test_selfheal_repair.py — SELFHEAL 阶段 4 修复引擎（修复 CLI）的端到端判据
=====================================================================================
被测：tools/stfs_image repair <img> [--fix]（tools/stfs_image.c 的 cmd_repair）
  ① 健康卷：dry-run 退出 0、零写；--fix 退出 0、result OK；
  ② 主总账坏、副总账好：verify 红 → repair（无 --fix）红且零写 → --fix 绿
     （显式 ledger_repair(PRIMARY)）→ 再 verify 绿；
  ③ 引导表主副皆坏（身份/总账都在）：--fix 判红 ⇒ attr_mark(set DIRTY_FROM_CRASH) 写入
     vol_attrs（info 可见）→ 恢复引导表后 --fix 判绿 ⇒ attr_mark(clear DIRTY) 清位；
  ④ 负对照：不 --fix 的同一份损坏镜像仍然红且 sha256 不变。
用法：python tools/test_selfheal_repair.py
SPDX-License-Identifier: Apache-2.0
"""
from __future__ import annotations

import hashlib
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
EXE = HERE / "build" / ("stfs_image.exe" if sys.platform == "win32" else "stfs_image")
WORK = HERE / "build" / "selfheal_repair"
SECT = 512
SECTORS = 262144
LBA_LED = 65536
LBA_LED_BK = 131072
LBA_BOOT = 66048
LBA_BOOT_BK = 131584
DIRTY_BIT = 0x400  # STFS_VOLATTR_DIRTY_FROM_CRASH = 1<<10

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


def sha(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def run(args):
    r = subprocess.run([str(EXE)] + [str(a) for a in args], capture_output=True)
    out = (r.stdout + r.stderr).decode("utf-8", "replace")
    return r.returncode, out


def make_image(dst, pristine):
    with open(pristine, "rb") as f:
        data = f.read()
    with open(dst, "wb") as f:
        f.write(data)


def zero_at(path, lba, n=8):
    with open(path, "r+b") as f:
        f.seek(lba * SECT)
        f.write(b"\x00" * n)


def copy_at(dst, src, lba, count=1):
    with open(src, "rb") as f:
        f.seek(lba * SECT)
        data = f.read(count * SECT)
    with open(dst, "r+b") as f:
        f.seek(lba * SECT)
        f.write(data)


def vol_attrs(out):
    for line in out.splitlines():
        if "volume: vol_attrs=" in line:
            tok = line.split("vol_attrs=")[1].split()[0]
            return int(tok, 16)
    return None


def main():
    print("构建 stfs_image（内容指纹未变则秒过）…")
    r = subprocess.run([sys.executable, str(HERE / "build.py")])
    if r.returncode != 0 or not EXE.is_file():
        raise SystemExit("stfs_image 构建失败")
    WORK.mkdir(parents=True, exist_ok=True)

    pristine = WORK / "pristine.img"
    with open(pristine, "wb") as f:
        f.truncate(SECTORS * SECT)
    rc, out = run(["format", pristine, "--cluster", "4096", "--label", "SH-REP"])
    need(rc == 0 and "FORMAT_OK" in out, "前置：完整格式化一份参考镜像")

    # ① 健康卷
    img = WORK / "healthy.img"
    make_image(img, pristine)
    h0 = sha(img)
    rc, out = run(["repair", img])
    need(rc == 0 and "dry-run" in out, "① 健康卷 dry-run 退出 0（只报）")
    need("dry-run ⇒ 零写" in out and sha(img) == h0, "① dry-run 零写（sha256 不变）")
    rc, out = run(["repair", img, "--fix"])
    need(rc == 0 and "result OK" in out, "① 健康卷 --fix 退出 0 / result OK")
    rc2, out2 = run(["verify", img])
    need(rc2 == 0, "① 健康卷 verify 仍绿")

    # ② 主总账坏、副总账好
    img = WORK / "primary_bad.img"
    make_image(img, pristine)
    zero_at(img, LBA_LED, 8)
    rc, out = run(["verify", img])
    need(rc != 0, "② 修前：主总账坏 ⇒ verify 红（rc=%d）" % rc)
    h1 = sha(img)
    rc, out = run(["repair", img])
    need(rc != 0 and "PROBLEM" in out, "② 负对照：不 --fix ⇒ 仍判红（rc=%d）" % rc)
    need(sha(img) == h1, "② 负对照：dry-run 零写（sha256 不变）")
    rc, out = run(["repair", img, "--fix"])
    need(rc == 0 and "result OK" in out, "② --fix 修复成功（result OK）")
    need("ledger_repair(PRIMARY)" in out and "repaired=1" in out,
         "② 显式修复主总账（ledger_repair(PRIMARY) repaired=1）")
    rc, out = run(["verify", img])
    need(rc == 0, "② 修后：verify 绿（rc=%d）" % rc)
    need(sha(img) != h1, "② 修复确实写了盘（sha256 变了）")

    # ③ 引导表主副皆坏：判红 ⇒ attr_mark 置 DIRTY；恢复后判绿 ⇒ attr_mark 清 DIRTY
    img = WORK / "boot_bad.img"
    make_image(img, pristine)
    zero_at(img, LBA_BOOT, SECT)
    zero_at(img, LBA_BOOT_BK, SECT)
    h0 = sha(img)
    rc, out = run(["repair", img])
    need(rc != 0 and "PROBLEM" in out and sha(img) == h0,
         "③ 负对照：引导表坏 dry-run 判红且零写")
    rc, out = run(["repair", img, "--fix"])
    need(rc != 0 and "attr_mark(set DIRTY) rc=0 wrote=1" in out and "result PROBLEM" in out,
         "③ 判红 ⇒ attr_mark 显式置 DIRTY_FROM_CRASH（wrote=1 / result PROBLEM）")
    rc, out = run(["info", img])
    va = vol_attrs(out)
    need(va is not None and (va & DIRTY_BIT) != 0, "③ 盘上 vol_attrs 可见 DIRTY_FROM_CRASH（0x%X）" % (va or 0))
    # 恢复引导表（从 pristine 拷回两个扇区）→ 再修：应判绿并显式清位。
    copy_at(img, pristine, LBA_BOOT, 1)
    copy_at(img, pristine, LBA_BOOT_BK, 1)
    rc, out = run(["repair", img, "--fix"])
    need(rc == 0 and "attr_mark(clear DIRTY) rc=0 wrote=1" in out and "result OK" in out,
         "③ 恢复后判绿 ⇒ attr_mark 显式清位（wrote=1 / result OK）")
    rc, out = run(["info", img])
    va = vol_attrs(out)
    need(va is not None and (va & DIRTY_BIT) == 0, "③ 清位已落盘（vol_attrs 不再含 DIRTY_FROM_CRASH）")
    rc, out = run(["repair", img, "--fix"])
    need(rc == 0 and "attr_mark(clear DIRTY) rc=0 wrote=0" in out,
         "③ 已清后再修：幂等零写（wrote=0）")

    print("== 结果：PASS=%d FAIL=%d ==" % (PASS, FAIL))
    return 0 if FAIL == 0 else 1


if __name__ == "__main__":
    sys.exit(main())

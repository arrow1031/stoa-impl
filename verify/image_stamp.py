#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""image_stamp.py — 镜像 ↔ 工具/布局 版本旁注（B7「总账 88→104」的教训）

为什么需要：B7 把总账从 88 字节加宽到 104 字节，却**没有抬 STFS_JOURNAL_FORMAT_VERSION**
（`50-日志体系与恢复/stfs_journal_layout.h:82` 至今是 1u），旧镜像在运行时只会表现成
CORRUPT —— 看起来像"文件系统坏了"，实际是"镜像与工具不是同一版"。

所以旁注不能只记版本号，必须记**结构指纹**：
  journal_format / boot_entries / ledger_bytes / boot_table_bytes / entry_bytes
这些值由一段**真编译**的 C 探针从当前头文件取（不靠正则解析头文件，避免二次漂移）。

用法：
  python verify/image_stamp.py --write --image X.img     # 造完镜像后写旁注
  python verify/image_stamp.py --image X.img             # 开跑前比对（不一致 ⇒ 退出码 2）
  python verify/image_stamp.py --print                   # 只看当前工具的结构指纹
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import subprocess
import sys
import tempfile
import time
from pathlib import Path
# 临时目录统一走 verify/_tmpdir.py（0700 在受限令牌下不可用；见 verify/check_selftest_tmp.py）
# **自举**（统一写法，2026-11-13 Lead 派单）：`import _tmpdir` 只在"脚本目录恰好在 sys.path[0]"
# 时成立；被 `runpy`/别的包装器从别处调用就会 `ModuleNotFoundError`（drv-win 已经被咬过一次）。
# 这类"只在某种跑法下才炸"的缺陷靠人记不住 ⇒ 由 `check_selftest_tmp.py` 扫全仓强制。
import sys as _sys
import pathlib as _pl
_sys.path.insert(0, str(_pl.Path(__file__).resolve().parent))
import _tmpdir

REPO = Path(__file__).resolve().parent.parent
INC = [REPO / "fs-api-design", REPO / "20-兼容层与安全路径",
       REPO / "50-日志体系与恢复", REPO / "30-存储抽象层"]

PROBE = r"""
#include <stdio.h>
#include "stfs_disk_layout.h"
#include "stfs_journal_layout.h"
int main(void)
{
    printf("journal_format=%u\n", (unsigned)STFS_JOURNAL_FORMAT_VERSION);
    printf("boot_entries=%u\n", (unsigned)STFS_SAFE_BOOT_ENTRIES);
    printf("ledger_bytes=%u\n", (unsigned)sizeof(stfs_disk_ledger_t));
    printf("boot_table_bytes=%u\n", (unsigned)sizeof(stfs_disk_boot_table_t));
    printf("entry_bytes=%u\n", (unsigned)sizeof(stfs_safe_boot_entry_t));
    return 0;
}
"""


def find_zig() -> str:
    env = os.environ.get("ZIG")
    if env and Path(env).exists():
        return env
    for cand in (REPO / ".tools/ziglang/zig.exe", REPO.parent / ".tools/ziglang/zig.exe",
                 REPO / ".tools/ziglang/zig"):
        if cand.exists():
            return str(cand)
    raise SystemExit("找不到 zig（设 ZIG 或放到 <仓库>/.tools/ziglang/）")


def current_fingerprint() -> dict:
    """真编译一个探针，读出当前头文件的**结构指纹**（不解析文本）。"""
    zig = find_zig()
    with _tmpdir.tmpdir(prefix="stfs-stamp-") as td:
        src = Path(td) / "probe.c"
        exe = Path(td) / ("probe.exe" if os.name == "nt" else "probe")
        src.write_text(PROBE, encoding="utf-8")
        cmd = [zig, "cc", "-std=c11", "-O0", "-o", str(exe), str(src)]
        for inc in INC:
            cmd += ["-I", str(inc)]
        r = subprocess.run(cmd, capture_output=True, text=True)
        if r.returncode != 0:
            raise SystemExit("结构指纹探针编译失败：\n" + (r.stderr or r.stdout)[-1500:])
        out = subprocess.run([str(exe)], capture_output=True, text=True).stdout
    fp = {}
    for line in out.splitlines():
        if "=" in line:
            k, v = line.split("=", 1)
            try:
                fp[k.strip()] = int(v.strip())
            except ValueError:
                fp[k.strip()] = v.strip()
    return fp


def tool_sha256() -> str:
    exe = REPO / "tools" / "build" / ("stfs_image" + (".exe" if os.name == "nt" else ""))
    if not exe.exists():
        return ""
    h = hashlib.sha256()
    with open(exe, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()[:16]


def stamp_path(image: Path) -> Path:
    return image.with_suffix(image.suffix + ".stamp.json")


def write_stamp(image: Path) -> dict:
    doc = {
        "schema": 1,
        "image": image.name,
        "image_bytes": image.stat().st_size if image.exists() else -1,
        "tool_sha256_16": tool_sha256(),
        "written_at": time.strftime("%Y-%m-%d %H:%M:%S"),
    }
    doc.update(current_fingerprint())
    stamp_path(image).write_text(json.dumps(doc, ensure_ascii=False, indent=1), encoding="utf-8")
    return doc


def verify_stamp(image: Path) -> int:
    """0 = 一致（或本来就没有旁注）；2 = 明确不一致（**不要**让它表现成 CORRUPT）。"""
    sp = stamp_path(image)
    if not sp.exists():
        print("[stamp] 无旁注，跳过版本比对：%s" % sp)
        return 0
    saved = json.loads(sp.read_text(encoding="utf-8"))
    cur = current_fingerprint()
    keys = ("journal_format", "boot_entries", "ledger_bytes", "boot_table_bytes", "entry_bytes")
    bad = [(k, saved.get(k), cur.get(k)) for k in keys if saved.get(k) != cur.get(k)]
    if bad:
        print("[stamp] **镜像与当前工具不同版本** —— 这不是文件系统损坏，不要判 CORRUPT：")
        for k, a, b in bad:
            print("   %-18s 镜像=%s  工具=%s" % (k, a, b))
        print("   处置：用当前工具重新造镜像（%s），或换回与镜像配套的工具。" % image.name)
        return 2
    print("[stamp] 版本一致：%s" % "，".join("%s=%s" % (k, cur[k]) for k in keys))
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description="镜像 ↔ 工具/布局 版本旁注")
    ap.add_argument("--image", default="")
    ap.add_argument("--write", action="store_true")
    ap.add_argument("--print", dest="do_print", action="store_true")
    a = ap.parse_args()
    if a.do_print or not a.image:
        print(json.dumps(current_fingerprint(), ensure_ascii=False, indent=1))
        if not a.image:
            return 0
    img = Path(a.image)
    if a.write:
        print(json.dumps(write_stamp(img), ensure_ascii=False, indent=1))
        return 0
    return verify_stamp(img)


if __name__ == "__main__":
    sys.exit(main())
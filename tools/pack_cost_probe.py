#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""pack_cost_probe.py — **只读分析用**探针：为 docs/PACK-B-COST-2026-12-09.md 取实测常量。

性质：**不碰产品代码、不改盘上格式**。只驱动 tools/build 下已编好的 stfs_use.exe /
stfs_image.exe，在 128 MiB 镜像（cluster 4096）上重放「一个文件一次 close」的真实写路径，
读每步的 io-count / alloc info / pack_release。结果落 <work>/probe.jsonl（JSON Lines）。

它**不是** B 方案的模拟器：本仓没有「并入已有包」的实现，本脚本也不假装实现它。
它只量**今天已经存在**的四条路径的单价：
  E1 逐个 close 的基线 vs --pack on（A 形态）；
  E2 一次性收纳（30 个自由成员 → 1 个包）；
  E3 撤出后整包重建（5-γ，= B 唯一可复用的 CoW 机制）按活成员数 j 的单价；
  E4 冷却闸门「不冷透」时的归还行为（死包留下）。
B 的总量由 tools/pack_b_model.py 按公式合成（纯算术，不重放结构）。

用法（python 用 DSH 自带解释器；TEMP 指到仓内，见 docs 的复现节）：
    python tools/pack_cost_probe.py --work .tmpbuild/packcost
"""

from __future__ import annotations

import argparse
import json
import re
import subprocess
import sys
from pathlib import Path

MIB = 1024 * 1024
SECTORS = 262144            # 128 MiB / 512 B

RE_IO = re.compile(r"io-count: writes=(\d+) write_bytes=(\d+)")
RE_USED = re.compile(r"space_used=(\d+)/(\d+)")
RE_PACKREL = re.compile(r"pack_release: calls=(\d+) cooled=(\d+) hot=(\d+) bad=(\d+) freed_clusters=(\d+)")


def run(cmd: list[str]) -> str:
    p = subprocess.run(cmd, capture_output=True, text=True, errors="replace")
    return (p.stdout or "") + (p.stderr or "")


class Vol:
    """一个镜像 + 工具入口。**所有**命令都显式给 image / count-sectors / cluster。"""

    def __init__(self, exe: Path, img: Path, cluster: int):
        self.exe, self.img, self.cluster = exe, img, cluster

    def use(self, *args: str) -> str:
        return run([str(self.exe), "--image", str(self.img),
                    "--count-sectors", str(SECTORS), "--cluster", str(self.cluster), *args])

    def used(self) -> int:
        # 纯观测：**不带 --pack on**（否则观测本身会触发收纳/重建）
        m = RE_USED.search(self.use("alloc", "info"))
        return int(m.group(1)) if m else -1

    @staticmethod
    def io(out: str) -> int:
        m = RE_IO.search(out)
        return int(m.group(1)) if m else -1

    @staticmethod
    def packrel(out: str) -> dict:
        m = RE_PACKREL.search(out)
        if not m:
            return dict(calls=0, cooled=0, hot=0, freed=0)
        return dict(calls=int(m.group(1)), cooled=int(m.group(2)), hot=int(m.group(3)),
                    freed=int(m.group(5)))


def fresh(exe_use: Path, exe_img: Path, img: Path, cluster: int) -> Vol:
    if img.exists():
        img.unlink()
    with open(img, "wb") as f:
        f.truncate(128 * MIB)
    out = run([str(exe_img), "format", str(img), "--cluster", str(cluster), "--label", "T"])
    if "FORMAT_OK" not in out:
        raise SystemExit("format 失败：\n" + out)
    return Vol(exe_use, img, cluster)


def write_files(v: Vol, n: int, pack: bool = False, start: int = 1, record=None, tag: str = "") -> int:
    """逐个 close（每文件一个进程 = 真实写路径）；返回写入次数总和。"""
    total = 0
    for i in range(start, n + 1):
        extra = ["--pack", "on"] if pack else []
        out = v.use(*extra, "putpat", f"/p/s{i}", "4000", "--seed", "7")
        w = v.io(out)
        total += w
        if record is not None:
            record.append(dict(tag=tag, op="putpat", step=i, writes=w, used=v.used()))
    return total


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--exe-dir", default="tools/build")
    ap.add_argument("--work", default=".tmpbuild/packcost")
    ap.add_argument("--cluster", type=int, default=4096)
    ap.add_argument("--members", type=int, default=30)
    a = ap.parse_args()

    exed = Path(a.exe_dir).resolve()
    exe_use, exe_img = exed / "stfs_use.exe", exed / "stfs_image.exe"
    work = Path(a.work).resolve()
    work.mkdir(parents=True, exist_ok=True)
    recs: list[dict] = []
    n = a.members

    # ---- E1：逐个 close，基线 vs --pack on（A 形态）----
    for nn, pack in ((n, False), (n, True), (4, False), (4, True)):
        tag = "n%d_%s" % (nn, "packon" if pack else "base")
        v = fresh(exe_use, exe_img, work / (tag + ".img"), a.cluster)
        v.use("mkdir", "/p")
        w = write_files(v, nn, pack, record=recs, tag=tag)
        recs.append(dict(tag=tag, op="total", putpat_writes=w, used=v.used()))

    # ---- E2：一次性收纳（自由成员全部进一个包）----
    for nn in (n, 4):
        v = fresh(exe_use, exe_img, work / ("oneshot%d.img" % nn), a.cluster)
        v.use("mkdir", "/p")
        write_files(v, nn - 1)
        pre = v.used()
        out = v.use("--pack", "on", "putpat", f"/p/s{nn}", "4000", "--seed", "9")
        recs.append(dict(tag="oneshot%d" % nn, op="absorb_all", members=nn, pre_used=pre,
                         writes=v.io(out), used=v.used()))

    # ---- E3：撤出后整包重建（5-γ）单价 vs 活成员数 j ----
    for j in (5, 10, 15, 20, 25, 30):
        v = fresh(exe_use, exe_img, work / ("evict_j%d.img" % j), a.cluster)
        v.use("mkdir", "/p")
        write_files(v, j)                           # j 个自由成员
        v.use("--pack", "on", "putpat", "/p/s%d" % (j + 1), "4000", "--seed", "9")  # 收成 j+1 个成员的包
        before = v.used()
        out = v.use("--pack", "on", "truncate", "/p/s%d" % (j + 1), "3000")         # 撤出 1 个 ⇒ 重建，剩 j 个活成员
        recs.append(dict(tag="evict", op="rebuild", live=j, before_used=before,
                         writes=v.io(out), used=v.used(), pack=v.packrel(out)))

    # ---- E4：冷却闸门「不冷透」⇒ 死包留下（相对 E3 的正对照）----
    v = fresh(exe_use, exe_img, work / "evict_hot.img", a.cluster)
    v.use("mkdir", "/p")
    write_files(v, 30)
    v.use("--pack", "on", "putpat", "/p/s31", "4000", "--seed", "9")   # 31 个成员 = 4000 B 的几何上限
    before = v.used()
    out = v.use("--pack", "on", "--cool-idle-ms", "100000", "truncate", "/p/s31", "3000")
    recs.append(dict(tag="evict_hot", op="rebuild", live=30, before_used=before,
                     writes=v.io(out), used=v.used(), pack=v.packrel(out)))

    out_path = work / "probe.jsonl"
    with open(out_path, "w", encoding="utf-8") as f:
        for r in recs:
            f.write(json.dumps(r, ensure_ascii=False) + "\n")
    print("wrote", out_path, "records:", len(recs))
    return 0


if __name__ == "__main__":
    sys.exit(main())
#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""tool_usability_sweep.py — `stfs_use` 的「土办法清单」回归（票 #24 第 6 条）

用途（为什么是这张表，而不是又一套精巧的测试）：
    票 #24 的三条 bug 不是设计评审发现的，是**把 36 个操作实际跑一遍**筛出来的：
    「看看能不能用，不能用看看什么情况，报什么错，从错误回归到 bug」。
    本脚本把那次土办法固化成可重跑物：每一行既钉 **rc**，也钉**关键读数/报错字样**。
    33 项原本就对的行为必须一直对；3 项被有意改掉的必须一直保持改后的样子：
      #19 getfile --len 超 EOF  => `clamped=1 (req=N actual=M)`
      #34 --count-sectors 0     => 明确报错（不再静默退化成「整个介质」）
      #35 未知参数              => 碰介质之前报错（输出里没有 mount( / geometry:）

用法（一条命令重跑）：
    python verify/tool_usability_sweep.py                 # 用 tools/build/ 里现有的产物
    python verify/tool_usability_sweep.py --build         # 先构建两个宿主工具再跑
    python verify/tool_usability_sweep.py --exe PATH      # 换一份产物（改前/改后对照）
    python verify/tool_usability_sweep.py --keep          # 保留 256 MiB 演练镜像

产物：<repo>/tools/build/sweep/（`*/build/` 已在 .gitignore 里，整目录可随时删）
      sweep.log = 逐条完整输出；vol.img = 256 MiB 演练介质（稀疏文件）
退出码：0 = 全绿；1 = 有行不符（每行都给出不符的原因）。
"""

from __future__ import annotations

import argparse
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
BUILD = REPO / "tools" / "build"
WORK = BUILD / "sweep"
MIB = 1024 * 1024
IMG_MIB = 256
IMG_SECTORS = IMG_MIB * MIB // 512          # 524288：与票 #24 的实测介质同形

EXE_OVERRIDE: dict[str, str] = {}           # --exe/--image-exe：换一份产物做改前/改后对照


def _exe(name: str) -> Path:
    if name in EXE_OVERRIDE:
        return Path(EXE_OVERRIDE[name])
    return BUILD / (name + (".exe" if os.name == "nt" else ""))


def build_tools() -> None:
    """按两个构建脚本的纪律重建产物；TMP/TEMP 都指到 build/ 内（不进仓）。"""
    tmp = BUILD / ".bootstrap-tmp"
    tmp.mkdir(parents=True, exist_ok=True)
    env = dict(os.environ)
    env["TMP"] = env["TEMP"] = str(tmp)
    for script in ("build_stfs_use.py", "build.py"):
        print("=== 构建：" + script)
        if subprocess.run([sys.executable, str(REPO / "tools" / script)], env=env).returncode != 0:
            raise SystemExit("构建失败：" + script)


class Run:
    """一次调用的完整读数：rc + 合并后的输出（stdout/stderr 同一路，便于钉报错顺序）。"""

    def __init__(self, rc: int, out: str) -> None:
        self.rc = rc
        self.out = out


def run(argv: list[str]) -> Run:
    p = subprocess.run(argv, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=600)
    return Run(p.returncode, (p.stdout or b"").decode("utf-8", "replace"))


def use(*args: str) -> list[str]:
    return [str(_exe("stfs_use")), *args]


def carrier(*extra: str) -> list[str]:
    """票 #24 的实测调用形：镜像 256 MiB、卷在介质起点、分区长度 = 整个介质。"""
    return ["--image", str(WORK / "vol.img"), "--start-lba", "0",
            "--count-sectors", str(IMG_SECTORS), *extra]


def row(name: str, argv: list[str], want_rc: int,
        must: tuple[str, ...] = (), must_not: tuple[str, ...] = ()) -> dict:
    return {"name": name, "argv": argv, "want_rc": want_rc,
            "must": must, "must_not": must_not}


def plan() -> list[dict]:
    """36 项＝票 #24 的同一份土办法清单（顺序与 sweep2.log 一致）。"""
    img = str(WORK / "vol.img")
    s4k = str(WORK / "s4k.bin")
    s1m = str(WORK / "s1m.bin")
    return [
        row("format", [str(_exe("stfs_image")), "format", img, "--label", "SWEEP"], 0,
            ("FORMAT_OK",)),
        row("mkdir /d1", use(*carrier("mkdir", "/d1")), 0, ("rc=0 (OK)",)),
        row("mkdir /d1/d2", use(*carrier("mkdir", "/d1/d2")), 0, ("rc=0 (OK)",)),
        row("mkdir 重复", use(*carrier("mkdir", "/d1")), 1, ("NAME_CONFLICT",)),
        row("mkdir 深路径不存在父", use(*carrier("mkdir", "/nope/x")), 1, ("NOT_FOUND",)),
        row("create /d1/d2/f4k", use(*carrier("create", "/d1/d2/f4k")), 0, ("rc=0 (OK)",)),
        row("putfile 4 KiB", use(*carrier("putfile", "/d1/d2/f4k", s4k)), 0,
            ("putfile_result: OK", "written=4096")),
        row("putpat 40000", use(*carrier("putpat", "/p40k", "40000")), 0,
            ("rc=0 (OK) written=40000",)),
        row("putfile 1 MiB", use(*carrier("putfile", "/big", s1m)), 0,
            ("putfile_result: OK", "written=1048576")),
        row("extents /big", use(*carrier("extents", "/big")), 0, ("runs=",)),
        row("stat /big", use(*carrier("stat", "/big")), 0, ("stat_result: OK",)),
        row("ls /", use(*carrier("ls", "/")), 0, ("[FILE] big",)),
        row("ls /d1/d2", use(*carrier("ls", "/d1/d2")), 0, ("f4k",)),
        row("truncate 缩到 4095", use(*carrier("truncate", "/big", "4095")), 0,
            ("target=4095 actual=4095",)),
        row("truncate 扩到 2 MiB", use(*carrier("truncate", "/big", "2097152")), 0,
            ("target=2097152 actual=2097152",)),
        row("stat 扩容后", use(*carrier("stat", "/big")), 0, ("size=2097152",)),
        row("getfile 全量", use(*carrier("getfile", "/big", str(WORK / "o1m.bin"))), 0,
            ("getfile_result: OK", "wrote=2097152")),
        row("getfile 区间 0..100",
            use(*carrier("getfile", "/d1/d2/f4k", str(WORK / "o4k.bin"),
                         "--offset", "0", "--len", "100")), 0,
            ("getfile_result: OK", "wrote=100")),
        # ★#24-B3：超 EOF 的 --len 仍夹到 EOF，但摘要必须写明 clamped 与 req/actual。
        row("getfile len 超文件",
            use(*carrier("getfile", "/d1/d2/f4k", str(WORK / "o4kx.bin"),
                         "--offset", "0", "--len", "999999")), 0,
            ("getfile_result: OK", "wrote=4096",
             "clamped=1 (req=999999 actual=4096)")),
        row("get 不存在", use(*carrier("get", "/nofile")), 1, ("NOT_FOUND",)),
        row("stat 不存在", use(*carrier("stat", "/nofile")), 1, ("NOT_FOUND",)),
        row("putfile 到不存在目录", use(*carrier("putfile", "/nope/x.bin", s4k)), 1,
            ("NOT_FOUND",)),
        row("rm /big", use(*carrier("rm", "/big")), 0, ("rc=0 (OK)",)),
        row("stat 已删", use(*carrier("stat", "/big")), 1, ("NOT_FOUND",)),
        row("undelete /big", use(*carrier("undelete", "/big")), 0, ("rc=0 (OK)",)),
        row("recycle list", use(*carrier("recycle", "list")), 0, ("recycle list: rc=0",)),
        row("snapshot create s1", use(*carrier("snapshot", "create", "s1")), 0,
            ("snapshot create",)),
        row("snapshot list", use(*carrier("snapshot", "list")), 0, ("snapshot list: rc=0",)),
        row("snapshot 视图读 /a",
            use(*carrier("get", "/d1/d2/f4k", "--snapshot", "1")), 0, ("get_result: OK",)),
        row("recover", use(*carrier("recover")), 0, ("recover_result:",)),
        row("probe", use(*carrier("probe")), 0, ("mount(read-only)", "rc=0 (OK)")),
        row("ledger", use(*carrier("ledger")), 0, ("ledger_result: OK",)),
        row("format 不存在的镜像",
            [str(_exe("stfs_image")), "format", str(WORK / "nosuch.img")], 1,
            ("打开镜像失败",)),
        # ★#24-B1：0 不是合法分区长度 => 明确报错（改前 rc=0 且静默退化成整个介质）。
        row("count-sectors=0",
            [str(_exe("stfs_use")), "--image", img, "--start-lba", "0",
             "--count-sectors", "0", "ls", "/"], 2,
            ("不是合法的分区长度",), ("geometry:", "clusters=")),
        # ★#24-B2：未知参数在打开介质之前报错（改前先 mount/geometry 再报错）。
        row("未知参数", use(*carrier("--bogus-flag", "1", "ls", "/")), 2,
            ("未知参数",), ("mount(", "geometry:", "volume:")),
        row("image verify", [str(_exe("stfs_image")), "verify", img], 0, ("OK",)),
    ]


def tickets() -> list[dict]:
    """票 #24 判据 1~5 的**附加**断言（36 项之外，专钉本次改动）。"""
    img = str(WORK / "vol.img")
    return [
        # 判据 1：显式 --start-lba 0（合法值）=> 不再打印「未给」警告。
        row("T1a start-lba 0 显式 => 无假警告", use(*carrier("stat", "/d1/d2/f4k")), 0,
            ("stat_result: OK",), ("未给 --start-lba",)),
        # 判据 1 的另一半：真的没给 => 警告照旧（警告本身有效，只是不能误报）。
        row("T1b 未给 start-lba => 仍有警告",
            [str(_exe("stfs_use")), "--image", img, "--count-sectors", str(IMG_SECTORS),
             "stat", "/d1/d2/f4k"], 0, ("未给 --start-lba", "LEDGER_SECONDARY_CORRUPT")),
        # 判据 2：保留「自动」语义，但必须是显式字面量 auto，且读数与真实长度一致。
        row("T2a count-sectors auto => 与真实长度同读数",
            [str(_exe("stfs_use")), "--image", img, "--start-lba", "0",
             "--count-sectors", "auto", "stat", "/d1/d2/f4k"], 0,
            ("volume_sectors=" + str(IMG_SECTORS), "clusters=56630", "stat_result: OK")),
        row("T2b count-sectors 非数字 => 明确报错",
            [str(_exe("stfs_use")), "--image", img, "--start-lba", "0",
             "--count-sectors", "abc", "ls", "/"], 2, ("不是合法的分区长度",)),
        # 判据 3：真盘形态（start_lba=2048）给 0 => arg 层就拒，一个字节都不碰介质。
        row("T3 真盘形态 count-sectors 0 => arg 层拒",
            [str(_exe("stfs_use")), "--image", img, "--start-lba", "2048",
             "--count-sectors", "0", "ls", "/"], 2,
            ("不是合法的分区长度",), ("medium:", "guard(", "mount(")),
        # 判据 4 的尖锐版：把 --image 指向**不存在的文件**。若参数校验真的在 opens 之前，
        # rc 必须是 2（参数错）而不是 1（打开镜像失败）=> 证明没碰介质。
        row("T4 未知参数 + 不存在的镜像 => 参数错优先（未 opens）",
            [str(_exe("stfs_use")), "--image", str(WORK / "nosuch.img"),
             "--bogus-flag", "1", "ls", "/"], 2,
            ("未知参数",), ("打开镜像失败", "mount(", "geometry:")),
        # 判据 5 的另一半：**不** clamp 时不得出现 clamped 字段。
        row("T5 getfile 未 clamp => 无 clamped 字段",
            use(*carrier("getfile", "/d1/d2/f4k", str(WORK / "o100.bin"),
                         "--offset", "0", "--len", "100")), 0,
            ("getfile_result: OK",), ("clamped=",)),
    ]


def evaluate(item: dict, r: Run) -> list[str]:
    """must / must_not 都是**字面子串**（不是正则）：
    报错字样与读数都是给人读的原文，用字面匹配才不会把 `(` `[` 误当正则元字符
    （第一版用正则，`rc=0 (OK)` 被当成分组、`[FILE]` 被当成字符类，误报了一片）。"""
    bad: list[str] = []
    if r.rc != item["want_rc"]:
        bad.append("rc=%d（期望 %d）" % (r.rc, item["want_rc"]))
    for pat in item["must"]:
        if pat not in r.out:
            bad.append("缺 /%s/" % pat)
    for pat in item["must_not"]:
        if pat in r.out:
            bad.append("不该出现 /%s/" % pat)
    return bad


def keyline(r: Run) -> str:
    """表里那一列：优先取最后一条「结论行」，否则最后一条带 rc 的行。"""
    lines = [ln.strip() for ln in r.out.splitlines() if ln.strip()]
    if not lines:
        return "(无输出)"
    for suffix in ("_result:", "result:"):
        for ln in reversed(lines):
            if suffix in ln:
                return ln[:120]
    for ln in reversed(lines):
        if "rc=" in ln and not ln.startswith("--"):
            return ln[:120]
    return lines[-1][:120]


def main() -> int:
    ap = argparse.ArgumentParser(description="stfs_use 土办法清单回归（票 #24 第 6 条）")
    ap.add_argument("--build", action="store_true", help="先构建两个宿主工具再跑")
    ap.add_argument("--exe", default=None, help="换一份 stfs_use（对照改前/改后可指向别处）")
    ap.add_argument("--image-exe", default=None, help="换一份 stfs_image")
    ap.add_argument("--keep", action="store_true", help="保留 256 MiB 演练镜像")
    a = ap.parse_args()

    if a.build:
        build_tools()
    if a.exe:
        EXE_OVERRIDE["stfs_use"] = a.exe
    if a.image_exe:
        EXE_OVERRIDE["stfs_image"] = a.image_exe
    for name in ("stfs_use", "stfs_image"):
        if not _exe(name).exists():
            print("缺产物：%s —— 先跑 python tools/build_stfs_use.py 与 python tools/build.py，"
                  "或加 --build" % _exe(name))
            return 2

    if WORK.exists():
        shutil.rmtree(WORK)
    WORK.mkdir(parents=True, exist_ok=True)
    img = WORK / "vol.img"
    with open(img, "wb") as f:
        f.truncate(IMG_MIB * MIB)
    for name, size in (("s4k.bin", 4096), ("s40k.bin", 40000), ("s1m.bin", MIB)):
        (WORK / name).write_bytes(os.urandom(size))

    total_bad = 0
    log = open(WORK / "sweep.log", "w", encoding="utf-8", newline="\n")
    for section, items in (("土办法 36 项", plan()), ("票 #24 判据 1~5 附加", tickets())):
        print()
        print("## " + section)
        print("| # | 操作 | rc | 期望 | 关键输出 | 结论 |")
        print("|---|---|---|---|---|---|")
        for i, item in enumerate(items, 1):
            try:
                r = run(item["argv"])
            except Exception as exc:  # noqa: BLE001 —— 任一条崩掉都要如实记成不符
                r = Run(-1, "EXC " + repr(exc))
            bad = evaluate(item, r)
            total_bad += 1 if bad else 0
            print("| %d | %s | %d | %d | %s | %s |" % (
                i, item["name"], r.rc, item["want_rc"], keyline(r).replace("|", "/"),
                "PASS" if not bad else "FAIL: " + "；".join(bad)))
            log.write("### [%s] %s  rc=%d（期望 %d）%s\n" % (
                section, item["name"], r.rc, item["want_rc"],
                "PASS" if not bad else "FAIL: " + "；".join(bad)))
            log.write("$ " + " ".join(item["argv"]) + "\n")
            log.write(r.out + "\n\n")
    log.close()

    if not a.keep:
        for p in WORK.glob("*.bin"):
            p.unlink()
        img.unlink()

    print()
    print("完整输出：%s" % (WORK / "sweep.log"))
    print("SWEEP: %s（%d 项不符）" % ("OK" if total_bad == 0 else "FAIL", total_bad))
    return 0 if total_bad == 0 else 1


if __name__ == "__main__":
    sys.exit(main())

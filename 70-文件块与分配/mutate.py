#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
mutate.py — 包 70 的**变异测试**（自查脚本，不属于交付面）
============================================================================
"用例通过"只说明没红，不说明能红。本脚本对**文件块与分配**（簇状态机 / 延迟释放 / 回收双条件 /
封块阈值 / 迁移与整理顺序）注入定向缺陷，逐条确认由**对应的 AC** 抓到——本包 5 条变异**全是边界型**
（`>` vs `>=`、`&&` vs `||`、合法来源 vs 中间态），正是最容易被"看着像对"的实现放过的地方。

用法（在实现仓根目录）：
    python 70-文件块与分配/mutate.py                 # 全部变异
    python 70-文件块与分配/mutate.py -k AC-70.14     # 只跑名字/AC 含该串的变异

机制与 20/30/40/50/05/D0 同源（同一份纪律）：
  · 源/测试/**includes/link_only** 照抄 `build.py` 的 SPEC（本包自足：两项皆空）；
  · 读/写逐字保行尾；**锚点按文件行尾自适应**；原子写 + 重试；脏面拒跑；恢复失败即 `SystemExit(3)`。
"""

import argparse
import os
import re
import shutil
import subprocess
import sys
import time
from pathlib import Path

PKG = Path(__file__).resolve().parent
ROOT = PKG.parent
BUILD = PKG / "build"
API = ROOT / "fs-api-design"

sys.path.insert(0, str(PKG))
import build as _pkg_build  # noqa: E402

SOURCES = list(_pkg_build.SPEC.sources)
TESTS = list(_pkg_build.SPEC.tests)
LINK_ONLY = [ROOT / s for s in _pkg_build.SPEC.link_only]
INCLUDES = [ROOT / d for d in _pkg_build.SPEC.includes]

# (名称, 应抓到它的 AC, [(文件, 原文, 替换), ...])
MUTATIONS = [
    ("延迟释放的簇被当成可分配（唯一合法来源被放宽）", "AC-70.8", [
        ("alloc.c", "    if (state == STFS_CLUSTER_FREE) {",
         "    if (state == STFS_CLUSTER_DELAYED) {"),
    ]),
    ("回收双条件退化成 OR", "AC-70.13", [
        ("reclaim.c", "        cond = (time_ok && usage_ok) ? 1u : 0u;",
         "        cond = (time_ok || usage_ok) ? 1u : 0u;"),
    ]),
    ("使用率比较方向反了（低于阈值变高于阈值）", "AC-70.13", [
        ("reclaim.c", "    usage_ok = (req->usage_ratio_permille < req->usage_threshold_permille) ? 1u : 0u;",
         "    usage_ok = (req->usage_ratio_permille >= req->usage_threshold_permille) ? 1u : 0u;"),
    ]),
    ("日志阈值边界放宽（>= 变 >）", "AC-70.14", [
        ("block.c", "    by_journal = (req->journal_used >= req->journal_threshold) ? 1u : 0u;",
         "    by_journal = (req->journal_used > req->journal_threshold) ? 1u : 0u;"),
    ]),
    ("子文件夹「严格超限」放松成「达到即封」", "AC-70.14", [
        ("block.c", "    by_subfolders = (req->subfolder_count > req->subfolder_limit) ? 1u : 0u;",
         "    by_subfolders = (req->subfolder_count >= req->subfolder_limit) ? 1u : 0u;"),
    ]),
    # ── 批 70-G：整理的真实接线（3 条，全部针对"自述 vs 实测"这条边界） ──
    ("整理的偏移判据退回自述：陈旧偏移（仍指着旧块）被当成功放行", "AC-70.11", [
        ("defrag.c", "        if (actual != req->new_lba) {",
         "        if ((actual != req->new_lba) && (actual != req->old_lba)) {"),
    ]),
    ("探针缺失时按「已接线」继续（没测到也往下走）", "AC-70.11", [
        ("defrag.c", "        return 0u;              /* 未注入探针 = 未接线；probe_calls 保持 0 */",
         "        return 1u;              /* 未注入探针 = 未接线；probe_calls 保持 0 */"),
    ]),
    ("实测值不符时只报错但不拦住释放（先放旧块再报错）", "AC-70.11", [
        ("defrag.c", "            return STFS_BLK_ERR_OFFSET_MISMATCH;",
         "            out->old_block_released = 1u; return STFS_BLK_ERR_OFFSET_MISMATCH;"),
    ]),
    # ── 2026-12-14：公共入参的 struct_size 闸门改**加性**（>= 下限）──────────────
    # 变异 = 把 defrag 的接线表退回旧口径 `!= sizeof`（"调用方头比库新"直接判死）。
    # 期望红的是新用例 ③（sizeof+8 + 尾部毒饵照收）—— 那正是"加性"这半边的判据。
    ("defrag 接线表尺寸闸门退回 `!= sizeof`（加性退回精确等长）", "公共入参·加性尺寸下限", [
        ("defrag.c",
         "        if ((faces->wiring->struct_size < STFS_DEFRAG_WIRING_MIN_BYTES) ||",
         "        if ((faces->wiring->struct_size != (uint32_t)sizeof(stfs_defrag_wiring_t)) ||"),
    ]),
]


def build_and_run() -> tuple[int, str]:
    BUILD.mkdir(parents=True, exist_ok=True)
    exe = BUILD / "mutate_test.exe"
    inc = ["-I", str(PKG), "-I", str(API)]
    for d in INCLUDES:
        inc += ["-I", str(d)]
    zig = shutil.which("zig") or str(ROOT.parent / ".tools/ziglang/zig.exe")
    cmd = [zig, "cc", "-std=c11", "-Wall", "-Wextra", "-Werror", *inc, "-o", str(exe),
           *[str(PKG / t) for t in TESTS],
           *[str(PKG / s) for s in SOURCES], *[str(p) for p in LINK_ONLY]]
    p = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace")
    if p.returncode != 0:
        return 2, "编译失败\n" + (p.stdout or "") + (p.stderr or "")
    r = subprocess.run([str(exe)], capture_output=True, text=True, encoding="utf-8",
                       errors="replace")
    return r.returncode, (r.stdout or "")


def _write_text_retry(path: Path, text: str, tries: int = 5) -> None:
    tmp = path.with_suffix(path.suffix + ".mutate-tmp")
    last: Exception | None = None
    for i in range(tries):
        try:
            with open(tmp, "w", encoding="utf-8", newline="") as fh:
                fh.write(text)
            os.replace(tmp, path)
            return
        except OSError as e:  # noqa: PERF203
            last = e
            time.sleep(0.2 * (i + 1))
    if tmp.exists():
        try:
            tmp.unlink()
        except OSError:
            pass
    raise RuntimeError(f"写入失败（已重试 {tries} 次）：{path}: {last}")


def delivery_face_dirty() -> list[str]:
    if shutil.which("git") is None:
        return []
    r = subprocess.run(["git", "status", "--porcelain", "--", str(PKG.name)],
                       cwd=ROOT, capture_output=True, text=True,
                       encoding="utf-8", errors="replace")
    if r.returncode != 0:
        return []
    return [line[3:].strip() for line in (r.stdout or "").splitlines()]


def run_mutation(name: str, expected: str, patches: list) -> tuple[bool, str]:
    backups = {}
    # Lead 2026-11-13: 恢复时连 mtime/atime 一起还原（变异测试原地改源码，否则恢复后 mtime 变now，工具新鲜度判据会假红）。
    mtimes = {}
    try:
        for rel, old, new in patches:
            path = PKG / rel
            with open(path, "r", encoding="utf-8", newline="") as fh:
                text = fh.read()
            crlf = "\r\n" in text
            o = old.replace("\n", "\r\n") if crlf else old
            n = new.replace("\n", "\r\n") if crlf else new
            if o not in text:
                return False, f"锚点未命中：{rel}"
            backups.setdefault(rel, text)
            if rel not in mtimes:
                st = path.stat()
                mtimes[rel] = (st.st_atime_ns, st.st_mtime_ns)
            _write_text_retry(path, text.replace(o, n, 1))
        rc, out = build_and_run()
        if rc == 0:
            return False, "注入缺陷后测试**仍然通过**（用例抓不到这类缺陷）"
        fails = re.findall(r"AC-70\.\d+ FAIL[^\n]*|FAIL[^\n]*", out)
        return True, "变红；样例失败：" + ("; ".join(fails[:2]) if fails else "（非测试失败）")
    finally:
        restore_errors = []
        for rel, text in backups.items():
            try:
                _write_text_retry(PKG / rel, text)
                with open(PKG / rel, "r", encoding="utf-8", newline="") as fh:
                    restored = fh.read()
                if restored != text:
                    restore_errors.append(f"{rel}（内容不一致）")
                if rel in mtimes:
                    os.utime(PKG / rel, ns=mtimes[rel])
            except Exception as e:  # noqa: BLE001
                restore_errors.append(f"{rel}（{e}）")
        if restore_errors:
            print("  !!! 恢复失败，工作区可能残留注入缺陷：" + "；".join(restore_errors))
            print("  !!! 请执行：git -C %s checkout -- \"%s\"" % (ROOT, PKG.name))
            raise SystemExit(3)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("-k", default="")
    ap.add_argument("--allow-dirty", action="store_true")
    a = ap.parse_args()

    dirty = delivery_face_dirty()
    if dirty and not a.allow_dirty:
        print("交付面已相对 HEAD 改动，拒绝跑变异测试（无法保证可恢复）：")
        for d in dirty:
            print("  - " + d)
        print("先提交/还原这些改动，或显式加 --allow-dirty。")
        return 2

    print(f"包 = {PKG.name}；变异 {len(MUTATIONS)} 条；源 {len(SOURCES)} 份")
    rc, out = build_and_run()
    m = re.search(r"(\d+) 项检查，(\d+) 项失败", out)
    print(f"基线：退出码 {rc}（应为 0）" + (f"；检查 {m.group(1)} 项 / 失败 {m.group(2)}" if m else ""))
    if rc != 0:
        print(out[-2000:])
        return 1

    bad = 0
    ran = 0
    for name, expected, patches in MUTATIONS:
        if a.k and a.k not in name and a.k not in expected:
            continue
        ran += 1
        caught, why = run_mutation(name, expected, patches)
        print(f"  {'OK  ' if caught else 'MISS'} {name}（应由 {expected} 抓到）— {why}")
        if not caught:
            bad += 1
    print(f"\n变异测试：{ran - bad}/{ran} 被对应 AC 抓到，漏 {bad}")
    return 0 if bad == 0 else 1


if __name__ == "__main__":
    sys.exit(main())

#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
mutate.py — 包 30 的**变异测试**（自查脚本，不属于交付面）
============================================================================
"用例通过"只说明没红，不说明能红。本脚本对**存储抽象层**（簇读写 / CRC / 坏道位图 /
紧急保留 / S.M.A.R.T. / NAND 冻结桩 / 只读闸门）注入定向缺陷，逐条确认由**对应的 AC** 抓到。

用法（在实现仓根目录）：
    python 30-存储抽象层/mutate.py                 # 全部变异
    python 30-存储抽象层/mutate.py -k AC-30.10     # 只跑名字/AC 含该串的变异

机制与 20/40/50/05 同源（同一份纪律）：
  · 源/测试/**includes** 全部**照抄 `build.py` 的 SPEC**（漏 includes 会找不到共享夹具头）；
  · 读/写逐字保行尾；**锚点按文件行尾自适应**（LF 书写 vs CRLF 文件）；
  · 原子写 + 重试；脏交付面拒跑（`--allow-dirty` 可显式覆盖）；恢复失败即 `SystemExit(3)`。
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
    ("只读闸门被移除（只读设备也能写）", "AC-30.10", [
        ("storage.c", "    if (ctx->read_only) {", "    if (0) {"),
    ]),
    ("写保护闸门被移除", "AC-30.10", [
        ("storage.c", "    if (ctx->write_protected) {", "    if (0) {"),
    ]),
    ("簇 CRC 比较恒判通过（坏数据当好数据）", "AC-30.2", [
        ("storage_crc.c", "    return stored == actual ? 1 : 0;", "    return 1;"),
    ]),
    ("NAND 冻结桩谎报可用", "AC-30.9", [
        ("storage.c", "    out->available = 0u;", "    out->available = 1u;"),
    ]),
    ("S.M.A.R.T. 不可用时谎报可用", "AC-30.7", [
        ("storage_smart.c", "    out->smart_available = state->available;",
         "    out->smart_available = 1u;"),
    ]),
    # Lead 2026-11-13：**AC-30.11/12/15 的最小变异**（判据是外部事实型 ⇒ 掐掉它依赖的那一个事实来源）。
    # 三条都实跑过，各自只红在目标断言上（详见 STFS-COORD/17-AC验收审计-lib-20-30.md §三）。
    ("批量读不逐簇校验（坏簇不再被点名）", "AC-30.11", [
        ("storage.c",
         "        if (verify == (uint32_t)STFS_VERIFY_CRC32C &&\n"
         "            stfs_st_cluster_verify(raw, cs) == 0) {",
         "        if (0 &&\n"
         "            stfs_st_cluster_verify(raw, cs) == 0) {   /* MUT: 不逐簇校验 */"),
    ]),
    ("批量写只装填第一簇（读回不一致）", "AC-30.12", [
        ("storage.c",
         "    for (i = 0u; i < n; i++) {\n"
         "        uint8_t *blk = staging + (size_t)i * (size_t)cs;",
         "    for (i = 0u; i < 1u; i++) {   /* MUT: 只装填第一簇 */\n"
         "        uint8_t *blk = staging + (size_t)i * (size_t)cs;"),
    ]),
    ("只读挂载也谎报『已登记坏道』", "AC-30.15", [
        ("storage.c",
         "    if (rc == STFS_OK) {\n        out->bad_sector_reported = marked;",
         "    if (1) {   /* MUT: 失败也报已登记 */\n"
         "        out->bad_sector_reported = (rc == STFS_OK) ? marked : 1u;"),
    ]),
    # Lead 2026-11-13：**AC-30.17 的 M-11** —— "不发 discard，但偷读一次设备"。
    # 为什么必须有这一条：只数 discard 回调（`dcalls == 0`）的判据，在"**不发 discard、却偷偷
    # 读一次**"的实现上**仍然全绿** —— 那种判据"看起来有、其实没牙"。本变异只被
    # "设备总 I/O（读+写）零增量"那条断言抓到（README §七 / AC-30.17 的立论）。
    ("discard 空操作时偷读一次设备（只被总 I/O 断言抓到）", "AC-30.17", [
        ("storage.c",
         "    if ((ctx->flags & STFS_ST_OPEN_NO_DISCARD) != 0u) {\n"
         "        out->noop_reason = STFS_ST_DISCARD_NOOP_DISABLED;",
         "    if ((ctx->flags & STFS_ST_OPEN_NO_DISCARD) != 0u) {\n"
         "        uint8_t peek[STFS_ST_SECTOR_BYTES];   /* MUT(M-11)：空操作时偷读一次 */\n"
         "        (void)stfs_st_sector_read(ctx, 0u, 1u, peek);\n"
         "        out->noop_reason = STFS_ST_DISCARD_NOOP_DISABLED;"),
    ]),
    # Lead 2026-11-12 裁定：**不许留恒 0 字段**（调用方读 0 会得出"刷了 0 字节"）。
    # 这条变异就是把"累加那行"注掉 —— AC-30.19 的判据①（可复算）必须立刻红。
    ("flush 不报真实写入字节（bytes_flushed 恒 0）", "AC-30.19", [
        ("storage.c",
         "    out->bytes_flushed = (uint64_t)out->shards_written *\n"
         "                         (uint64_t)STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES;",
         "    out->bytes_flushed = 0ull;"),
    ]),
]

# **已评估但不可用作牙**的变异（写在案，免得后人重复踩）：
#   · `storage.c` 的 `return (kind == ST_LOAD_CRC_FAIL) ? STFS_ERR_CORRUPT : rc;` 改成 `return rc;`
#     —— 在该路径上 `rc` **本已是** `STFS_ERR_CORRUPT` ⇒ 三元是**同值**、改动不可观测
#     （实测：注入后测试仍然通过）。真正的校验点在上面的 `storage_crc.c` 比较处，已用作牙。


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
        fails = re.findall(r"\[FAIL\][^\n]*|FAIL[^\n]*", out)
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

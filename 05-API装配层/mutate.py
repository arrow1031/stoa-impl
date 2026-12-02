#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
mutate.py — 包 05 的**变异测试**（自查脚本，不属于交付面）
============================================================================
"用例通过"只说明没红，不说明能红。本脚本对装配层注入定向缺陷，逐条确认
由**05 的用例**抓到：经不起变异测试的装配面等于没有防线。

用法（在实现仓根目录）：
    python 05-API装配层/mutate.py             # 全部变异
    python 05-API装配层/mutate.py -k checkpoint # 只跑名字含该串的变异

每个变异：备份 → 改一处 → 编译 + 运行测试 → 断言"变红" → 还原。
还原用 try/finally 保证：即使中途异常也不会把缺陷留在源码里（机制照抄 40/mutate.py：
原子写 + 重试、脏交付面拒跑、恢复失败即 `SystemExit(3)` 让人看见）。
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

# 源/测试/跨包闭包**从 SPEC 取**（同一事实只留一处定义：`build.py` 的 SPEC）。
# 05 的 `link_only` 有 25 份源（含包 50 的检查点引擎）——自拟清单必漏符号。
sys.path.insert(0, str(PKG))
import build as _pkg_build  # noqa: E402

SOURCES = list(_pkg_build.SPEC.sources)
TESTS = list(_pkg_build.SPEC.tests)
LINK_ONLY = [ROOT / s for s in _pkg_build.SPEC.link_only]
# 依赖头目录：**从 SPEC.includes 取**（一劳永逸——05 的闭包会随批次增长：
# 40/30/20/50 → +70 → +D0；硬编码清单必漏，vm_arm.py 已用同一口径）。
INC_DIRS = [PKG, API] + [ROOT / d for d in _pkg_build.SPEC.includes]   # E4：assembly.c 现在 include 70 的公开头

# (名称, 应抓到它的用例面, [(文件, 原文, 替换), ...])
MUTATIONS = [
    ("装配表丢失 checkpoint 成员", "t->checkpoint != NULL", [
        ("assembly.c", "    .checkpoint        = ea_checkpoint,",
         "    .checkpoint        = NULL,"),
    ]),
    ("未绑定日志上下文也报成功（诚实边界被破坏）", "checkpoint 未绑定 ⇒ NOT_SUPPORTED", [
        ("assembly.c", 'return STFS_ERR_NOT_SUPPORTED;   /* 未绑定日志上下文（诚实：不是"已检查点"） */',
         "return STFS_OK;"),
    ]),
    ("scope 校验被移除（枚举外取值被放过）", "checkpoint scope 非枚举值 ⇒ INVALID_ARG", [
        ("assembly.c", "    if (opts->scope != (uint32_t)STFS_CHECKPOINT_TREE_TOP_DOWN &&",
         "    if (0 &&"),
    ]),
    ("空参数检查被移除", "checkpoint 空参数 ⇒ INVALID_ARG", [
        ("assembly.c", "    if (opts == NULL || out == NULL) {", "    if (0) {"),
    ]),
    ("txn_begin 薄适配器吞掉错误码", "txn_begin 坏句柄必须非 OK", [
        ("assembly.c", "    return stfs_meta_txn_begin(volume, scope, max_bytes, out_txn, NULL);",
         "    return STFS_OK;"),
    ]),
    ("出参 struct_size 校验被移除", "checkpoint 出参尺寸必须校验", [
        ("assembly.c", "        out->struct_size != (uint32_t)sizeof(*out)) {", "        0) {"),
    ]),
]

# **已评估但不可用作牙**的变异（写在案，免得后人重复踩）：
#   · `wait==0 也照做`（把 `if (opts->wait == 0u)` 改成 `if (0)`）—— 在本面**不可观测**：
#     未绑定日志上下文时两条路径都返回 `STFS_ERR_NOT_SUPPORTED`，用例无法区分。
#     要让它可观测，需要"已绑定日志的卷"或为 `wait=0` 单列错误码（已记入审计 §5.15.1 的观察项）。



def build_and_run() -> tuple[int, str]:
    BUILD.mkdir(parents=True, exist_ok=True)
    exe = BUILD / "mutate_test.exe"
    inc = []
    for d in INC_DIRS:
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
    """原子写 + 重试（变异测试是在改冻结包的源码：恢复阶段失败会把缺陷留在工作区）。"""
    tmp = path.with_suffix(path.suffix + ".mutate-tmp")
    last: Exception | None = None
    for i in range(tries):
        try:
            # 必须 newline="" 保持原行尾：Windows 上 write_text 会把 LF 全转 CRLF，
            # 一次变异就会把整份文件的行尾改掉（实测：assembly.c 全文件 541/511 行"变化"）。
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
    """交付面相对 HEAD 已改动的文件（脏交付面上拒绝运行：中途异常就没法用 git 恢复）。"""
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
    # 维护者 2026-11-13: 恢复时连 mtime/atime 一起还原（变异测试原地改源码，否则恢复后 mtime 变now，工具新鲜度判据会假红）。
    mtimes = {}
    try:
        for rel, old, new in patches:
            path = PKG / rel
            # 读也要保行尾：read_text 走 universal newlines，会把 CRLF 归一成 LF，
            # 于是"恢复"反而改了行尾，而自检用同一种归一化读法 ⇒ **看不见**这个差异。
            with open(path, "r", encoding="utf-8", newline="") as fh:
                text = fh.read()
            # 补丁锚点按 **LF** 书写，而本仓部分文件是 CRLF（不同工具产出）⇒ 必须按该文件的行尾
            # 风格适配锚点；否则锚点失配 ⇒ 变异**根本没注入** ⇒ 被误报成"用例抓不到"
            # （实测踩到：40 包 14 条里 7 条因 CRLF 文件失配而"未被抓到"）。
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
        fails = re.findall(r"FAIL\s+line \d+: ([^\n（]*)", out)
        return True, "变红；样例失败：" + ("; ".join(fails[:3]) if fails else "（非测试失败）")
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
    ap.add_argument("-k", default="", help="只跑名字或期望里含该串的变异")
    a = ap.parse_args()

    dirty = delivery_face_dirty()
    if dirty:
        print("!! 交付面有未提交改动，拒绝在脏面上跑变异（否则异常时无法用 git 恢复）：")
        for d in dirty:
            print("   " + d)
        return 4

    print(f"包 = {PKG.name}；变异 {len(MUTATIONS)} 条；源 {len(SOURCES)} 份；"
          f"跨包闭包 {len(LINK_ONLY)} 份")
    rc, out = build_and_run()
    if rc != 0:
        print("!! 基线（未变异）应当通过，实测失败（退出码 %d）：" % rc)
        print(out[-2000:])
        return 2
    print("基线：未变异时用例通过 ✅")

    bad = 0
    for name, expected, patches in MUTATIONS:
        if a.k and a.k not in name and a.k not in expected:
            continue
        caught, why = run_mutation(name, expected, patches)
        tag = "OK  " if caught else "MISS"
        print(f"  {tag} {name}（应由「{expected}」抓到）— {why}")
        if not caught:
            bad += 1
    print(f"\n变异：{len(MUTATIONS) - bad}/{len(MUTATIONS)} 被用例抓到"
          + ("" if bad == 0 else f"；**{bad} 条漏网**"))
    return 0 if bad == 0 else 1


if __name__ == "__main__":
    sys.exit(main())

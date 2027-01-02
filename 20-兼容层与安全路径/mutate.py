#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
mutate.py — 包 20 的**变异测试**（自查脚本，不属于交付面）
============================================================================
"用例通过"只说明没红，不说明能红。本脚本对**安全路径**（本包是全仓最安全攸关的一层：
L1 原语 + 深度下探 + 超时 + 快速重试 + CRC32C）注入定向缺陷，逐条确认由**对应的 AC** 抓到。

用法（在实现仓根目录）：
    python 20-兼容层与安全路径/mutate.py                 # 全部变异
    python 20-兼容层与安全路径/mutate.py -k AC-20.13     # 只跑名字/AC 含该串的变异

机制与 40/50/05 同源（同一份纪律，已修掉两个共性坑）：
  · **读/写逐字保行尾**（`newline=""`）——否则一次变异会把整份源文件的 LF 全转 CRLF（实测踩过）；
  · **补丁锚点按文件行尾自适应**——本仓部分文件是 CRLF，锚点按 LF 写会失配 ⇒ 变异根本没注入、
    却被误报成"用例抓不到"（40 包实测踩过 7 条）；
  · 原子写 + 重试；脏交付面拒跑（可用 `--allow-dirty` 显式覆盖）；恢复失败即 `SystemExit(3)`。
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

# 源/测试**从 SPEC 取**（同一事实只留一处定义：`build.py` 的 `SPEC.sources`）。
sys.path.insert(0, str(PKG))
import build as _pkg_build  # noqa: E402

SOURCES = list(_pkg_build.SPEC.sources)
TESTS = list(_pkg_build.SPEC.tests)
LINK_ONLY = [ROOT / s for s in _pkg_build.SPEC.link_only]
# **必须照抄 SPEC.includes**：本包测试引用共享夹具 `verify/fixtures/stfs_fixture.h`
# （`includes=["verify/fixtures"]`）——漏掉就会 `fatal error: 'stfs_fixture.h' file not found`（实测踩到）。
INCLUDES = [ROOT / d for d in _pkg_build.SPEC.includes]

# (名称, 应抓到它的 AC, [(文件, 原文, 替换), ...])
MUTATIONS = [
    ("LBA 越界检查被移除（可越界读写设备）", "AC-20.1", [
        ("safepath.c", "if (lba >= cap || (uint64_t)count > cap - lba) {", "if (0) {"),
    ]),
    ("单次 IO 扇区数上限被放宽", "AC-20.1", [
        ("safepath.c", "opts->count > STFS_SP_MAX_SECTORS_PER_IO) {", "opts->count > 0u) {"),
    ]),
    ("CRC32C 结果异或被去掉（校验值失真）", "AC-20.13", [
        ("safepath_crc32c.c", "    return c ^ 0xFFFFFFFFu;", "    return c;"),
    ]),
    ("读超时不再报错（伪造成功）", "AC-20.2", [
        ("safepath.c", "        return STFS_ERR_TIMEOUT; /* 读无快速重试（禁令：仅写入有一次） */",
         "        return STFS_OK;"),
    ]),
    # —— quick-retry 的补充事件（第三个事件生产者，Lead 2026-11-11 派活）——
    # 说明：这两条的**判据不同**，不要合并：
    #   M-A 打的是"通道根本没接"——写成功了却没人登记，盘上取不到事件；
    #   M-B 打的是"登记失败却谎报已登记"——盘上取不到、字段却说有（更隐蔽，靠 AC-20.4 补 抓）。
    ("快速重试成功后不登记补充事件（通道未接）", "AC-20.3/4", [
        ("safepath.c", "        rc = stfs_sp_event_append(ctx, &ev, &ev_out);",
         "        rc = STFS_ERR_NOT_SUPPORTED; /* 变异：通道未接 */"),
    ]),
    ("补充事件登记失败仍置 supplement_registered=1（谎报已登记）", "AC-20.4", [
        ("safepath.c", "        out->supplement_registered = 0;\n        return rc;",
         "        out->supplement_registered = 1;\n        return rc;"),
    ]),
    # —— 盘上事件日志的读/消费（J2/J3/J4，Lead 2026-11-11 裁定 O1 后新增的三入口）——
    # 三条判据各自独立，**不要合并**：J2 打"读到撕裂记录"，J3 打"清槽误伤邻槽"，J4 打"清槽不生效"。
    ("scan 不校验 CRC（撕裂记录被当成有效事件返回）", "AC-20.14", [
        ("safepath.c",
         "        /* 空槽与 CRC 不符的槽都**不返回**：后者按布局定义可被 append 覆盖。 */\n"
         "        if (!stfs_sp_event_slot_occupied(sec)) {",
         "        if (!stfs_sp_event_slot_kind_nonzero(sec)) {"),
    ]),
    ("consume 写到固定槽（清槽误伤邻槽）", "AC-20.14", [
        ("safepath.c", "    lba = stfs_sp_event_slot_lba(slot, NULL);",
         "    lba = stfs_sp_event_slot_lba(1u, NULL); /* 变异：清错槽 */"),
    ]),
    # 注意这条**抓的不是 J4**：写成 kind=1 后 CRC 必不符 ⇒ append 仍把它当"可覆盖的空槽"复用，
    # 所以 J4 那两条（er.seq / subject.a）**不会红**；它红的是"kind 必须真的清成 0"这条断言。
    # "复用最小空槽"由上面那条（清错槽）抓。两条不可合并，否则会误以为 J4 有独立牙齿。
    # ---- task-200（卷头 v3）：四条「判据必须有牙」的变异（每条必须让 7 格用例变红）----
    ("卷头闸门忽略 incompat 位（v3+压缩位被放行）", "task-200", [
        ("stfs_volhead.c", "    } else if ((bits & STFS_VOLHEAD_INCOMPAT_CHUNK_COMPRESSION) != 0ull) {",
         "    } else if (0) {"),
    ]),
    # 版本判据在**两处**：parse（先判后读：版本先于 CRC）与 gate（语义唯一实现点）。
    # 只拿掉一处 ⇒ 另一处仍然拒 ⇒ 用例不红（这本身说明"双闸"，不是判据没牙）。
    # 所以要证明「未来版本必拒」有牙，必须两处同时拿掉。
    ("卷头不判 version>3（两处闸门同时拿掉）", "task-200", [
        ("stfs_volhead.c",
         "    if (version > STFS_VOLHEAD_VERSION && (STFS_VH_MUT_SKIP_VERSION == 0)) {",
         "    if (0) {"),
        ("stfs_volhead.c",
         "    } else if (version > STFS_VOLHEAD_VERSION && (STFS_VH_MUT_SKIP_VERSION == 0)) {",
         "    } else if (0) {"),
    ]),
    ("旧卷被静默放行（不再 LEGACY，等同降级只读）", "task-200", [
        ("stfs_volhead.c", "#if STFS_VH_MUT_ACCEPT_LEGACY", "#if 1"),
    ]),
    ("不校验预留区为零（预埋位被垃圾填充却放行）", "task-200", [
        ("stfs_volhead.c", "#if !STFS_VH_MUT_RESERVED_NOCHECK", "#if 0"),
    ]),
    ("consume 把 kind 写成 1（槽未真正清空）", "AC-20.14", [
        ("safepath.c", "    memset(sec, 0, sizeof(sec));\n    done = 0u;",
         "    memset(sec, 0, sizeof(sec));\n    sec[0] = 1u; /* 变异：kind 仍非 0 */\n    done = 0u;"),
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
    """原子写 + 重试；**逐字保行尾**（`newline=""`），否则会把整份文件的行尾改掉。"""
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
            # 锚点按文件行尾自适应（LF 书写 vs CRLF 文件）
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
    ap.add_argument("-k", default="", help="只跑名称/AC 含该串的变异")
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
    for name, expected, patches in MUTATIONS:
        if a.k and a.k not in name and a.k not in expected:
            continue
        caught, why = run_mutation(name, expected, patches)
        print(f"  {'OK  ' if caught else 'MISS'} {name}（应由 {expected} 抓到）— {why}")
        if not caught:
            bad += 1
    print(f"\n变异测试：{len(MUTATIONS) - bad}/{len(MUTATIONS)} 被对应 AC 抓到，漏 {bad}")
    return 0 if bad == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
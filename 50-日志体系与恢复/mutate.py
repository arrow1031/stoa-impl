#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
mutate.py — 动作 50 的**变异测试**（自查脚本，不属于交付面）
============================================================================
"用例通过"只说明没红，不说明能红。本脚本对实现注入定向缺陷，逐条确认
由**对应的 AC** 抓到：经不起变异测试的 AC 等于没有防线。

用法（在实现仓根目录）：
    python 50-日志体系与恢复/mutate.py              # 全部变异
    python 50-日志体系与恢复/mutate.py -k AC-50.9   # 只跑名字含该串的变异

做法：把本包的源与头**复制**到 `build/mutate/src/`，在**副本**上改一处，
编译 + 运行测试，断言"变红"。**真实源码全程只读**——变异永远不写回交付面，
这也省掉了"忘了还原"这类风险。编译失败同样算抓到（静态断言也是本包的 AC 证据），
但会单独标注机制。
"""

import argparse
import os
import shutil
import subprocess
import sys
from pathlib import Path

# ⚠️ Windows 上 stdout 被**重定向成管道**时（`gate_all.py` / 宿主脚本都是这么调的）
#    Python 会退回 GBK，输出里的 `⇒` 之类字符直接抛 UnicodeEncodeError，
#    表现为"变异测试失败的假红"（其实每条都抓到了）。故显式钉成 UTF-8。
for _s in (sys.stdout, sys.stderr):
    try:
        _s.reconfigure(encoding="utf-8", errors="replace")
    except (AttributeError, ValueError):
        pass

PKG = Path(__file__).resolve().parent
ROOT = PKG.parent
MUT = PKG / "build" / "mutate"
SRC = MUT / "src"
def _find_api() -> Path:
    """与 `verify/stfs_pkg.py::find_api_dir` **同口径**：子模块没在本 worktree 检出时，
    退回上一级的 `fs-api-design`（worktree 场景常见；不强依赖子模块指针）。
    原来写死 `ROOT / "fs-api-design"` ⇒ worktree 里该目录为空 ⇒ 基线直接 `stfs.h not found`。"""
    for cand in (ROOT / "fs-api-design", ROOT / "../fs-api-design",
                 ROOT / "../../fs-api-design"):
        if (cand / "stfs.h").exists():
            return cand
    return ROOT / "fs-api-design"


API = _find_api()
STORAGE = ROOT / "30-存储抽象层"
META = ROOT / "40-元数据引擎"
SAFEPATH = ROOT / "20-兼容层与安全路径"
# 收尾批 B：`test_alloc_seq.c` 要在 70 的真实空闲池上跑本包的落位 ⇒ 变异沙箱也要能看到
# 70 的公开头（`stfs_block_alloc.h`）并链接它的分配入口。
BLOCK = ROOT / "70-文件块与分配"
FIXTURES = ROOT / "verify" / "fixtures"

# 参与变异的交付面文件（复制到 SRC 后在副本上改）
PKG_FILES = ["journal_layout.c", "journal_alloc.c", "layer.c", "recover.c", "journal.h",
             "stfs_journal_layout.h",
             # 第三批（本批）新增实现源
             "checkpoint.c", "recover_shard.c",
             # ★ 2026-11-13 修：J6/J7 的盘上事件日志排空器实现（`test_event_drain.c`
             # 要 `stfs_journal_event_drain_init` / `stfs_journal_event_backlog`）。
             # 只加测试源而不加实现源 ⇒ 基线照样链接失败（差一个符号也是红）。
             "event_drain.c"]
# ⚠️ 本包的 `SPEC.tests` 由 `verify/stfs_pkg.py` 链成**同一个二进制**，
#    故变异沙箱也必须把**两个测试源**一起编译（否则 test_main 里的
#    `stfs_run_checkpoint_tests()` 会链接失败 —— 门禁第 6 步曾因此红过一次）。
TEST_RELS = [Path("test") / "test_main.c", Path("test") / "test_checkpoint.c",
             # 收尾批（50-B / 50-A）新增的两条用例：`test_main.c` 现在会调用它们，
             # 变异沙箱必须一起编译，否则链接失败（§8.3 记过同一个坑）。
             Path("test") / "test_alloc_seq.c",
             Path("test") / "test_shard_partial.c",
             # 尾巴流（W1 输入侧 / W2 区域划分消费侧）新增的两条用例：
             # 同样由唯一 `main` 调用 ⇒ 沙箱必须一起编译。
             Path("test") / "test_bad_cluster_input.c",
             Path("test") / "test_zone_plan.c",
             # B7 收口：头前缀宽度字段负向 fixture（test_main 调用 stfs_run_b7_width_tests）
             # ⇒ 沙箱必须一起编译，否则链接失败（与上面同一坑）。
             Path("test") / "test_b7_width.c",
             # ★ 2026-11-13 修：J6/J7 的盘上事件日志排空器（`test_main.c` 调
             # `stfs_run_event_drain_tests()`）。此前漏在清单外 ⇒ 基线链接失败，
             # 门禁只显示最后一行 `>>> referenced by …test_main.obj:(main)`，
             # 真正的根因（`undefined symbol: stfs_run_event_drain_tests`）被截掉了。
             # **纪律**：`test_main.c` 新增一个 `stfs_run_*` 调用点，就必须同时把它的
             # 源加进这里 —— 变异沙箱的源清单与 `build.py` 的 `tests` 是**两份**，会漂。
             Path("test") / "test_event_drain.c"]

LINK_ONLY = [
    SAFEPATH / "safepath.c",
    SAFEPATH / "safepath_crc32c.c",
    STORAGE / "storage.c",
    STORAGE / "storage_crc.c",
    STORAGE / "storage_badsector.c",
    STORAGE / "storage_smart.c",
    META / "ledger.c",
    META / "txn.c",
    META / "cow.c",
    META / "snapshot.c",
    META / "subvol.c",
    META / "subject.c",
    # 与 build.py 的 link_only 同口径：40 的 ledger.c 引用了文件层
    # （stfs_meta_alloc_walk_used → filehead_validate/file_map_load_cap），
    # 文件层又依赖 dir/dirhead/handles/names/attrs ⇒ 变异沙箱也必须带齐。
    META / "file.c",
    META / "dir.c",
    META / "dirhead.c",
    META / "handles.c",
    META / "names.c",
    META / "attrs.c",
    META / "event.c",
    FIXTURES / "stfs_fixture.c",
    # 收尾批 B：`test_alloc_seq.c` 要在 **70 的真实空闲池**上跑本包的落位，
    # 故变异沙箱也要链上 70 的分配入口（与 `build.py` 的 `link_only` 同口径）。
    BLOCK / "alloc.c",
]

# (名称, 应抓到的 AC / 面, [(文件, 原文, 替换), ...])
MUTATIONS = [
    ("内联段被当成溢出段处理（直寻读数涨上去）", "AC-50.1", [
        ("journal_layout.c",
         "    if (slot < inline_cap) {",
         "    if (0) {"),
    ]),
    ("头记录 CRC 只覆盖前缀（保留间隙与条目区漏检）", "AC-50.2", [
        ("stfs_journal_layout.h",
         "    return stfs_sp_crc32c(head, (size_t)stfs_journal_head_crc_bytes(head_bytes));",
         "    return stfs_sp_crc32c(head, (size_t)((head_bytes > 0u)\n"
         "                                              ? STFS_JOURNAL_HEAD_PREFIX_BYTES\n"
         "                                              : 0u));"),
    ]),
    ("头记录干脆不比 CRC", "AC-50.2", [
        ("journal_layout.c",
         "    if (stored != calc) {",
         "    if (stored != calc && stored == 0xFFFFFFFFu) {"),
    ]),
    ("父日志条目被压成 14 字节（长度字段退回 u16，与子区长度字段不同宽）", "AC-50.3", [
        ("stfs_journal_layout.h",
         "#define STFS_JOURNAL_PARENT_ENTRY_BYTES 15u",
         "#define STFS_JOURNAL_PARENT_ENTRY_BYTES 14u"),
    ]),
    ("条目校验字节退化成「抄最后一字节」", "AC-50.3", [
        ("stfs_journal_layout.h",
         "    return (uint8_t)(stfs_sp_crc32c(entry8, (size_t)(STFS_JOURNAL_PARENT_ENTRY_BYTES - 1u)) &",
         "    return (uint8_t)(entry8[13] &"),
    ]),
    ("降级被藏起来（来源谎报成主副本）", "AC-50.9", [
        ("recover.c",
         "        out->source = STFS_JOURNAL_SOURCE_SECONDARY;\n        out->reason = STFS_JOURNAL_REASON_PRIMARY_CORRUPT;",
         "        out->source = STFS_JOURNAL_SOURCE_PRIMARY;\n        out->reason = STFS_JOURNAL_REASON_PRIMARY_CORRUPT;"),
    ]),
    ("未显式同意也当降级成功", "AC-50.9", [
        ("recover.c",
         "    if (out->degraded != 0u && consent == 0u) {",
         "    if (out->degraded != 0u && consent == 2u) {"),
    ]),
    ("只读上下文也放行写", "边界·只读", [
        ("journal_layout.c",
         "    if (ctx->read_only != 0u) {\n        return STFS_ERR_READ_ONLY;\n    }\n    if (entry == NULL || out_slot == NULL) {",
         "    if (0) {\n        return STFS_ERR_READ_ONLY;\n    }\n    if (entry == NULL || out_slot == NULL) {"),
    ]),
    ("条目容量不封顶（偷偷扩容）", "边界·容量", [
        ("journal_layout.c",
         "    if (p.entry_count >= p.entry_capacity) {",
         "    if (0) {"),
    ]),
    ("迁移中的条目照跟（直寻越过迁移窗口）", "边界·迁移中", [
        ("journal_layout.c",
         "    if (e->state == STFS_JOURNAL_ENTRY_STATE_MIGRATING) {",
         "    if (0) {"),
    ]),
    ("结构链自校验去掉（父身份不核对）", "边界·结构链", [
        ("journal_layout.c",
         "        if (child.parent_folder_id != parent.folder_id) {",
         "        if (0) {"),
    ]),
    ("结构链自校验去掉（父槽位不核对）", "边界·结构链", [
        ("journal_layout.c",
         "        if (child.parent_slot != steps[i].slot) {",
         "        if (0) {"),
    ]),
    ("结构链自校验去掉（父侧长度不核对）", "边界·结构链", [
        ("journal_layout.c",
         "        if ((uint32_t)e.length_clusters != child.log_clusters) {",
         "        if (0) {"),
    ]),
    # —— 第二批（升降层三件套）新增 ——
    ("降层不看「子文件夹是否全删」（还有子文件夹也改层标识）", "AC-50.7", [
        ("layer.c",
         "    if (req->child_folder_count != 0u || req->current_layer == STFS_JOURNAL_LAYER_BOTTOM) {",
         "    if (req->current_layer == STFS_JOURNAL_LAYER_BOTTOM) {"),
    ]),
    ("降层目标层写成顶层（不是底层）", "AC-50.7", [
        ("layer.c",
         "    out->change_layer = 1u;\n    out->layer_to = STFS_JOURNAL_LAYER_BOTTOM;",
         "    out->change_layer = 1u;\n    out->layer_to = STFS_JOURNAL_LAYER_TOP;"),
    ]),
    ("层标识变更后**不递增世代**（权威性变更被藏起来）", "AC-50.5", [
        ("journal_layout.c",
         "    p.generation = (p.generation == 0u) ? 1u : (p.generation + 1u);",
         "    p.generation = (p.generation == 0u) ? 1u : p.generation;"),
    ]),
    ("层标识变更**顺手把父日志条目抹掉**（head_init 式整段重置）", "AC-50.7", [
        ("journal_layout.c",
         "    p.generation = (p.generation == 0u) ? 1u : (p.generation + 1u);\n"
         "    jr_prefix_encode(&p, head);",
         "    p.generation = (p.generation == 0u) ? 1u : (p.generation + 1u);\n"
         "    memset(head + STFS_JOURNAL_ENTRY_AREA_OFFSET, 0,\n"
         "           (size_t)(stfs_journal_head_crc_bytes(ctx->payload_bytes) -\n"
         "                    STFS_JOURNAL_ENTRY_AREA_OFFSET));\n"
         "    jr_prefix_encode(&p, head);"),
    ]),
    ("「从未创建文件」也落实升层（不分配这条设计被抹掉）", "AC-50.5", [
        ("layer.c",
         "        (void)journal_total_bytes;\n        out->defer = 1u;\n        out->change_layer = 0u;",
         "        (void)journal_total_bytes;\n        out->defer = 0u;\n        out->change_layer = 1u;"),
    ]),
    ("落位不看隔离带（重叠也算通过）", "AC-50.4", [
        ("journal_alloc.c",
         "!ja_isolated(&cand, iso, req->exclude, req->exclude_count)",
         "0"),
    ]),
    ("落位不看物理区域（退化成全局首次适配）", "AC-50.4", [
        ("journal_alloc.c",
         "        if (req->zones[zi].clusters == 0u) {\n            continue;",
         "        if (req->zones[zi].clusters == 0u) {\n            continue;\n        }\n        if (i > 0u) {\n            continue;"),
    ]),
    # ── 第三批（本批）新增：检查点与树自洽 ──────────────────────────────
    ("中断点判定写成 !=（该停时不停、不该停时乱停）", "AC-50.8", [
        ("checkpoint.c",
         "    if (st->interrupt_at == st->cursor) {",
         "    if (st->interrupt_at != st->cursor) {"),
    ]),
    ("树自洽判定忽略悬空引用（负对照必须因此变红）", "AC-50.8", [
        ("checkpoint.c",
         "    out->consistent = (out->dangling == 0u && out->cycles == 0u &&",
         "    out->consistent = (out->cycles == 0u &&"),
    ]),
    ("重放不看「世代不倒退」（世代回退也算自洽）", "AC-50.8", [
        ("checkpoint.c",
         "                       out->generation_regress == 0u)",
         "                       1u)"),
    ]),
    # ── 第四批（C 单元 · O-50.11-1/-2 闭环）新增：真故障路径的报告必须与声明路径同义 ──
    ("分片恢复：节点自身头簇真读失败时**漏记链接**（真故障路径退化成哑的）", "AC-50.11", [
        ("recover_shard.c",
         "            out->nodes_lost += 1u;\n"
         "            out->links_lost += 1u;\n"
         "            if (cur_region == region_index) {",
         "            out->nodes_lost += 1u;\n"
         "            out->links_lost += 0u;\n"
         "            if (cur_region == region_index) {"),
    ]),
    ("分片恢复：节点自身头簇真读失败时**不点名丢失的日志区**", "AC-50.11", [
        ("recover_shard.c",
         "                out->lost_node_cluster[out->lost_node_count] = queue[qh];",
         "                out->lost_node_cluster[out->lost_node_count] = 0u;"),
    ]),
    ("分片恢复：真故障路径**不再按被询问的那一片**计丢失条目", "AC-50.11", [
        ("recover_shard.c",
         "            if (cur_region == region_index) {\n"
         "                out->entries_lost_in_region += 1u;\n"
         "            }",
         "            if (cur_region == region_index) {\n"
         "                out->entries_lost_in_region += 0u;\n"
         "            }"),
    ]),
    # ── 收尾批（50×70 分配序列 / 片内部分坏道）新增 ──────────────────────
    ("落位不看空闲清单（落在空闲区之外也算成功）", "AC-50.4", [
        ("journal_alloc.c",
         "    if (!ja_within_free(&cand, free_ranges, free_count)) {",
         "    if (0) {"),
    ]),
    ("分片恢复：节点自身头簇读不回来时**把它也算进存活集**（粒度被撑大）", "AC-50.11", [
        ("recover_shard.c",
         "            out->nodes_lost += 1u;\n"
         "            out->links_lost += 1u;\n"
         "            if (cur_region == region_index) {",
         "            out->nodes_total += 1u;\n"
         "            out->nodes_lost += 1u;\n"
         "            out->links_lost += 1u;\n"
         "            if (cur_region == region_index) {"),
    ]),
    # ── 尾巴流 W1（输入侧：带坏簇来源）新增 ──────────────────────────────
    ("分片恢复**忽略坏簇探针**（提前知道的坏簇照样去读）", "AC-50.11", [
        ("recover_shard.c",
         "        known_bad = rs_probe_known_bad(st, queue[qh]);",
         "        known_bad = 0;"),
    ]),
    ("探针『查不到』被当成『已知坏』（把位图不可用当坏簇）", "AC-50.11", [
        ("recover_shard.c",
         "    if (st->probe(st->probe_cookie, cluster, &bad) != STFS_OK) {\n"
         "        return 0;",
         "    if (st->probe(st->probe_cookie, cluster, &bad) != STFS_OK) {\n"
         "        return 1;"),
    ]),
    ("坏簇『提前跳过』不记观测计数（提前与兜底不可区分）", "AC-50.11", [
        ("recover_shard.c",
         "            ctx->stats.bad_cluster_skips += 1u;",
         "            ctx->stats.bad_cluster_skips += 0u;"),
    ]),
    # ── 尾巴流 W2（区域划分消费侧）新增 ──────────────────────────────────
    ("区域表自洽校验**不再判连续**（随手挑几段也放行）", "W2·区域表", [
        ("recover_shard.c",
         "        if (start != expect) {",
         "        if (0) {"),
    ]),
    ("区域表自洽校验**不再判空片**（零长度片也放行）", "W2·区域表", [
        ("recover_shard.c",
         "        if (clusters == 0u) {",
         "        if (0) {"),
    ]),
    ("按几何登记时**吞掉 30 的拒绝**（自己夹取几何，不夹取=不报错）", "W2·几何一致", [
        ("recover_shard.c",
         "    if (rc != STFS_OK) {\n"
         "        return rc; /* 含\"段压到元数据区\"⇒ INVALID_ARG：原样上抛，不夹取 */\n"
         "    }",
         "    if (rc != STFS_OK) {\n"
         "        return STFS_OK;\n"
         "    }"),
    ]),
]


def find_zig() -> str | None:
    env = os.environ.get("ZIG")
    if env and Path(env).exists():
        return env
    on_path = shutil.which("zig")
    if on_path:
        return on_path
    for cand in (ROOT / ".tools/ziglang/zig.exe", ROOT / ".tools/ziglang/zig",
                 ROOT / "../.tools/ziglang/zig.exe", ROOT / "../.tools/ziglang/zig"):
        if cand.exists():
            return str(cand.resolve())
    return None


def refresh_src() -> None:
    """把交付面复制到 SRC（每次变异前重来一遍，副本里永远只有一处改动）。"""
    if SRC.exists():
        shutil.rmtree(SRC)
    (SRC / "test").mkdir(parents=True)
    for name in PKG_FILES:
        shutil.copy2(PKG / name, SRC / name)
    for t in TEST_RELS:
        shutil.copy2(PKG / t, SRC / t)


def build_and_run(zig: str) -> tuple[bool, bool, str]:
    """返回 (编译成功, 测试成功, 摘要)。"""
    exe = MUT / "mt.exe"
    inc = ["-I", str(SRC), "-I", str(PKG), "-I", str(API), "-I", str(SAFEPATH),
           "-I", str(STORAGE), "-I", str(META), "-I", str(BLOCK), "-I", str(FIXTURES)]
    cmd = [zig, "cc", "-std=c11", "-Wall", "-Wextra", "-Werror", *inc, "-o", str(exe),
           *[str(SRC / t) for t in TEST_RELS],
           # ★ 从 `PKG_FILES` **派生**实现源清单：以前这里手抄了 6 个 .c，
           # 与 `PKG_FILES` 是两份清单 ⇒ 新增实现源时必然漂一次（event_drain.c 就是这么漏的）。
           *[str(SRC / s) for s in PKG_FILES if s.endswith(".c")],
           *[str(p) for p in LINK_ONLY]]
    p = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8",
                       errors="replace")
    if p.returncode != 0:
        lines = (p.stderr or "").strip().splitlines()
        return False, False, (lines[-1] if lines else "编译失败")
    r = subprocess.run([str(exe)], capture_output=True, text=True, encoding="utf-8",
                       errors="replace")
    out = (r.stdout or "") + (r.stderr or "")
    fails = [ln.strip() for ln in out.splitlines() if "FAIL" in ln]
    if fails:
        summary = fails[0]
    else:
        lines = [ln for ln in out.splitlines() if ln.strip()]
        summary = lines[-1] if lines else ""
    return True, r.returncode == 0, summary


def main() -> int:
    ap = argparse.ArgumentParser(description="动作 50 变异测试")
    ap.add_argument("-k", dest="filter", default=None, help="只跑名字/AC 含该串的变异")
    a = ap.parse_args()

    zig = find_zig()
    if zig is None:
        print("找不到 zig：设 ZIG 环境变量、或把 zig 放进 PATH、或放到 <仓库根>/.tools/ziglang/")
        return 2

    picked = [(n, ac, ops) for (n, ac, ops) in MUTATIONS
              if a.filter is None or a.filter in n or a.filter in ac]
    if not picked:
        print(f"没有匹配 {a.filter!r} 的变异")
        return 2

    MUT.mkdir(parents=True, exist_ok=True)
    print(f"变异测试：{len(picked)} 处（zig = {zig}）")
    print("基线：未变异的副本必须先全绿")
    refresh_src()
    compiled, passed, summary = build_and_run(zig)
    if not compiled or not passed:
        print(f"  基线不是绿的，先修好再谈变异：{summary[:120]}")
        return 2
    print(f"  基线 OK：{summary}")

    ok, bad = 0, 0
    for name, ac, ops in picked:
        refresh_src()
        applied = True
        for fname, old, new in ops:
            path = SRC / fname
            text = path.read_text(encoding="utf-8")
            if text.count(old) != 1:
                print(f"  SKIP  {ac} ← {name}：锚点在 {fname} 里不唯一/不存在")
                applied = False
                break
            path.write_text(text.replace(old, new, 1), encoding="utf-8")
        if not applied:
            bad += 1
            continue
        compiled, passed, summary = build_and_run(zig)
        if not compiled:
            print(f"  CAUGHT(编译期) {ac} ← {name}：{summary[:110]}")
            ok += 1
        elif not passed:
            print(f"  CAUGHT {ac} ← {name}：{summary[:110]}")
            ok += 1
        else:
            print(f"  MISSED {ac} ← {name}：注入缺陷后测试仍然全绿（这条 AC 没有牙）")
            bad += 1

    shutil.rmtree(SRC, ignore_errors=True)
    print(f"结果：抓到 {ok} / {len(picked)}，漏 {bad}")
    return 0 if bad == 0 else 1


if __name__ == "__main__":
    sys.exit(main())

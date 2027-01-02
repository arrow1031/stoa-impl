#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
mutate.py — 包 40 的**变异测试**（自查脚本，不属于交付面）
============================================================================
"用例通过"只说明没红，不说明能红。本脚本对实现注入定向缺陷，逐条确认
由**对应的 AC** 抓到：经不起变异测试的 AC 等于没有防线。

用法（在实现仓根目录）：
    python 40-元数据引擎/mutate.py            # 全部变异
    python 40-元数据引擎/mutate.py -k AC-40.4 # 只跑名字含该串的变异

每个变异：备份 → 改一处（或多处）→ 编译 + 运行测试 → 断言"变红" → 还原。
还原用 try/finally 保证：即使中途异常也不会把缺陷留在源码里。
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
STORAGE = ROOT / "30-存储抽象层"
SAFEPATH = ROOT / "20-兼容层与安全路径"

# 源清单**从 SPEC 取**（原先此处另存一份，新增 `handles.c` 时漏改 ⇒ 变异构建漏编该文件、
# 基线退出码 2、整个夹具失效）。同一事实只留一处定义：`build.py` 的 `SPEC.sources`。
sys.path.insert(0, str(PKG))
import build as _pkg_build  # noqa: E402

SOURCES = list(_pkg_build.SPEC.sources)
# 同样只留一处定义：链接闭包也从 SPEC.link_only 取（原先手抄漏了 task-200 的 stfs_volhead.c
# ⇒ 基线链接失败 undefined symbol stfs_volhead_build/stfs_volhead_probe_device，整个变异夹具跑不起来）。
LINK_ONLY = [ROOT / s for s in _pkg_build.SPEC.link_only]

# (名称, 应抓到的 AC, [(文件, 原文, 替换), ...])
MUTATIONS = [
    ("卷信息不取自总账", "AC-40.1", [
        ("ledger.c", "info->mounted_at_seq = stfs_meta_ctx_i(ctx)->mounted_at_seq;",
         "info->mounted_at_seq = 0u;"),
    ]),
    ("提交只写一半对象（原子性破坏）", "AC-40.2", [
        ("cow.c", "            o->written = 1u;\n            stfs_meta_ctx_i(ctx)->stats.objects_written += 1u;\n            res.objects_written += 1u;\n            edit_apply_ledger_fields(edit, o);",
         "            o->written = 1u;\n            stfs_meta_ctx_i(ctx)->stats.objects_written += 1u;\n            res.objects_written += 1u;\n            edit_apply_ledger_fields(edit, o);\n            break;"),
    ]),
    ("affected 永不匹配实际变更", "AC-40.3", [
        ("cow.c", "        if (edit_subject_listed(edit, &e->subject) == 0u) {",
         "        if (1) {"),
    ]),
    ("每次提交都递增 VOLUME 世代", "AC-40.4", [
        ("cow.c", "    memset(&res, 0, sizeof(res));\n    res.struct_size = (uint32_t)sizeof(res);\n    res.txn_id = ctx->ledger.txn_id;\n\n    /* --- A. 主体更新（登记 + 世代递增；含预检，全做或全不做） ---------- */",
         "    edit->bump_volume = 1u;\n    memset(&res, 0, sizeof(res));\n    res.struct_size = (uint32_t)sizeof(res);\n    res.txn_id = ctx->ledger.txn_id;\n\n    /* --- A. 主体更新（登记 + 世代递增；含预检，全做或全不做） ---------- */"),
    ]),
    ("冻结主体被静默接受", "AC-40.6", [
        ("txn.c", "        if (entry->state == (uint32_t)STFS_SUBJECT_STATE_FROZEN ||\n            entry->state == (uint32_t)STFS_SUBJECT_STATE_CONVERTING) {\n            return STFS_ERR_SUBJECT_FROZEN;\n        }",
         "        /* 变异：不检查冻结状态 */"),
        ("cow.c", "        } else if (u->clusters != 0u &&\n                   stfs_meta_ctx_i(ctx)->subject_table.entries[index].state ==\n                       (uint32_t)STFS_SUBJECT_STATE_FROZEN) {\n            /* 冻结主体不得接受新写入：明确失败，**不得静默接受**（AC-40.6）。 */\n            return STFS_ERR_SUBJECT_FROZEN;\n        }",
         "        }"),
    ]),
    ("移交完成不递增目标世代", "AC-40.7", [
        ("subject.c", "        o->subject = src->next;\n        o->subject_mode = (uint32_t)STFS_META_SUBJ_EXISTING;",
         "        o->subject = src->next;\n        o->subject_mode = (uint32_t)STFS_META_SUBJ_NONE;"),
    ]),
    ("COW 克隆也复制数据", "AC-40.8", [
        ("snapshot.c", "    if (mode == (uint32_t)STFS_CLONE_COW) {",
         "    if (0) {"),
    ]),
    ("可引导卷不强制内核文件豁免", "AC-40.9", [
        ("ledger.c", "        in_out->allow_kernel_file_move = 0u;\n        out->kernel_move_forced_off = 1u;",
         "        out->kernel_move_forced_off = 0u;"),
    ]),
    ("主总账降级被藏起来", "AC-40.10", [
        ("ledger.c", "        if (trusted == STFS_META_LEDGER_SECONDARY) {",
         "        if (0) {"),
    ]),
    ("不确定的提交被当成可重试", "AC-40.11", [
        ("txn.c", "        if (rc == STFS_ERR_TIMEOUT) {",
         "        if (rc == STFS_ERR_TIMEOUT || rc == STFS_ERR_INTEGRITY_UNCERTAIN) {"),
    ]),
    ("日志量上限判定用 >=（边界错）", "AC-40.12", [
        ("ledger.c", "    if (limit != 0u && ctx->ledger.journal_total_bytes > limit) {",
         "    if (limit != 0u && ctx->ledger.journal_total_bytes >= limit) {"),
    ]),
    # ★ 2026-11-13（Lead）：这条变异**换靶**。原靶是挂载路径里 `bitmap_trusted = 0u` 那行赋值，
    #   而它随后被 `bitmap_trusted = led_bitmap_trusted(ctx)` **无条件覆盖** ⇒ 变异打在**死存储**上，
    #   任何测试都不可能抓到（lib-40 的判定，我核过 ledger.c 2189-2218）。
    #   「忽略 needs_rescan 契约」的真实语义在**判词**里：`led_bitmap_trusted()` 把 30 的 trusted 透传，
    #   而 30 的 trusted 已经包含 needs_rescan。所以把判词改成恒 1 才是这条契约被违反。
    #   ⇒ 变异体本身也要有区分度（§2.21）：改死代码红不了是必然的，不是“测试缺覆盖”。
    ("忽略 needs_rescan 契约", "needs_rescan", [
        ("ledger.c", "    return (bs.trusted != 0u) ? 1u : 0u;",
         "    return 1u;   /* MUTANT：把 30 的判词当可信 */"),
    ]),
    ("保留名不分大小写拦截失效", "名称纪律", [
        ("ledger.c", "            if (a >= 'a' && a <= 'z') {\n                a = (char)(a - 'a' + 'A');\n            }",
         "            (void)0;"),   # 2026-12-18：缩进跟源码同步（12 空格；ledger.c:336）
    ]),
    ("不校验元数据对象头 CRC", "对象头校验", [
        # ★ 2026-11-13（Lead）：锚点跟源码同步 —— `return STFS_ERR_CORRUPT();` 已被 `STFS_RET_CORRUPT()`
        #   宏取代，旧锚点**静默失配**（报「锚点未命中」却混在“未被抓到”里 ⇒ 看起来像覆盖缺口）。
        ("cow.c", "    if (crc != head->crc32c) {\n        STFS_RET_CORRUPT();\n    }",
         "    (void)crc;"),
    ]),
    # 批 R1-v1退役（FREEZE.md §7.1「头闸门」）的**定向**变异：把"v1 内嵌链字节"的响亮拒绝
    # 拆掉 ⇒ 旧表示被静默接受（历史实测后果：v1 数据链不在主体表里 ⇒ 70 重建看不见它 ⇒
    # 把仍在用的数据块当空闲发出去 ⇒ 数据丢失）。期望由用例内负对照 `neg⑥v1` 抓红
    # （`test_main.c` 断言 `stfs_meta_file_read(...) == STFS_ERR_CORRUPT`；
    #  B7 收口：旧字节按腐败拒绝，不再报 NOT_SUPPORTED）。
    ("v1 内嵌链闸门失效（旧表示被静默接受）", "R1-v1退役头闸门（§7.1）", [
        ("file.c",
         "    if (h.map_version == STFS_META_FILE_MAP_VERSION_NONE && h.first_blk != 0u) {\n        STFS_RET_CORRUPT();\n    }",
         "    if (0) {\n        STFS_RET_CORRUPT();\n    }"),
    ]),
    # ★ 2026-12-16（件187）：名字闸门的两条定向变异。
    #   ① 禁用字符表是全仓**唯一**一张表（`k_np_illegal`），把它清空 =「闸门还在、一个字符都不拦」
    #      ⇒ name187①（12 个禁用名 × 建文件/建目录）与③（改名两侧）必须红。
    #   ② 变异的是**策略位**而不是表：策略被无视 ⇒ 调用方给的 `POLICY_NONE` 放宽也照样拦
    #      ⇒ name187④ 必须红。为什么非要单独一条：其余用例只证明「默认策略会拦」，
    #      证明不了「规则是策略驱动的」——散落的硬编码 if 也能过那些用例，
    #      所以必须有一条盯住「可配置」这件承诺本身。
    ("文件名禁用字符闸门失效（`x:alt` 被静默建出来）", "件187 名字闸门", [
        ("ledger.c", 'static const char k_np_illegal[] = ":*?\\"<>|";',
         'static const char k_np_illegal[] = "";   /* MUTANT：表清空，闸门形同不存在 */'),
    ]),
    ("名字策略位被忽略（策略恒为全开）", "件187 名字闸门", [
        ("ledger.c", "    *out_flags = policy->flags;",
         "    *out_flags = (uint32_t)STFS_META_NAME_POLICY_WINDOWS;   /* MUTANT：忽略调用方策略 */"),
    ]),
    # task-157（2026-12-16）批的**定向**变异：把"批内推迟"这条闸门关掉 ⇒ 批内每一笔照旧
    # 各自独立提交（= 引入批之前的形状）。判据必须变红，读数三条各自独立：
    #   ① `stats.ledger_commits` 涨 5（不是 1）⇒ 判据③（同批 N 笔 ⇒ 提交次数 1）红；
    #   ② 设备屏障 5 次（不是 1）⇒ "5 笔合 1 次"红；
    #   ③ 批内不可见被破坏 ⇒ 判据② 的掉电对照红。
    ("批退化成每笔独立提交（batch_end 不再合并）", "task-157 判据③", [
        ("cow.c",
         "    if (stfs_meta_batch_of(ctx) != NULL) {\n        if (stfs_meta_batch_can_defer(ctx, edit) != 0u) {",
         "    if (0) {\n        if (stfs_meta_batch_can_defer(ctx, edit) != 0u) {"),
    ]),
    # 写入耐久性（2026-12-16）的**定向**变异：把提交点后置屏障的闸门关掉（= 永远按默认
    # off 跑）。读数仪器必须变红，且三个读数各自独立地证明"这条屏障真的发生过"：
    #   ① A(on) 臂 `commit_flush_n` 不再 +1 ⇒ 后置屏障计数是空话；
    #   ② A(on) 臂设备屏障只剩 C2 那一次（+1 而不是 +2）；
    #   ③ B 臂同样塌回 0/+5 ⇒ 「不包批的代价」这张对照也一并失真。
    ("提交点后置屏障永不发生（按默认 off 跑）", "durable A(on)", [
        ("ledger.c",
         "    if (ctx->commit_flush != 0u) {",
         "    if (0) {   /* MUTANT：后置屏障闸门被拔掉 */"),
    ]),
    # 2026-12-16（映射校验副本收口）：整图 / 区间两个入口合并成「一份实现 + 两个入口壳」后，
    # 两条**差异**必须有牙 —— 每条变异把一处差异抹平，必由 mm 用例（test_map_validate_merge_table）抓红：
    #   ① Σused ≥ size 只在整图成立：让区间入口也判它 ⇒ 区间行（base-mid 等）变 CORRUPT ⇒ 红；
    #   ② 区间外的块一次都不读：让 [b0,b1) 跳过失效 ⇒ 范围外坏块那一行的区间读数变 CORRUPT ⇒ 红。
    ("区间校验也判 Σused≥size（整图专属判据被挪进公共）", "映射校验 · 判据⑤只在整图", [
        ("file.c",
         "            rc = file_map_validate_stream(ctx, &fh, 1u, rb0, rb1, 0u, 0u);",
         "            rc = file_map_validate_stream(ctx, &fh, 1u, rb0, rb1, 1u,\n"
         "                                          (uint64_t)fh.block_count * (uint64_t)file_block_cap(ctx));"),
    ]),
    ("删掉区间跳过（[b0,b1) 对公共实现失效）", "映射校验 · 区间外块一次不读", [
        ("file.c",
         "            if (k < b0) {",
         "            if (k < b0 && 0) {   /* MUTANT：区间跳过失效 */"),
    ]),
    # task-197（2026-12-16）：**批的产品消费者（回收站清扫）**的两条定向变异。
    #   ① 关掉"开批" ⇒ 清扫退回逐条提交（= 引入批之前的形状）。判据②的读数必须变红：
    #      提交点 5（不是 2）、屏障 5 / 10（不是 2 / 4）、形状断言全红。
    #   ② 把"批内只排队"改成"当场就放" ⇒ 违反判据 157-J1（盘上版本仍指着这些簇）。
    #      守卫（cow.c 的簇归还唯一入口）必须响：零释放 + 计数 +1 ⇒ 用例 ⑤ 的"守卫计数 0"变红。
    ("回收站清扫不包批（批消费者退化成逐条提交）", "task-197 判据①", [
        ("dir.c",
         "    if (stfs_meta_batch_begin(volume, 0u, NULL) == STFS_OK) {",
         "    if (0) {   /* MUTANT：开批被关掉 ⇒ 逐条提交 */"),
    ]),
    ("批内提前放簇（157-J1 顺序纪律被破坏）", "task-197 判据①", [
        ("cow.c",
         "    if (stfs_meta_batch_of(ctx) != NULL) {\n        stfs_meta_batch_note_release_violation();",
         "    if (0) {   /* MUTANT：批内释放守卫失效（提前放簇会被放行） */\n        stfs_meta_batch_note_release_violation();"),
    ]),
    # ---- task-190（件190）：可写子卷视图 —— 三个变异，各自钉一条判据 ----
    # ① 回写断开：载荷里的子卷条目仍写**旧根** ⇒ 写成功了但下次挂载读回旧版本（判据②红）。
    ("子卷根回写被断开（载荷仍写旧根）", "件190 判据②", [
        ("cow.c",
         "    sv->root_cluster = root;\n    sv->root_clusters = clusters;",
         "    /* MUTANT：载荷里不换根（回写断开） */"),
    ]),
    # ② 提交点替换被撤：子卷的写把**视图根**写进总账 ⇒ 回主卷读到克隆的内容（串卷）。
    ("提交点被写成视图根（串卷）", "件190 判据②", [
        ("cow.c",
         "        if (wb_active != 0u) {\n            edit->ledger.subject_table_cluster =",
         "        if (0) {   /* MUTANT：不换回主卷根 */\n            edit->ledger.subject_table_cluster ="),
    ]),
    # ③ retain 被撤：克隆不再持有共享视图 ⇒ 写源/销毁克隆之后，克隆读到的簇已被回收。
    ("COW 克隆不记账（retain 被撤）", "件190 判据②", [
        ("snapshot.c",
         "        rc = stfs_meta_refcount_retain_root(ctx, snap.root_cluster, snap.root_clusters);",
         "        rc = STFS_OK;   /* MUTANT：共享视图不 retain */"),
    ]),
    # ---- task-207：把 v4 计数表指针从提交字段清单里删回去（原泄漏形态）----
    # 新判据（task-164 ③ 真值 4 + task-207 写/读/释放）必须变红。
    ("计数表指针不进提交字段清单（task-207 原泄漏）", "task-207", [
        ("ledger.c",
         "    if (edit->refcount_table_cluster != 0u) {\n"
         "        view.refcount_table_cluster = edit->refcount_table_cluster;\n"
         "        view.refcount_table_clusters = edit->refcount_table_clusters;\n"
         "    }",
         "    if (0) {   /* MUTANT：提交字段清单删掉计数表指针 */\n"
         "        view.refcount_table_cluster = edit->refcount_table_cluster;\n"
         "        view.refcount_table_clusters = edit->refcount_table_clusters;\n"
         "    }"),
    ]),
]


def build_and_run() -> tuple[int, str]:
    BUILD.mkdir(parents=True, exist_ok=True)
    exe = BUILD / "mutate_test.exe"
    inc = ["-I", str(PKG), "-I", str(API), "-I", str(STORAGE), "-I", str(SAFEPATH)]
    cmd = ["zig", "cc", "-std=c11", "-Wall", "-Wextra", "-Werror", *inc,
           "-o", str(exe),
           str(PKG / "test/test_main.c"), str(PKG / "test/test_device.c"),
           *[str(PKG / s) for s in SOURCES], *[str(p) for p in LINK_ONLY]]
    zig = shutil.which("zig") or str(ROOT.parent / ".tools/ziglang/zig.exe")
    cmd[0] = zig
    p = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8",
                       errors="replace")
    if p.returncode != 0:
        return 2, "编译失败\n" + (p.stdout or "") + (p.stderr or "")
    r = subprocess.run([str(exe)], capture_output=True, text=True, encoding="utf-8",
                       errors="replace")
    return r.returncode, (r.stdout or "")


def _write_text_retry(path: Path, text: str, tries: int = 5) -> None:
    """原子写 + 重试。

    为什么不用 `path.write_text`：Windows 上偶发 `OSError: [Errno 22]`（并行会话/杀软
    短时占用），而**变异测试是在改冻结包的源码**——失败若发生在恢复阶段，就会把注入的
    缺陷**留在工作区**里（本包首次合练时就真发生过一次，被 `git status` 抓到）。
    故：写临时文件 + `os.replace`（原子），并对占用重试。
    """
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
    """返回"交付面相对 HEAD 已改动"的文件列表（git 不可用时返回空表）。

    变异测试的前提是**被改的文件与 HEAD 一致**：否则一旦中途异常，就没法用 git 恢复，
    而且会把别人正在改的内容搅进来。故先拒绝在脏交付面上运行。
    """
    if shutil.which("git") is None:
        return []
    r = subprocess.run(["git", "status", "--porcelain", "--", str(PKG.name)],
                       cwd=ROOT, capture_output=True, text=True,
                       encoding="utf-8", errors="replace")
    if r.returncode != 0:
        return []
    out = []
    for line in (r.stdout or "").splitlines():
        out.append(line[3:].strip())
    return out


def run_mutation(name: str, expected: str, patches: list) -> tuple[bool, str]:
    backups = {}
    # ★ 2026-11-13（Lead）：恢复时连 **mtime/atime** 一起还原。
    #   为什么必须：变异测试是**在原地改冻结包源码**再恢复；而 `_write_text_retry` 走
    #   `os.replace` ⇒ 恢复后 mtime 变成“现在”。于是紧随其后的「工具新鲜度」判据会
    #   误报“工具早于源码”⇒ `pack_e2e` 等**三条无关判据**连带变红（实测踩到一整轮）。
    #   mtime 不是内容，恢复它不会掩盖任何真实变化；不恢复则是**判据之间的假耦合**。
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
            # （实测踩到：本包 14 条里 7 条因 CRLF 文件失配而"未被抓到"）。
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
            return False, "注入缺陷后测试**仍然通过**（该 AC 抓不到这类缺陷）"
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
                    # 内容已还原（上面比过）⇒ 再把时间戳还原，避免“新鲜度”判据被变异测试污染
                    os.utime(PKG / rel, ns=mtimes[rel])
            except Exception as e:  # noqa: BLE001
                restore_errors.append(f"{rel}（{e}）")
        if restore_errors:
            # 必须让人看见：此刻工作区里可能残留注入的缺陷
            print("  !!! 恢复失败，工作区可能残留注入缺陷：" + "；".join(restore_errors))
            print("  !!! 请执行：git -C %s checkout -- \"%s\"" % (ROOT, PKG.name))
            raise SystemExit(3)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("-k", default="", help="只跑名称/AC 含该串的变异")
    ap.add_argument("--allow-dirty", action="store_true",
                    help="允许交付面已改动（不推荐：异常时无法用 git 恢复）")
    a = ap.parse_args()

    dirty = delivery_face_dirty()
    if dirty and not a.allow_dirty:
        print("交付面已相对 HEAD 改动，拒绝跑变异测试（无法保证可恢复）：")
        for d in dirty:
            print("  - " + d)
        print("先提交/还原这些改动，或显式加 --allow-dirty。")
        return 2

    rc, out = build_and_run()
    print(f"基线：退出码 {rc}（应为 0）")
    m = re.search(r"=== 结果：(\d+) 项检查，(\d+) 项失败 ===", out)
    if m:
        print(f"基线检查数：{m.group(1)}，失败：{m.group(2)}")
    if rc != 0:
        print(out[-2000:])
        return 1

    ok = 0
    bad = []
    for name, expected, patches in MUTATIONS:
        if a.k and a.k not in name and a.k not in expected:
            continue
        caught, why = run_mutation(name, expected, patches)
        tag = "OK  " if caught else "MISS"
        print(f"  {tag} {name}（应由 {expected} 抓到）— {why}")
        if caught:
            ok += 1
        else:
            bad.append(name)
    total = ok + len(bad)
    print(f"\n变异测试：{ok}/{total} 被对应 AC 抓到，漏 {len(bad)}")
    if bad:
        print("未被抓到：" + ", ".join(bad))
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())

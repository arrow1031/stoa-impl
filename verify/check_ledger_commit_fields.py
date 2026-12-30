#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""check_ledger_commit_fields.py —— 总账字段清单「不漏一位」的静态判据（task-207）。

为什么需要它：总账 v4 的 `refcount_table_cluster/clusters` 在扩展结构里定义、在
`led_build_ext` / `led_view_from_ext` 里读写，却**没进** `stfs_meta_ledger_commit()`
的提交字段清单（`stfs_meta_ledger_edit_from_view()` 也漏抄）⇒ 那张表每次提交都
落盘，总账指针却恒为 0。这不是一次手滑，而是**两份清单各写一遍**的必然后果：
新增字段时编译期没有任何信号提醒你回去补另外两处。

本判据把三对清单做成机械差集（任一位漏掉就红）：
  A. `stfs_meta_ledger_commit_t` 的每个字段：
       · 必须被 `stfs_meta_ledger_edit_from_view()` 抄进 edit（否则调用方拿到的永远是 0）；
       · 必须在 `stfs_meta_ledger_commit()` 里写进 `view.<同名字段>`（否则 edit 里的值被静默忽略）。
  B. `stfs_meta_ledger_ext_t` 的每个持久字段：
       · 必须在 `led_build_ext()` 由 view 写出（否则提交把它写成 0）；
       · 必须在 `led_view_from_ext()` 读回 view（否则挂载读不到它）。
  C. 白名单只收「有独立处理且写明理由」的字段（元数据/保留位/由 v1 前缀承载），
     不许用「先加白名单」绕开补齐。

用法：
    python verify/check_ledger_commit_fields.py             # 判据（绿/红）
    python verify/check_ledger_commit_fields.py --self-test # 先证明判据有牙
"""

import argparse
import pathlib
import re
import sys

REPO = pathlib.Path(__file__).resolve().parent.parent
META = REPO / "40-元数据引擎" / "meta.h"
LEDGER = REPO / "40-元数据引擎" / "ledger.c"
LAYOUT = REPO / "40-元数据引擎" / "stfs_meta_layout.h"

# 提交字段：不写进 view.<同名> 的只有这两位（各有理由）
COMMIT_CARRY_ALLOW = {
    "vol_attrs_set": "b257: led_commit_prepare 以位运算合并 view.vol_attrs，不是直接同名复制",
    "vol_attrs_clear": "b257: 同上",
    "struct_size": "结构自述，只校验不落盘",
    "refcount_commit_reserved0": "保留位：只校验必须为 0，不落视图",
    "used_bitmap_commit_reserved0": "v5 保留位：只校验必须为 0，不落视图",
}
# edit_from_view 不抄的字段（提交侧生成 / 保留位）
EDIT_FROM_VIEW_ALLOW = {
    "vol_attrs_set": "b257: 非 view 字段，由调用方设置（合并语义在 led_commit_prepare）",
    "vol_attrs_clear": "b257: 同上",
    "txn_id": "0 = 提交时自动取当前 +1（提交侧生成）",
    "refcount_commit_reserved0": "保留位：必须保持 0（memset 已给）",
    "used_bitmap_commit_reserved0": "v5 保留位：必须保持 0（memset 已给）",
}
# 扩展记录里由常量/保留位/CRC 填充的字段（不由 view 逐字搬）
EXT_BUILD_ALLOW = {
    "magic": "常量 STFS_META_LEDGER_EXT_MAGIC",
    "struct_size": "常量 STFS_META_LEDGER_EXT_BYTES",
    "version": "常量 STFS_META_FORMAT_VERSION",
    "crc32c": "写前按覆盖区计算",
    "format_flags": "保留位：memset 置 0 且读侧校验必须为 0",
    "reserved0": "保留位：memset 置 0 且读侧校验必须为 0",
    "reserved1": "保留位：memset 置 0 且读侧校验必须为 0",
    "refcount_reserved0": "保留位：memset 置 0（v4 新增，纳入 CRC）",
    "used_bitmap_reserved0": "v5 保留位：memset 置 0（纳入 crc32c_tail）",
    "crc32c_tail": "写前按覆盖区 [0,280) 计算（尾追加字段的独立 CRC）",
    "reserved2": "v5 保留位：memset 置 0（纳入 crc32c_tail）",
}
# 扩展记录里由 v1 前缀或常量承载的字段（view 不从 ext 取它们）
EXT_VIEW_ALLOW = {
    "magic": "身份字段，parse 校验",
    "struct_size": "自述，parse 校验",
    "version": "版本，parse 分派",
    "txn_id": "交叉校验三件套（来自 v1 前缀）",
    "cluster_size": "交叉校验三件套（来自 v1 前缀）",
    "root_log_cluster": "交叉校验三件套（来自 v1 前缀）",
    "crc32c": "校验字段",
    "format_flags": "保留位，只校验为 0",
    "reserved0": "保留位，只校验为 0",
    "reserved1": "保留位，只校验为 0",
    "refcount_reserved0": "保留位，只校验为 0",
    "used_bitmap_reserved0": "v5 保留位，只校验为 0",
    "crc32c_tail": "校验字段（尾追加字段的独立 CRC）",
    "reserved2": "v5 保留位，只校验为 0",
}


def strip_comments(text):
    """去掉 /* */ 与 // 注释，保留换行（行号仍可读）。"""
    text = re.sub(r"/\*.*?\*/", lambda m: "\n" * m.group(0).count("\n"), text, flags=re.S)
    text = re.sub(r"//[^\n]*", "", text)
    return text


def struct_fields(src, typedef_name):
    """取 typedef struct { ... } <name>; 的字段名清单（按声明顺序）。"""
    m = re.search(r"typedef\s+struct\s+\w*\s*\{([^{}]*)\}\s*(?:STFS_ALIGN8\s+)?" +
                  re.escape(typedef_name) + r"\s*;", src, flags=re.S)
    if not m:
        return None
    out = []
    for decl in m.group(1).split(";"):
        decl = decl.strip()
        if not decl:
            continue
        decl = re.sub(r"\[[^\]]*\]", "", decl)  # 去掉数组维度
        ids = re.findall(r"[A-Za-z_]\w*", decl)
        if ids:
            out.append(ids[-1])
    return out


def function_body(src, func_name):
    """取函数体（花括号配对；src 已去注释）。"""
    m = re.search(r"\b" + re.escape(func_name) + r"\s*\(", src)
    if not m:
        return None
    i = src.find("{", m.end())
    if i < 0:
        return None
    depth = 0
    for j in range(i, len(src)):
        c = src[j]
        if c == "{":
            depth += 1
        elif c == "}":
            depth -= 1
            if depth == 0:
                return src[i + 1:j]
    return None


def carry_pairs(body):
    """从提交函数体里取 (view 字段, edit 字段) 的赋值对（按语句切）。"""
    pairs = set()
    for stmt in body.split(";"):
        if "view." not in stmt or "edit->" not in stmt:
            continue
        vs = re.findall(r"view\.(\w+)\s*=", stmt)
        es = re.findall(r"edit->(\w+)", stmt)
        for v in vs:
            for e in es:
                pairs.add((v, e))
    return pairs


def check_texts(meta_text, ledger_text, layout_text):
    """返回问题清单（空 = 绿）。"""
    problems = []
    meta_s = strip_comments(meta_text)
    ledger_s = strip_comments(ledger_text)
    layout_s = strip_comments(layout_text)

    commit_fields = struct_fields(meta_s, "stfs_meta_ledger_commit_t")
    ext_fields = struct_fields(layout_s, "stfs_meta_ledger_ext_t")
    if not commit_fields:
        return ["找不到 stfs_meta_ledger_commit_t 的结构定义"]
    if not ext_fields:
        return ["找不到 stfs_meta_ledger_ext_t 的结构定义"]

    # A1: edit_from_view 必须抄每个提交字段
    edit_body = function_body(ledger_s, "stfs_meta_ledger_edit_from_view")
    if edit_body is None:
        problems.append("找不到 stfs_meta_ledger_edit_from_view 的函数体")
    else:
        assigned = set(re.findall(r"out->(\w+)\s*=", edit_body))
        for f in commit_fields:
            if f in EDIT_FROM_VIEW_ALLOW:
                continue
            if f not in assigned:
                problems.append("edit_from_view 漏抄提交字段：" + f)

    # A2: 提交路径必须把每个提交字段写进 view.<同名>
    # 2026-12-16（task-210 COMMIT-GROUP）：算视图那段移到 `led_commit_prepare`（defer 与 commit 共用）
    #   ⇒ 先在 prepare 里找；找不到再回退 commit（老形状）。
    commit_body = function_body(ledger_s, "led_commit_prepare")
    if commit_body is None:
        commit_body = function_body(ledger_s, "stfs_meta_ledger_commit")
    if commit_body is None:
        problems.append("找不到 led_commit_prepare / stfs_meta_ledger_commit 的函数体")
    else:
        pairs = carry_pairs(commit_body)
        for f in commit_fields:
            if f in COMMIT_CARRY_ALLOW:
                continue
            if (f, f) not in pairs:
                problems.append("ledger_commit 漏应用提交字段：view." + f)

    # B1: led_build_ext 必须写出每个持久扩展字段
    build_body = function_body(ledger_s, "led_build_ext")
    if build_body is None:
        problems.append("找不到 led_build_ext 的函数体")
    else:
        for f in ext_fields:
            if f in EXT_BUILD_ALLOW:
                continue
            if not re.search(r"\bv->" + re.escape(f) + r"\b", build_body):
                problems.append("led_build_ext 漏写扩展字段：" + f)

    # B2: led_view_from_ext 必须读回每个持久扩展字段
    vfe_body = function_body(ledger_s, "led_view_from_ext")
    if vfe_body is None:
        problems.append("找不到 led_view_from_ext 的函数体")
    else:
        for f in ext_fields:
            if f in EXT_VIEW_ALLOW:
                continue
            if not re.search(r"\bext->" + re.escape(f) + r"\b", vfe_body):
                problems.append("led_view_from_ext 漏读扩展字段：" + f)
    return problems


def _synth(refcount_in_commit=True, refcount_in_edit=True, ext_roundtrip=True):
    """自检用的最小同形源码（只含本判据解析的三张结构 + 三个函数）。"""
    edit_line = "    out->refcount_table_cluster = view->refcount_table_cluster;\n" if refcount_in_edit else ""
    apply_line = "        view.refcount_table_cluster = edit->refcount_table_cluster;\n" if refcount_in_commit else ""
    build_line = "    ext.refcount_table_cluster = v->refcount_table_cluster;\n" if ext_roundtrip else ""
    view_line = "    out->refcount_table_cluster = ext->refcount_table_cluster;\n" if ext_roundtrip else ""
    meta = "\n".join([
        "typedef struct stfs_meta_ledger_commit {",
        "    uint32_t struct_size;",
        "    uint64_t epoch;",
        "    stfs_cluster_t refcount_table_cluster;",
        "} STFS_ALIGN8 stfs_meta_ledger_commit_t;",
    ])
    layout = "\n".join([
        "typedef struct stfs_meta_ledger_ext {",
        "    uint64_t magic;",
        "    uint64_t epoch;",
        "    stfs_cluster_t refcount_table_cluster;",
        "} STFS_ALIGN8 stfs_meta_ledger_ext_t;",
    ])
    ledger = "\n".join([
        "void stfs_meta_ledger_edit_from_view(const v_t *view, c_t *out)",
        "{",
        "    memset(out, 0, sizeof(*out));",
        "    out->struct_size = (uint32_t)sizeof(*out);",
        "    out->epoch = view->epoch;",
        edit_line.rstrip("\n"),
        "}",
        "stfs_status_t stfs_meta_ledger_commit(ctx_t *ctx, const c_t *edit)",
        "{",
        "    v_t view = ctx->ledger;",
        "    if (edit == NULL || edit->struct_size < sizeof(*edit)) { return -1; }",
        "    view.epoch = edit->epoch;",
        "    if (edit->refcount_table_cluster != 0u) {",
        apply_line.rstrip("\n"),
        "    }",
        "    return 0;",
        "}",
        "void led_build_ext(const v_t *v, uint8_t *sec)",
        "{",
        "    ext_t ext;",
        "    memset(&ext, 0, sizeof(ext));",
        "    ext.epoch = v->epoch;",
        build_line.rstrip("\n"),
        "}",
        "void led_view_from_ext(const ext_t *ext, v_t *out)",
        "{",
        "    out->epoch = ext->epoch;",
        view_line.rstrip("\n"),
        "}",
    ])
    # 空行由 rstrip 留下的空串是合法的 C 空行
    return meta, ledger, layout


def self_test():
    ok = True
    good = check_texts(*_synth())
    if good:
        print("FAIL 自检：完好样本被误报：" + "; ".join(good))
        ok = False
    bad1 = check_texts(*_synth(refcount_in_edit=False))
    if not any("edit_from_view" in p and "refcount_table_cluster" in p for p in bad1):
        print("FAIL 自检：edit_from_view 漏抄没被抓到")
        ok = False
    bad2 = check_texts(*_synth(refcount_in_commit=False))
    if not any("ledger_commit 漏应用" in p for p in bad2):
        print("FAIL 自检：提交字段没写进 view 没被抓到")
        ok = False
    bad3 = check_texts(*_synth(ext_roundtrip=False))
    if not any("led_build_ext 漏写" in p for p in bad3):
        print("FAIL 自检：扩展写侧漏字段没被抓到")
        ok = False
    if not any("led_view_from_ext 漏读" in p for p in bad3):
        print("FAIL 自检：扩展读侧漏字段没被抓到")
        ok = False
    print("RESULT:", "PASS" if ok else "FAIL")
    return 0 if ok else 1


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--self-test", action="store_true")
    a = ap.parse_args()
    if a.self_test:
        return self_test()
    for p in (META, LEDGER, LAYOUT):
        if not p.is_file():
            print("LEDGER-COMMIT-FIELDS: FAIL（缺文件 %s）" % p)
            return 1
    problems = check_texts(
        META.read_text(encoding="utf-8", errors="replace"),
        LEDGER.read_text(encoding="utf-8", errors="replace"),
        LAYOUT.read_text(encoding="utf-8", errors="replace"),
    )
    if problems:
        print("LEDGER-COMMIT-FIELDS: FAIL（%d 处）" % len(problems))
        for p in problems:
            print("  - " + p)
        return 1
    print("LEDGER-COMMIT-FIELDS: PASS（提交字段 / 扩展写读清单差集 = 空）")
    return 0


if __name__ == "__main__":
    sys.exit(main())

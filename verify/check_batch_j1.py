#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""check_batch_j1.py — 判据 157-J1 的**静态**检查（task-197，2026-12-16）

判据原文（task-157 文档 §判据 157-J1）：
  **批开着时，盘上版本不是权威。**批内已生效的世代与「主体 → 对象」指针只存在于内存镜像；
  因此批开着时**禁止按盘重同步镜像**（`stfs_meta_tables_load()` 一类），也禁止任何
  「读盘即得当前状态」的假设 —— 检查点 / flush 必须先 `batch_end`。

本脚本把「批开着」**近似**成一段源码区间：每个 `stfs_meta_batch_begin(` 起、到它之后第一个
`stfs_meta_batch_end(` 止。这段区间里出现 `tables_load` ⇒ 退出码 1。

为什么只能近似（**已知盲区，写清楚比假装覆盖全更有价值**）：
  ① **跨函数配对**：`dir.c` 的 `dir_purge_batch_t` 是「A 处开、B 处关」（open/flush 两个函数），
     本脚本会把「开批那一行 → 后面第一个 end」当成区间 ⇒ 与真实开着的时间窗只是近似；
     真实守卫靠运行期那一条（`cow.c::stfs_meta_object_release_deleted` 的批内零释放）。
  ② **嵌套批**：两层 begin 时按「最近的 end」配对，可能截断；本包契约禁止嵌套（BUSY），
     所以今天不会发生，但脚本本身不认识嵌套。
  ③ **宏包装**：`BEGIN()/END()` 一类看不到（本包目前没有这种包装）。
  ④ **只查一个词**：`tables_load`。别名、函数指针、间接调用查不出。
  ⑤ **不进构建**：`build.py` 不调用本脚本（要人跑 / 门禁跑）。

用法：python verify/check_batch_j1.py    退出码 0=通过，1=违规，2=环境问题
"""

import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
PKG = ROOT / '40-元数据引擎'

BEGIN = 'stfs_meta_batch_begin('
END = 'stfs_meta_batch_end('
FORBIDDEN = 'tables_load'


def strip_comments(src: str) -> str:
    """去掉注释与字符串字面量（避免把注释里的词当违规）。粗粒度够用：本包没有嵌套注释。"""
    out = []
    i, n = 0, len(src)
    while i < n:
        c = src[i]
        if c == '/' and i + 1 < n and src[i + 1] == '*':
            j = src.find('*/', i + 2)
            i = n if j < 0 else j + 2
            out.append(' ' * 1)
        elif c == '/' and i + 1 < n and src[i + 1] == '/':
            j = src.find('\n', i)
            i = n if j < 0 else j
            out.append(' ' * 1)
        elif c == '"':
            j = i + 1
            while j < n and src[j] != '"':
                j += 2 if src[j] == '\\' else 1
            i = j + 1
            out.append('""')
        elif c == "'":
            j = i + 1
            while j < n and src[j] != "'":
                j += 2 if src[j] == '\\' else 1
            i = j + 1
            out.append("''")
        else:
            out.append(c)
            i += 1
    return ''.join(out)


def main() -> int:
    if not PKG.is_dir():
        print('找不到包目录：%s' % PKG)
        return 2
    files = sorted(p for p in PKG.glob('*.c'))
    if not files:
        print('包里没有 .c 文件：%s' % PKG)
        return 2
    violations = []
    scanned = 0
    for f in files:
        raw = f.read_text(encoding='utf-8')
        src = strip_comments(raw)
        pos = 0
        while True:
            b = src.find(BEGIN, pos)
            if b < 0:
                break
            e = src.find(END, b)
            if e < 0:
                print('WARN %s: 有 begin 却没有 end（区间无法界定）' % f.name)
                break
            body = src[b:e]
            scanned += 1
            if FORBIDDEN in body:
                line = raw[:b].count('\n') + 1
                violations.append((f.name, line))
            pos = e + len(END)
    print('检查了 %d 个「begin → 首个 end」区间（%d 个非测试源文件）' % (scanned, len(files)))
    if violations:
        for name, line in violations:
            print('❌ %s:%d —— 批的 API 区间内出现 `%s`（违反判据 157-J1）' % (name, line, FORBIDDEN))
        return 1
    print('✅ 批的 API 区间内没有 `%s`（判据 157-J1 静态面；盲区见文件头）' % FORBIDDEN)
    return 0


if __name__ == '__main__':
    sys.exit(main())

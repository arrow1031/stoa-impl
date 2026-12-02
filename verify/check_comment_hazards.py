#!/usr/bin/env python3
# -*- coding: utf-8 -*-
'''注释危险形态检查（COMMENT-STANDARD R1/R2）。

起因：2026-11-10 驱动注释里写了 `Prov*/Diag*`，其中 `*/` 提前闭合注释块，
后半句 `Diag* 基本不重叠…` 变成代码 ⇒ use of undeclared identifier ⇒ B6 编排 rc=3。

判据（只扫 .c/.h）：
  R1  同一行里 `*/` 之后**还出现中文/全角标点** ⇒ 该段本应是注释，却成了代码
  R2  同一行里 `/*` 出现两次且两次之间没有 `*/` ⇒ 嵌套（C 不允许）

为什么不跟踪跨行块注释状态：那需要真正的词法分析（字符串里的 /* 会骗过状态机），
而这两条**逐行**判据已经能覆盖本次事故的两个形态，且零误报。
'''
from __future__ import annotations

import argparse
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
CJK = r'[\u4e00-\u9fff\u3000-\u303f\uff00-\uffef]'


def scan_line(line: str):
    out = []
    k = line.find('*/')
    if k >= 0:
        tail = line[k + 2:]
        m = re.search(CJK, tail)
        if m:
            # 同一行若有**另一个**注释紧随其后（先出现 /* 再出现中文），那是第二段注释，不算危险。
            nxt = tail.find('/*')
            if nxt < 0 or nxt > m.start():
                out.append('R1 注释提前闭合：`*/` 之后仍出现中文')
    a = line.find('/*')
    if a >= 0:
        b = line.find('/*', a + 2)
        if b >= 0 and line.find('*/', a) > b:
            out.append('R2 同一行块注释里嵌套 /*')
    return out


def scan_tree(root: pathlib.Path):
    hits = []
    for p in list(root.rglob('*.c')) + list(root.rglob('*.h')):
        if '.git' in p.parts:
            continue
        try:
            t = p.read_text(encoding='utf-8', errors='replace')
        except Exception:
            continue
        for i, line in enumerate(t.splitlines(), 1):
            for why in scan_line(line):
                hits.append((str(p.relative_to(root)), i, why, line.strip()[:120]))
    return hits


def selftest() -> int:
    ok = True
    cases = [
        ('/* 双写：Prov*/Diag* 基本不重叠 */', True, '提前闭合（真实事故形态）'),
        ('/* 双写：Prov 与 Diag 前缀基本不重叠 */', False, '正常中文注释'),
        ('/* a /* b */', True, '嵌套 /*'),
        ('int x = 1; /* ok */', False, '正常英文注释'),
    ]
    for text, want, why in cases:
        got = bool(scan_line(text))
        if got != want:
            print('FAIL %s：期望 %s 实得 %s | %s' % (why, want, got, text))
            ok = False
    print('RESULT:', 'PASS' if ok else 'FAIL')
    return 0 if ok else 1


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument('--selftest', action='store_true')
    a = ap.parse_args()
    if a.selftest:
        return selftest()
    hits = scan_tree(ROOT)
    if hits:
        print('COMMENT-HAZARDS: FAIL (%d)' % len(hits))
        for f, ln, why, txt in hits[:40]:
            print('  %s:%d  %s | %s' % (f, ln, why, txt))
        return 1
    print('COMMENT-HAZARDS: PASS（0 处）')
    return 0


if __name__ == '__main__':
    sys.exit(main())
#!/usr/bin/env python3
# -*- coding: utf-8 -*-
# 按**驱动构建**统计开机成功率——因为“开不了机”本身是这台装置的一种观测结果。
#
# 起因（2026-12-11 10:15）：49 轮按驱动尺寸分组后发现，带库侧插桩的构建(701,824 B) 20/24 能开机，
# 而其它所有构建 24/24 全好。在那之前我把两次失败判给了某一行代码（二分），结论是错的。
#
# 用法：python tools/boot_rate.py [轮次根目录]
#   判据：报告里有 >100 个 REG_DWORD 才算“客机开机了”；0 键 = 启动阶段就死了。
#   注意：报告没写完（缺 “round ... end”）的轮次不计入任何一边。

import os
import re
import sys


def main(argv):
    root = argv[1] if len(argv) > 1 else r'F:\Workspace\_t1tmp'
    rows = []
    notrun = []
    for name in sorted(os.listdir(root)):
        if not re.match(r'^wr\d+$', name):
            continue
        fp = os.path.join(root, name, 'report.txt')
        if not os.path.exists(fp):
            continue
        text = open(fp, encoding='utf-8', errors='replace').read()
        # ★2026-12-11：**“从没跑”不是“没开机”**。判据：报告里必须有 killed at（说明脚本真的跑到了收尾）。
        #   起因：runner 吞掉的轮次也留了 0 键报告，被计入失败 ⇒ 把 16% 抬成了 33%。
        if 'killed at' not in text:
            notrun.append(name)
            continue
        if not re.search(r'round \S+ end', text):
            continue          # 没跑完，不参与统计
        keys = len(re.findall('REG_DWORD', text))
        m = re.search(r'install stfs\\stfs\.sys (\d+) B', text)
        drv = m.group(1) if m else '?'
        rows.append((name, drv, keys > 100))
    if not rows:
        print('no completed rounds')
        return 1
    by = {}
    for _, drv, ok in rows:
        b = by.setdefault(drv, [0, 0])
        b[0 if ok else 1] += 1
    print('%-10s %6s %6s %8s' % ('driver', 'ok', 'bad', 'bad%'))
    for drv in sorted(by, key=lambda d: -sum(by[d])):
        ok, bad = by[drv]
        tot = ok + bad
        print('%-10s %6d %6d %7.0f%%' % (drv, ok, bad, 100.0 * bad / tot if tot else 0))
    if notrun:
        print('NOT-RUN (never executed, excluded): ' + ' '.join(notrun))
    bad = [r for r in rows if not r[2]]
    if bad:
        print('failed rounds:', ' '.join('%s(%s)' % (r[0], r[1]) for r in bad))
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))

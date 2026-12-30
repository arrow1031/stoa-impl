#!/usr/bin/env python3
# -*- coding: utf-8 -*-
# 把一轮 round_once.ps1 的 report.txt 解析成「挂载 churn 归因表」。
#
# 为什么需要：churn 只在约 32% 的启动出现（2026-12-11 实测 7/22），一旦出现要立刻能读全。
# 用法：python tools/churn_report.py F:/Workspace/_t1tmp/wrNN/report.txt
#
# 判读顺序（2026-12-11 一整夜的教训，别跳步）：
#   1) StLibDbg 必须 =1，否则站点桶没编进 30 层 ⇒ 本轮站点读数作废；
#   2) 键数 >100 才算客机开机（0 键 = 启动即死，不是挂载失败）；
#   3) MountEnterN 才是前提：<=3 = 干净轮（没有 churn，别当修好了）；
#   4) IoWriteBytes 与站点桶对照：站点全 0 而字节很大 ⇒ 写不经 st_sector_write_core；
#   5) Wsz* 直方图先把尺寸钉死，再谈调用者。

import re
import sys


def parse(text):
    vals = {}
    pat = r'\|?\s*([A-Za-z][A-Za-z0-9_]*)\s+REG_DWORD\s+(0x[0-9a-fA-F]+)'
    for m in re.finditer(pat, text):
        vals.setdefault(m.group(1), int(m.group(2), 16))
    return vals


# ★2026-12-11（Lead）：**转储残缺检查**。
#   起因：wr84 采集清单 101 项只存在 51 项、wr93 只存在 34 项；
#   而我此前多次把“这个键不在报告里”当成“它的值是 0”——那是错误判读。
#   现在：只要清单显示有缺失，就在输出顶部写明，并把缺失键的名字列出来（不猜值）。
def dump_gaps(text):
    import re
    m = re.search(r'采集清单[:：]\s*(\d+)\s*项.*?存在\s*(\d+)\s*项.*?缺失\s*(\d+)\s*项\s*\[([^\]]*)\]', text)
    if not m:
        return None
    total, have, missing = int(m.group(1)), int(m.group(2)), m.group(4)
    return total, have, [x.strip() for x in missing.split(',') if x.strip()]

def main(argv):
    if len(argv) < 2:
        print('usage: churn_report.py <report.txt>')
        return 2
    text = open(argv[1], encoding='utf-8', errors='replace').read()
    _g = dump_gaps(text)
    if _g:
        print(f'DUMP-INCOMPLETE: {_g[1]}/{_g[0]} keys present, {len(_g[2])} missing')
        print('  => keys NOT in this report are UNPUBLISHED, not zero:', ', '.join(_g[2][:8]), '...' if len(_g[2])>8 else '')
    text = open(argv[1], encoding='utf-8', errors='replace').read()
    # ★完整性闸门：报告没写完（convert 还在跑）时，键数必然是 0 ——
    #   那**不能**判成“没开机”。本脚本第一版就踩过这个坑（2026-12-11 07:57 wr40）。
    round_complete = bool(re.search(r'round \S+ end', text))
    if not round_complete:
        print('ROUND INCOMPLETE: report has no "round ... end" marker (convert still running?)')
        print('=> do NOT interpret any counter from this file')
        return 3
    v = parse(text)
    keys = len(re.findall('REG_DWORD', text))
    mb = re.search(r'medium before sha256=(\w+)', text)
    ma = re.search(r'medium after sha256=(\w+)', text)
    same = bool(mb and ma and mb.group(1) == ma.group(1))

    print('keys=%d  medium_unchanged=%s' % (keys, same))
    if keys <= 100:
        print('=> guest did NOT boot (not a mount failure): check the driver first')
        return 1
    lib_dbg = v.get('StLibDbg')
    note = 'library instrumentation LIVE' if lib_dbg == 1 else 'site readings INVALID'
    print('StLibDbg=%s  (%s)' % (lib_dbg, note))
    # ★物理闸门（2026-12-11）：若由计数推出的设备带宽超过介质上限，说明计数器坏了/回绕了。
    #   这不是“很快”，是“不可能”——wr42/wr51/wr55 都因此被判为回绕（IoWaitNsTotal 截 32 位）。
    _wt_ns = v.get('IoWaitNsTotal')
    _wt_us = v.get('IoWaitUsTotal')
    if _wt_us is not None:
        _wait_s = _wt_us / 1e6
    elif _wt_ns is not None:
        _wait_s = _wt_ns / 1e9
    else:
        _wait_s = 0.0
    _ops0 = v.get('IoWriteOps') or 0
    if _wait_s > 0 and _ops0:
        _mbps = (v.get('IoWriteBytes') or 0) / _wait_s / 1e6
        if _mbps > 90.0:
            print('PHYSICALLY IMPOSSIBLE: implied %.0f MB/s exceeds medium ceiling (90)' % _mbps)
            print('=> counter wrapped or broken (IoWaitNsTotal is 32-bit ns; >4.295 s wraps); do NOT interpret')
            return 4
    n = v.get('MountEnterN')
    dev = v.get('IoWriteBytes', 0) / 1048576.0
    ops = v.get('IoWriteOps', 0)
    print('MountEnterN=%s  IoWriteOps=%s  IoWriteBytes=%.2f MiB' % (n, ops, dev))
    if n is not None and n <= 3:
        print('=> clean round: no churn (cannot prove anything is fixed)')
    else:
        per = dev * 1024.0 / max(n or 1, 1)
        print('=> churn round: %s attempts, %.0f KiB per attempt' % (n, per))
    names = ['RANGE_REPAIR', 'CLUSTER_SPAN', 'CLUSTER_HEADED', 'CLUSTER_INIT',
             'RUN_HEADED', 'SLOT_PERSIST', 'BITMAP_HEADER', 'REPAIR_WRITE', 'SITE_LESS']
    any_site = False
    for i, nm in enumerate(names):
        c = v.get('WbSite%dN' % i, 0)
        b = v.get('WbSite%dB' % i, 0)
        if c or b:
            print('  site%d %-15s calls=%s ~%s MiB' % (i, nm, c, b))
            any_site = True
    if dev * 1048576 < 1 and not any_site:
        # 干净轮：几乎没有设备写 ⇒ 站点全 0 是**正常**的，不构成任何结论（今晚踩过这个坑）
        print('  no-write round: sites are empty because there were no writes (not a bypass)')
    elif not any_site:
        print('  all sites 0 => these writes bypass st_sector_write_core')
    labels = ['<4KiB', '4-16KiB', '16-64KiB', '64-128KiB', '>=128KiB']
    for i, lab in enumerate(labels):
        c = v.get('Wsz%d' % i)
        m = v.get('Wsz%dM' % i)
        if c is not None:
            print('  bucket%d %-10s calls=%s ~%s MiB' % (i, lab, c, m or 0))
    return 0




def ab(paths):
    # 多轮汇总：按 DiagBatchOn 分成两臂，打印“逐次设备写延迟”对照。
    #   churn 只在约 32% 的启动出现，单轮不能定论；这里把多轮摆在一起看中位。
    rows = []
    for fp in paths:
        text = open(fp, encoding='utf-8', errors='replace').read()
        if not re.search(r'round \S+ end', text):
            print('skip (incomplete): %s' % fp)
            continue
        v = parse(text)
        ops = v.get('IoWriteOps') or 0
        byt = v.get('IoWriteBytes') or 0
        wait = (v.get('IoWaitUsTotal') or 0) * 1000 or (v.get('IoWaitNsTotal') or 0)
        if ops == 0 or byt < 1048576:
            continue
        rows.append((os.path.basename(os.path.dirname(fp)), v.get('DiagBatchOn', -1),
                     ops, byt / 1048576.0, (wait / 1000.0) / ops))
    if not rows:
        print('no churn rounds in the given files')
        return 1
    for arm in (0, 1):
        sel = [r for r in rows if r[1] == arm]
        if not sel:
            continue
        per = sorted(r[4] for r in sel)
        med = per[len(per) // 2]
        print('batch=%d  n=%d  median=%.0f us  min=%.0f  max=%.0f' % (arm, len(sel), med, per[0], per[-1]))
        for r in sel:
            print('   %-8s ops=%4d %6.1f MiB  %6.0f us/op' % (r[0], r[2], r[3], r[4]))
    print('CEILING pill for 113 KiB/op = 1650 us')
    return 0

if __name__ == '__main__':
    if len(sys.argv) > 2:
        import os  # noqa: F401
        sys.exit(ab(sys.argv[1:]))
    sys.exit(main(sys.argv))

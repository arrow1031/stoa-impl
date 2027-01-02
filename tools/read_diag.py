#!/usr/bin/env python3
# read_diag.py — 读客机上传回来的 diag.txt（reg query 输出），把关键项打印成表。
# 2026-12-11 Lead：为什么会需要它——注册表键在客机被硬杀时只落一部分 hive，
#   所以改成“客机活着时自己 reg query 并上传”（见 tools/bake_guest_upload.ps1）。
#   这个脚本只做一件事：把那份输出读成人能看的表，并把“缺键”和“值为0”分开。
import sys, os, re

DEF = r'F:\Workspace\_t1tmp\hostsrv\up\diag.txt'
KEYS = ['DrvBootSeen', 'DrvFileLogRead', 'DrvFileLogFailRc',
        'FsdCreateEnterN', 'CrVolOpen', 'CrOpen', 'Mounted', 'MountEnterN',
        'CreateEnterN', 'DirCtlN', 'RwDirectOpenTried', 'RwInitTables']

def main():
    path = sys.argv[1] if len(sys.argv) > 1 else DEF
    if not os.path.isfile(path):
        print('MISSING: %s' % path)
        print('（先让 runner 跑完一轮、或触发一次开机；客机会自己在快照循环里上传）')
        return 2
    raw = open(path, 'rb').read()
    # 客机可能给 UTF-16LE（PowerShell 重定向）或 GBK/UTF-8；都试一遍
    text = None
    for enc in ('utf-16', 'utf-8', 'gbk'):
        try:
            t = raw.decode(enc)
            if 'REG_' in t or 'StFSDiag' in t or '错误' in t:
                text = t; break
        except Exception:
            pass
    if text is None:
        text = raw.decode('utf-8', 'replace')
    if '无效语法' in text or 'ERROR' in text.upper():
        print('!! diag.txt 里是命令错误，不是数据：')
        print(text.strip()[:300])
        print('   ⇒ 检查 bake 进去的 reg query 行；反斜杠必须是单个。')
        return 3
    print('=== %s (%d B) ===' % (path, len(raw)))
    found = {}
    for line in text.splitlines():
        m = re.match(r'\s+(\w+)\s+REG_\w+\s+(\S+)', line)
        if m:
            found[m.group(1)] = m.group(2)
    if not found:
        print('（没解析出 REG_* 行；原始前 20 行）')
        print('\n'.join(text.splitlines()[:20]))
        return 1
    print('%-22s %s' % ('key', 'value'))
    for k in KEYS:
        v = found.get(k)
        if v is None:
            print('%-22s %s' % (k, 'MISSING（没发布，不等于 0）'))
        else:
            try:
                print('%-22s %s  (0x%s)' % (k, int(v, 16), v[2:]))
            except Exception:
                print('%-22s %s' % (k, v))
    extra = [k for k in found if k not in KEYS]
    if extra:
        print('\n其余键 %d 个: %s' % (len(extra), ', '.join(sorted(extra)[:20])))
    return 0

if __name__ == '__main__':
    sys.exit(main())
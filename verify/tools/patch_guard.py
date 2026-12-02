
# -*- coding: utf-8 -*-
"""patch_guard.py -- 补丁落地的闸门（规矩的载体，不是一次性脚本）。

起因（2026-12-01）: 本会话里连续三次按字符串锚点打补丁失败——
  ① 锚点早于被引用定义（g_dev_not_ours_n 在 :570，STFS_WIN_DEV 在 :3715）=> 编译不过；
  ② 锚点文本与实际不符（前缀匹配命中了另一处 / 文本已被前一次补丁改掉）=> 断言失败；
  ③ 初始化锚点靠猜（没先读 DriverEntry 的真实文本）=> 补丁写不进去。
现在改成闸门：**插入前先校验位置关系与唯一性；没读过区域就不许写**。不满足就拒绝落地。

三条规矩：
  R1 锚点必须在"它依赖的定义"之后，且必须**整行唯一**；
  R2 写之前必须先 --print-region 读过同一区域（令牌与区域哈希绑定，文件变了令牌即失效）；
  R3 新增函数/字段的补丁，落地后**先编译**再谈行为（本脚本不代劳，但失败即回退写进流程）。

用法：
  python verify/tools/patch_guard.py check --file <c> --anchor "<整行>" --after "<定义整行>"
  python verify/tools/patch_guard.py print-region --file <c> --anchor "<整行>" [--context 12]
  python verify/tools/patch_guard.py verify-read --file <c> --anchor "<整行>"
  python verify/tools/patch_guard.py selftest
退出码：0 = 通过；2 = 位置关系违规；3 = 锚点缺失/歧义；4 = 未读即写/令牌失效。
"""
import argparse, hashlib, json, os, sys, tempfile
from pathlib import Path

_root = Path(__file__).resolve().parent.parent.parent   # 仓根
sys.path.insert(0, str(_root / "verify"))
import _tmpdir   # noqa: E402  —— 临时目录的唯一实现（0700 目录在受限令牌下建不出子文件）

STATE = os.path.join(tempfile.gettempdir(), 'patch_guard_state.json')

def _lines(path):
    with open(path, 'rb') as f:
        return f.read().decode('utf-8', 'replace').replace('\r\n', '\n').split('\n')

def _hits(L, text):
    return [i + 1 for i, s in enumerate(L) if s.strip() == text.strip()]

def _region_sha(L, anchor_line, context=12):
    lo = max(0, anchor_line - 1 - context)
    hi = min(len(L), anchor_line + context)
    return hashlib.sha256('\n'.join(L[lo:hi]).encode('utf-8')).hexdigest()

def cmd_check(a):
    L = _lines(a.file)
    ah, dh = _hits(L, a.anchor), _hits(L, a.after)
    if len(ah) != 1:
        print('AMBIGUOUS/MISSING anchor: %d hits' % len(ah)); return 3
    if len(dh) < 1:
        print('MISSING definition'); return 3
    if ah[0] <= dh[0]:
        print('ORDER VIOLATION: anchor@%d <= definition@%d' % (ah[0], dh[0])); return 2
    print('OK: anchor@%d > definition@%d' % (ah[0], dh[0])); return 0

def cmd_print(a):
    L = _lines(a.file)
    ah = _hits(L, a.anchor)
    if len(ah) != 1:
        print('AMBIGUOUS/MISSING anchor: %d hits' % len(ah)); return 3
    lo = max(0, ah[0] - 1 - a.context); hi = min(len(L), ah[0] + a.context)
    for i in range(lo, hi):
        print('%d: %s' % (i + 1, L[i]))
    st = {}
    if os.path.exists(STATE):
        st = json.load(open(STATE, encoding='utf-8'))
    st[os.path.abspath(a.file) + '|' + a.anchor] = {'sha': _region_sha(L, ah[0], a.context),
                                                   'context': a.context}
    json.dump(st, open(STATE, 'w', encoding='utf-8'))
    print('-- region read; token stored (apply is now permitted for this exact region) --')
    return 0

def cmd_verify(a):
    L = _lines(a.file)
    ah = _hits(L, a.anchor)
    if len(ah) != 1:
        print('AMBIGUOUS/MISSING anchor: %d hits' % len(ah)); return 3
    key = os.path.abspath(a.file) + '|' + a.anchor
    st = json.load(open(STATE, encoding='utf-8')) if os.path.exists(STATE) else {}
    if key not in st:
        print('READ REQUIRED: run print-region first'); return 4
    ent = st[key]
    if ent.get('sha') != _region_sha(L, ah[0], ent.get('context', 12)):
        print('STALE TOKEN: region changed since it was read'); return 4
    print('OK: region was read and is unchanged'); return 0

def cmd_selftest(_a):
    fails = []
    def expect(name, got, want):
        ok = (got == want)
        print(('PASS ' if ok else 'FAIL ') + name + ' (got %d want %d)' % (got, want))
        if not ok: fails.append(name)

    d = str(_tmpdir.mk_tmpdir('pg_'))
    fx = os.path.join(d, 'fx.c')
    open(fx, 'w', encoding='utf-8', newline='\n').write(
        'typedef struct S { int a; } S;\n'
        'static int early = 0;\n'
        'static int late_a = 0;\n'
        'static int dup = 0;\n'
        'static int dup = 0;\n'
        'static int last = 0;\n')
    class A: pass
    a = A(); a.file = fx
    a.anchor = 'typedef struct S { int a; } S;'      # line 1
    a.after = 'static int late_a = 0;'                 # line 3  => anchor is BEFORE it
    expect('anchor before definition => exit 2', cmd_check(a), 2)
    a.anchor = 'static int last = 0;'
    expect('anchor after definition => exit 0', cmd_check(a), 0)
    a.anchor = 'static int dup = 0;'
    expect('ambiguous anchor => exit 3', cmd_check(a), 3)
    a.anchor = 'static int nope = 0;'
    expect('missing anchor => exit 3', cmd_check(a), 3)
    a.anchor = 'static int last = 0;'; a.context = 2
    expect('print-region => exit 0', cmd_print(a), 0)
    expect('verify-read after read => exit 0', cmd_verify(a), 0)
    open(fx, 'a', encoding='utf-8', newline='\n').write('static int extra = 0;\n')
    expect('stale token after file change => exit 4', cmd_verify(a), 4)
    print('SUMMARY fails=%d' % len(fails))
    return 1 if fails else 0

def main():
    ap = argparse.ArgumentParser()
    sub = ap.add_subparsers(dest='cmd', required=True)
    c = sub.add_parser('check'); c.add_argument('--file', required=True); c.add_argument('--anchor', required=True); c.add_argument('--after', required=True)
    p = sub.add_parser('print-region'); p.add_argument('--file', required=True); p.add_argument('--anchor', required=True); p.add_argument('--context', type=int, default=12)
    v = sub.add_parser('verify-read'); v.add_argument('--file', required=True); v.add_argument('--anchor', required=True)
    sub.add_parser('selftest')
    a = ap.parse_args()
    return {'check': cmd_check, 'print-region': cmd_print, 'verify-read': cmd_verify, 'selftest': cmd_selftest}[a.cmd](a)

if __name__ == '__main__':
    sys.exit(main())

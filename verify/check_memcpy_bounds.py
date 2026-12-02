#!/usr/bin/env python3
# -*- coding: utf-8 -*-
'''check_memcpy_bounds.py — memcpy 边界机械检查

判据
----
对每个 memcpy(dst, src, len) 调用点：
  1. len 里出现 sizeof        ⇒ 豁免（memcpy(a, b, sizeof(a)) 是合法形态，永远不判）；
  2. len 里出现全大写宏（>=4 字符）或纯数字字面量 ⇒ 豁免（编译期定长，脱离数据流）；
  3. dst 里没有任何一个标识符是本文件里声明过的定长数组 ⇒ 不管（不属于这一类）；
  4. 其余 = **需判据**：memcpy 之前 8 行内、与比较运算同处一行的语句必须**同时**出现
     「判据变量」与「界」：
       · 判据变量 = len 表达式里**第一个非字面量变量**（剥掉 C 类型转换后取）：
             (size_t)plen  ⇒ plen        n * 2  ⇒ n        MIN(a, b)  ⇒ a
       · 界 = 该数组的 sizeof(...)（且 sizeof 里出现数组名），或它的容量宏名。

为什么不再用「token 交集」（上一版的错法，留档）
----------------------------------------------
上一版是 toks & set(tokens(W))：len 表达式里**任意**一个标识符与比较行共有就算过。
两个方向都坏：
  · 松： (size_t)len 里的 size_t 会与比较行里的 (uint32_t) 之类误配；
  · 严：**真发生过**的假红 —— 词边界转义被写成了**两个 0x08 退格控制字节**，
        模式变成 0x08+dbuf+0x08，永不可能匹配；于是判据明明在 file.c:5098
        也被判红，而 cat / 终端会把 0x08 吃掉，肉眼看不出源文件里有控制字符。
本版**不再使用**词边界转义字符，改用显式的
    (?<![A-Za-z0-9_]) NAME (?![A-Za-z0-9_])
构造整词匹配；并在入口自检"本脚本源码不含控制字节"，防同类事故重现。

覆盖口径（诚实边界，别让人以为"全都判了"）
------------------------------------------
  · 注释先剥离（复用 verify/stfs_pkg.py 的 strip_c_comments，不自建第二份）；
  · 调用点按**括号配平**提取 ⇒ 跨行调用也在覆盖内（上一版只认单行，40 包漏了 8 处真调用）；
  · 但 #define 里的宏体（不以分号结尾）**不判**，计入"未判"；
  · 判据与界必须在**同一物理行**上 —— 跨行写法的比较式会判红，留给人工复核（宁可红给人看，
    不要用模糊窗口把真红吞掉）。

用法
----
    python verify/check_memcpy_bounds.py                       # 扫全仓（默认排除 test/tools/build）
    STFS_SCAN_ROOT=$PWD/40-元数据引擎 python verify/check_memcpy_bounds.py
    python verify/check_memcpy_bounds.py --include-tests       # 把测试代码也纳入（不阻塞产品门禁）
    python verify/check_memcpy_bounds.py --include-tools
    python verify/check_memcpy_bounds.py --verbose             # 逐条打印已判定的调用点
    python verify/check_memcpy_bounds.py --selfcheck           # 只做控制字节自检

报告口径
--------
    脚本覆盖 X 处 / 人工复核 Y 处 / 排除 Z 个测试与工具文件
'''
import argparse
import bisect
import os
import pathlib
import re
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
try:
    from stfs_pkg import strip_c_comments          # 复用：注释剥离的唯一实现点
except Exception as _e:                            # fail-closed：绝不自建第二份
    sys.stderr.write('check_memcpy_bounds: 无法从 verify/stfs_pkg.py 取 strip_c_comments（%s）\n' % _e)
    sys.exit(2)

#: 永远排除 / 可按开关纳入的目录名
ALWAYS_EXCL = ('build',)
OPT_EXCL = ('test', 'tools')

# 类型转换前缀：剥掉后才能拿到"真正的变量"（(size_t)plen ⇒ plen）
CAST = re.compile(r'[(][ \t]*(?:size_t|ssize_t|u?int[0-9]+_t|int|unsigned|signed|char|'
                  r'short|long|void|float|double|stfs_[a-z0-9_]+_t)[ \t]*[*]*[ \t]*[)]')
#: dst 的"最左主表达式"链（`ws->dbuf` / `ctx->a.b` / `buf`）—— 目的对象是它，不是右边的偏移量
CHAIN = re.compile(r'([A-Za-z_][A-Za-z0-9_]*)((?:[ \t]*(?:->|[.])[ \t]*[A-Za-z_][A-Za-z0-9_]*)*)')
COMP = re.compile(r'(?:->|[.])[ \t]*([A-Za-z_][A-Za-z0-9_]*)')
IDENT = re.compile(r'[A-Za-z_][A-Za-z0-9_]*')
#: 定长数组**声明**（必须带类型词）：`uint8_t buf[512]` / `static uint8_t g[65536]` /
#: `unsigned char raw[STFS_X]`。
#: 为什么必须带类型词：上一版只认 `name[CAP]`，于是**下标表达式** `img[STFS_META_OBJECT_HEAD_BYTES]`
#: 被当成"声明了一个 72 字节的 img" ⇒ 全仓同名变量互相串味，制造一整片假红。
DECL = re.compile(r'(?:^|[^A-Za-z0-9_.>])([A-Za-z_][A-Za-z0-9_]*)[ \t]+'
                  r'(?:[A-Za-z_][A-Za-z0-9_]*[ \t]+)?[*]*[ \t]*'
                  r'([A-Za-z_][A-Za-z0-9_]*)[ \t]*\[[ \t]*([A-Z][A-Z0-9_]{2,}|[0-9]+)[ \t]*\]')
#: 不能当类型词的关键字（否则 `return x[3]` 会被登记成"x 是 3 元数组"）
DECL_KW = frozenset(('if', 'else', 'while', 'for', 'return', 'switch', 'case', 'do',
                     'sizeof', 'goto', 'typedef', 'struct', 'union', 'enum', 'break',
                     'continue', 'static_cast'))
CMP = re.compile(r'<=|>=|!=|==|<|>')
MACRO = re.compile(r'[A-Z][A-Z0-9_]{3,}')
PURE_NUM = re.compile(r'[0-9]+[uUlL]*$')
SIZEOF = re.compile(r'sizeof[ \t]*[(]([^)]*)[)]')
CALL_HEAD = re.compile(r'memcpy[ \t]*[(]')
WS = ' \t\r\n'

#: 不是变量的记号（类型名 / 关键字）：选判据变量时跳过
NOT_VAR = frozenset((
    'sizeof', 'unsigned', 'signed', 'int', 'char', 'long', 'short', 'const', 'void',
    'size_t', 'ssize_t', 'float', 'double', 'if', 'else', 'return', 'true', 'false',
))


def word_re(name):
    """整词匹配：不用词边界转义字符（那是上次 0x08 事故的来源）。"""
    return '(?<![A-Za-z0-9_])' + re.escape(name) + '(?![A-Za-z0-9_])'


def mentions(text, name):
    return re.search(word_re(name), text) is not None


def guard_var(expr):
    """len 表达式里第一个非字面量**变量**；没有则返回 None（= 编译期定长）。

    取"最左主表达式链的最后一节"： (size_t)plen ⇒ plen ； n * 2 ⇒ n ；
    MIN(a, b) ⇒ a ； entry->size_bytes ⇒ size_bytes（**不是** entry）。
    为什么要取链尾而不是链头：比较行里出现的是成员名（size_bytes），
    取结构体名（entry）会漏判 —— 那正是 B0/test 那处假红的成因。
    """
    s = CAST.sub(' ', expr)
    for m in CHAIN.finditer(s):
        comps = [m.group(1)] + COMP.findall(m.group(2))
        head = comps[0]
        if head in NOT_VAR or head.isupper():
            continue
        return comps[-1]
    return None


def split_args(s):
    out, depth, cur = [], 0, []
    for ch in s:
        if ch == '(':
            depth += 1
        elif ch == ')':
            depth -= 1
        if ch == ',' and depth == 0:
            out.append(''.join(cur))
            cur = []
        else:
            cur.append(ch)
    out.append(''.join(cur))
    return out


def collect_caps(text):
    caps = {}
    for line in text.splitlines():
        for m in DECL.finditer(line):
            if m.group(1) in DECL_KW:
                continue
            lst = caps.setdefault(m.group(2), [])
            if m.group(3) not in lst:
                lst.append(m.group(3))
    return caps


def dst_base(dst, caps):
    """dst 的**目的对象**名；只有它本身是本文件声明过的定长数组才返回。

    为什么不用"dst 里任意一个在 caps 里的标识符"：`memcpy(old_payload + HEAD + (size_t)p, ...)`
    的偏移量 p 可能恰好在别处有 `p[N]` 声明 ⇒ 会把偏移量当目的对象，判据变量与界全错。
    目的对象只能是**最左主表达式**（剥掉前导 & * 与类型转换后取链，链尾是成员名）。
    """
    s = dst.strip()
    for _ in range(8):
        m = CAST.match(s)
        if not m:
            break
        s = s[m.end():].lstrip()
    s = s.lstrip('&* \t')
    m = CHAIN.match(s)
    if not m:
        return None
    base = ([m.group(1)] + COMP.findall(m.group(2)))[-1]
    return base if base in caps else None


def has_bound(W, base, caps):
    """这一行里有没有"相对 dst 的界"：sizeof(<含 base>) 或该数组的容量宏名。"""
    m = SIZEOF.search(W)
    if m and mentions(m.group(1), base):
        return True
    for c in caps[base]:
        if mentions(W, c):
            return True
    return False


def scan_text(text, stats, win_before=8):
    caps = collect_caps(text)
    starts = [0]
    for i, ch in enumerate(text):
        if ch == chr(10):
            starts.append(i + 1)
    lines = text.splitlines()
    stats['files_scanned'] += 1
    out = []

    def lineno(off):
        return bisect.bisect_right(starts, off)

    for m in CALL_HEAD.finditer(text):
        i = m.end()
        depth, j = 1, i
        while j < len(text) and depth:
            ch = text[j]
            if ch == '(':
                depth += 1
            elif ch == ')':
                depth -= 1
            j += 1
        if depth:
            stats['skip_malformed'] += 1
            continue
        k = j
        while k < len(text) and text[k] in WS:
            k += 1
        stats['occurrences'] += 1
        if k >= len(text) or text[k] != ';':        # 宏体 / 非完整语句
            stats['skip_macro_body'] += 1
            continue
        args = split_args(text[i:j - 1])
        if len(args) != 3:
            stats['skip_shape'] += 1
            continue
        stats['calls'] += 1
        dst = args[0].strip()
        lexpr = args[2].strip()
        flat = ' '.join(lexpr.split())
        if 'sizeof' in flat:
            stats['skip_sizeof'] += 1
            continue
        if MACRO.search(flat) or PURE_NUM.match(flat):
            stats['skip_const'] += 1
            continue
        base = dst_base(dst, caps)
        if base is None:
            stats['skip_notlocal'] += 1
            continue
        gv = guard_var(flat)
        if gv is None:
            stats['skip_const'] += 1
            continue
        stats['judged'] += 1
        ln = lineno(m.start())
        # 函数起点：往上找到上一条"顶格 }"（上一个函数的结尾）。判据范围不出**本函数**。
        fstart = 1
        for k in range(ln - 1, 0, -1):
            if lines[k - 1].startswith('}'):
                fstart = k + 1
                break
        # 三段按优先级判（顺序即理由）：
        #   ① 强判据（比的是 dst 自身的 sizeof / 容量宏）在 8 行窗口内 —— 最典型；
        #   ② 强判据在**本函数内更靠前**的位置 —— 入口处的先决条件与"紧贴调用点"同样有约束力，
        #      且仍然是"本函数本地"，不做跨函数/跨文件的"上游一定安全"推理；
        #   ③ 弱判据（比的是别的上界，如参数 buf_len）**只认 8 行窗口** ——
        #      弱判据一旦放宽到整函数，就会把真红吞掉（同一个变量在别处被比过 ≠ 这里安全）。
        win = range(max(1, ln - win_before), ln + 1)
        ok = False
        kind = ''
        hit = 0
        for r in win:
            W = lines[r - 1]
            if CMP.search(W) and mentions(W, gv) and has_bound(W, base, caps):
                ok, kind, hit = True, 'STRONG', r
                break
        if not ok:
            for r in range(fstart, max(1, ln - win_before)):
                W = lines[r - 1]
                if CMP.search(W) and mentions(W, gv) and has_bound(W, base, caps):
                    ok, kind, hit = True, 'STRONG+%d' % (ln - r), r
                    break
        if not ok:
            for r in win:
                W = lines[r - 1]
                if CMP.search(W) and mentions(W, gv):
                    ok, kind, hit = True, 'WEAK+%d' % (ln - r), r
                    break
        if ok:
            if kind.startswith('STRONG'):
                stats['guarded_strong'] += 1
            else:
                stats['guarded_weak'] += 1
            stats.setdefault('guard_lines', []).append((ln, hit, kind, gv))
        else:
            out.append((ln, dst, caps[base][0], flat[:60], gv))
    return out


def main():
    ap = argparse.ArgumentParser(add_help=True)
    ap.add_argument('--root', default=None, help='扫描根（默认 STFS_SCAN_ROOT 或本脚本上游目录）')
    ap.add_argument('--include-tests', action='store_true', help='把 test/ 下的代码也纳入扫描')
    ap.add_argument('--include-tools', action='store_true', help='把 tools/ 下的代码也纳入扫描')
    ap.add_argument('--verbose', action='store_true', help='逐条打印已判定的调用点')
    ap.add_argument('--selfcheck', action='store_true',
                    help='只做自检：本脚本源码不得含 0x00-0x08 控制字节（0x08 事故回归）')
    a = ap.parse_args()

    me = pathlib.Path(__file__).read_bytes()
    ctrl = sorted({b for b in me if b < 9})
    if ctrl:
        print('MEMCPY-BOUNDS: FAIL (自检：本脚本含控制字节 %s —— 上次 0x08 事故会重现)'
              % [hex(b) for b in ctrl])
        return 1
    if a.selfcheck:
        print('MEMCPY-BOUNDS: PASS (自检：源码无控制字节)')
        return 0

    root = pathlib.Path(a.root or os.environ.get('STFS_SCAN_ROOT')
                        or pathlib.Path(__file__).resolve().parent.parent).resolve()
    stats = dict(files_scanned=0, occurrences=0, calls=0, judged=0,
                 guarded_strong=0, guarded_weak=0,
                 skip_sizeof=0, skip_const=0, skip_notlocal=0, skip_macro_body=0,
                 skip_shape=0, skip_malformed=0, unreadable=0)
    excl = 0
    excl_kind = {}
    bad = []
    for p in sorted(root.rglob('*.c')):
        try:
            dirs = p.relative_to(root).parts[:-1]
        except ValueError:
            dirs = p.parts[:-1]
        skipped = None
        for d in dirs:
            if d in ALWAYS_EXCL:
                skipped = d
                break
            if d == 'test' and not a.include_tests:
                skipped = d
                break
            if d == 'tools' and not a.include_tools:
                skipped = d
                break
        if skipped:
            excl += 1
            excl_kind[skipped] = excl_kind.get(skipped, 0) + 1
            continue
        try:
            raw = p.read_text(encoding='utf-8', errors='replace')
        except Exception:
            stats['unreadable'] += 1
            continue
        try:
            rel = p.relative_to(root).as_posix()
        except ValueError:
            rel = p.as_posix()
        for ln, dst, cap, expr, gv in scan_text(strip_c_comments(raw), stats):
            bad.append((rel, ln, dst, cap, expr, gv))

    print('MEMCPY-BOUNDS: %s (%d)' % ('PASS' if not bad else 'FAIL', len(bad)))
    print('  口径：脚本覆盖 %d 处 / 人工复核 %d 处 / 排除 %d 个测试与工具文件'
          % (stats['calls'], len(bad), excl))
    print('        扫描 *.c 文件 %d 个；memcpy 调用点 %d 处（含跨行）；'
          '其中需判据 %d 处、已有判据 %d 处（强 %d / 弱 %d）'
          % (stats['files_scanned'], stats['calls'], stats['judged'],
             stats['guarded_strong'] + stats['guarded_weak'],
             stats['guarded_strong'], stats['guarded_weak']))
    print('        豁免：len 含 sizeof %d 处 / len 为编译期常量 %d 处 / dst 非本地定长数组 %d 处'
          % (stats['skip_sizeof'], stats['skip_const'], stats['skip_notlocal']))
    print('        未判：宏体（无分号）%d 处 / 实参个数非 3 %d 处 / 括号不闭合 %d 处'
          % (stats['skip_macro_body'], stats['skip_shape'], stats['skip_malformed']))
    if excl:
        print('        排除明细：%s（--include-tests / --include-tools 可纳入）'
              % ', '.join('%s=%d' % (k, v) for k, v in sorted(excl_kind.items())))
    if stats['unreadable']:
        print('        读失败 %d 个文件（编码/权限）' % stats['unreadable'])
    if a.verbose:
        for ln, r, kind, gv in stats.get('guard_lines', []):
            print('  %-6s memcpy@line %d  判据变量=%s  比较行 %d' % (kind, ln, gv, r))
    for rel, ln, dst, cap, expr, gv in bad[:60]:
        print('  %s:%d dst=%s cap=%s 判据变量=%s len=%s' % (rel, ln, dst, cap, gv, expr))
    if len(bad) > 60:
        print('  … 另有 %d 处未列出' % (len(bad) - 60))
    return 0 if not bad else 1


if __name__ == '__main__':
    sys.exit(main())

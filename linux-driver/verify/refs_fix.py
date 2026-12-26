#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""把 Markdown 里的裸 file:line 换成「文件 + 符号名」（B4 引用口径）。

口径（Lead 2026-11-11 裁定）：
  · 只改**叙述性引用**；围栏代码块里的行号是原文，**不动**。
  · 符号名必须**从源码现场推导**（读被引用文件的那一行，向上/向下找所属函数、结构体成员、标题），
    不许凭记忆写。
  · 写文件前做**归一化校验**：把「旧行去掉引用」与「新行去掉符号短语」逐行比对，
    任何一行对不上就整体中止 —— 保证只动了引用、没顺手改别的字。

用法：
  python3 verify/refs_fix.py <md> --dry
  python3 verify/refs_fix.py <md> --apply
"""
import os
import re
import sys

FENCE = '```'
REF = re.compile(r"((?:[A-Za-z0-9_\-]+/)*[A-Za-z0-9_\-]+\.(?:c|h|md|txt)):(\d+(?:[,\u3001]\d+)*)(?:[-\u2013](\d+))?")
HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, '..', '..'))
WORKSPACE = os.path.abspath(os.path.join(REPO, '..'))


def index_files(roots):
    idx = {}
    for root in roots:
        if not os.path.isdir(root):
            continue
        for dirpath, dirnames, filenames in os.walk(root):
            dirnames[:] = [d for d in dirnames if d not in ('.git', 'node_modules', '__pycache__', 'build')]
            for fn in filenames:
                if fn.endswith(('.c', '.h', '.md', '.txt')):
                    idx.setdefault(fn, os.path.join(dirpath, fn))
    return idx


def read_lines(path):
    try:
        with open(path, encoding='utf-8', errors='replace') as f:
            return f.read().split('\n')
    except OSError:
        return None


def func_at(lines, ln):
    """向上找最近函数定义；找不到就向下找下一个（用于函数头上方的注释行）。"""
    i = min(ln - 1, len(lines) - 1)
    j = i
    while j > 0:
        if lines[j].rstrip() == '{' and lines[j - 1].rstrip().endswith(')'):
            head, k = [], j - 1
            while k >= 0 and len(head) < 6:
                head.insert(0, lines[k].strip())
                if re.match(r'^[A-Za-z_]', lines[k]):
                    break
                k -= 1
            m = re.findall(r'([A-Za-z_][A-Za-z0-9_]*)\s*\(', ' '.join(head))
            if m:
                return m[-1] + '()'
            break
        j -= 1
    # 向下找
    j = i
    while j < len(lines) - 1:
        if lines[j].rstrip() == '{' and lines[j - 1].rstrip().endswith(')'):
            head, k = [], j - 1
            while k >= 0 and len(head) < 6:
                head.insert(0, lines[k].strip())
                if re.match(r'^[A-Za-z_]', lines[k]):
                    break
                k -= 1
            m = re.findall(r'([A-Za-z_][A-Za-z0-9_]*)\s*\(', ' '.join(head))
            if m:
                return m[-1] + '()'
            break
        j += 1
    return None


def _strip_comments(text):
    """把注释换成等长空白（保留行号与列位置），避免注释里的 { } 污染区间判定。"""
    out = []
    i = 0
    n = len(text)
    while i < n:
        if text.startswith('/*', i):
            k = text.find('*/', i + 2)
            k = n if k < 0 else k + 2
            out.append(''.join('\n' if ch == '\n' else ' ' for ch in text[i:k]))
            i = k
        elif text.startswith('//', i):
            k = text.find('\n', i)
            k = n if k < 0 else k
            out.append(' ' * (k - i))
            i = k
        else:
            out.append(text[i])
            i += 1
    return ''.join(out)


def _type_ranges(lines):
    """返回 [(open_idx, close_idx, kind, name)]：用**去注释后**的大括号深度算区间。"""
    code = _strip_comments('\n'.join(lines)).split('\n')
    ranges = []
    stack = []
    for k, s in enumerate(code):
        m = re.match(r'\s*(?:typedef\s+)?(struct|union|enum)\s+([A-Za-z_][A-Za-z0-9_]*)?\s*\{', s)
        opened = s.count('{')
        closed = s.count('}')
        if m and opened > 0:
            stack.append({'line': k, 'kind': m.group(1), 'tag': m.group(2), 'depth': 0})
        if stack:
            top = stack[-1]
            top['depth'] += opened - closed
            if top['depth'] <= 0 and (opened or closed):
                name = top['tag']
                if not name:
                    mm = re.search(r'\}\s*(?:[A-Za-z_][A-Za-z0-9_]*\s+)*([A-Za-z_][A-Za-z0-9_]*)\s*;', s)
                    name = mm.group(1) if mm else None
                if name:
                    ranges.append((top['line'], k, top['kind'], name))
                stack.pop()
    return ranges


def type_at(lines, ln):
    """头文件：**包含该行**的最内层 struct/union/enum（开闭区间判定），再补 .成员名。

    旧版 bug：向上找最近一个 `} NAME;` —— 那是**上一个类型**的收尾。
    """
    idx = ln - 1
    target = lines[idx] if 0 <= idx < len(lines) else ''
    hit = None
    for (o, c, kind, name) in _type_ranges(lines):
        if o <= idx <= c:
            hit = (o, c, kind, name)      # 取最内层：后闭合者优先（ranges 按闭合顺序）
    if hit is None:
        j = idx
        while j >= 0:
            m = re.match(r'\s*#\s*define\s+([A-Za-z_][A-Za-z0-9_]*)', lines[j])
            if m:
                return m.group(1)
            j -= 1
        return None
    kind, name = hit[2], hit[3]
    if kind == 'enum':
        m = re.match(r'\s*([A-Za-z_][A-Za-z0-9_]*)', target)
        if m:
            return name + '.' + m.group(1)
        return name
    m = re.search(r'([A-Za-z_][A-Za-z0-9_]*)\s*(?:\[[^\]]*\])?\s*;', target)
    if m and m.group(1) != name:
        return name + '.' + m.group(1)
    return name

def heading_at(lines, ln):
    """把标题压成短锚：优先用文档自己的编号（§四 / §1.0），否则取标题前 18 字。"""
    i = min(ln - 1, len(lines) - 1)
    while i >= 0:
        s = lines[i].strip()
        if s.startswith('#'):
            s = s.lstrip('#').strip().replace('*', '').replace('`', '')
            m = re.match(r'^([一二三四五六七八九十]+)\u3001', s)
            if m:
                return '\u00a7' + m.group(1)
            m = re.match(r'^(\d+(?:\.\d+)*)', s)
            if m:
                return '\u00a7' + m.group(1)
            for cut in ('\uff1a', ':', '\uff08', '(', '\u2014\u2014'):
                if cut in s:
                    s = s.split(cut)[0]
            s = s.strip()
            return s[:18] if len(s) > 18 else s
        i -= 1
    return '\u6587\u4ef6\u5934'


def resolve(idx, path, ln):
    base = os.path.basename(path)
    full = idx.get(base)
    if not full:
        return None
    lines = read_lines(full)
    if not lines or ln > len(lines):
        return None
    if base.endswith('.txt'):
        raw = lines[ln - 1].strip()
        return '%s 的「%s」行' % (base, raw[:40]) if raw else '%s 的第 %d 行' % (base, ln)
    if base.endswith('.c'):
        sym = func_at(lines, ln) or heading_at(lines, ln)
    elif base.endswith('.h'):
        sym = type_at(lines, ln) or heading_at(lines, ln)
    else:
        sym = heading_at(lines, ln)
    return '%s 的 %s' % (base, sym)


def _sections(lines):
    """头文件里的节横幅：星号 + 编号 + 标题 -> [(行号, 节标签)]。"""
    out = []
    for k, s in enumerate(lines):
        m = re.match(r'\s*\*\s*(\d+)\.\s*(\S.*?)\s*$', s)
        if m:
            out.append((k, '\u00a7%s %s' % (m.group(1), m.group(2))))
    return out


def build_member_sections(idx):
    """member/常量名 -> {节标签: 文件名}。节横幅比结构体名稳定，成员重名多在同一节内。"""
    out = {}
    for base, path in idx.items():
        if not base.endswith('.h'):
            continue
        lines = read_lines(path)
        if not lines:
            continue
        secs = _sections(lines)
        if not secs:
            continue
        code = _strip_comments('\n'.join(lines)).split('\n')
        for k, s in enumerate(code):
            lab = None
            for (sk, sl) in secs:
                if sk <= k:
                    lab = sl
                else:
                    break
            if not lab:
                continue
            m = re.search(r'([A-Za-z_][A-Za-z0-9_]*)\s*(?:\[[^\]]*\])?\s*;', s)
            if m:
                out.setdefault(m.group(1), {}).setdefault(lab, base)
    return out


def build_member_index(idx):
    """member/常量名 -> {类型名: 文件名}。用于把裸 .h 引用升到符号级（不依赖行号，故不怕漂移）。"""
    out = {}
    for base, path in idx.items():
        if not base.endswith('.h'):
            continue
        lines = read_lines(path)
        if not lines:
            continue
        code = _strip_comments('\n'.join(lines)).split('\n')
        for (o, c, kind, name) in _type_ranges(lines):
            for s in code[o:c + 1]:
                if kind == 'enum':
                    m = re.match(r'\s*([A-Za-z_][A-Za-z0-9_]*)', s)
                else:
                    m = re.search(r'([A-Za-z_][A-Za-z0-9_]*)\s*(?:\[[^\]]*\])?\s*;', s)
                if m:
                    out.setdefault(m.group(1), {}).setdefault(name, base)
    return out


def h_upgrade(text, idx):
    """把正文里裸的 `<file>.h` 引用升到 `Type.member`：只认**该行反引号里出现的成员名**，
    且要求该成员在头文件里**唯一**属于一个类型；否则保持文件级（宁可弱，不写假精度）。"""
    members = build_member_sections(idx)
    lines = text.split('\n')
    fence = False
    out = []
    done = weak = 0
    weak_samples = []
    bare = re.compile(r'`([A-Za-z0-9_.\-]+\.h)`')
    for ln in lines:
        if ln.lstrip().startswith(FENCE):
            fence = not fence
            out.append(ln)
            continue
        if fence:
            out.append(ln)
            continue
        m = bare.search(ln)
        if not m:
            out.append(ln)
            continue
        hdr = m.group(1)
        cands = re.findall(r'`([A-Za-z_][A-Za-z0-9_]*)`', ln)
        pick = None
        for cand in cands:
            secs = members.get(cand)
            if secs and len(secs) == 1 and list(secs.values())[0] == hdr:
                pick = (list(secs.keys())[0], cand)
                break
        if pick:
            ln = ln[:m.start()] + '`%s 的 %s.%s`' % (hdr, pick[0], pick[1]) + ln[m.end():]
            done += 1
        else:
            weak += 1
            if len(weak_samples) < 8:
                weak_samples.append(hdr)
        out.append(ln)
    return '\n'.join(out), done, weak, weak_samples


def transform(text, idx):
    lines = text.split('\n')
    fence = False
    out = []
    mapping = {}
    misses = []
    for ln in lines:
        if ln.lstrip().startswith(FENCE):
            fence = not fence
            out.append(ln)
            continue
        if fence or not REF.search(ln):
            out.append(ln)
            continue

        def rep(m):
            ref, path = m.group(0), m.group(1)
            n = int(re.split(r'[,\u3001]', m.group(2))[0])   # 逗号列表取第一个行号定位
            sym = resolve(idx, path, n)
            if not sym:
                misses.append(ref)
                return ref
            mapping[ref] = sym
            return sym

        out.append(REF.sub(rep, ln))
    return '\n'.join(out), mapping, misses


def verify(original, new, mapping):
    """归一化校验：旧行去引用 == 新行去符号短语（逐行）。"""
    olds = original.split('\n')
    news = new.split('\n')
    if len(olds) != len(news):
        return ['行数变了：%d -> %d' % (len(olds), len(news))]
    syms = sorted(set(mapping.values()), key=len, reverse=True)
    bad = []
    for i, (a, b) in enumerate(zip(olds, news), 1):
        if a == b:
            continue
        na = REF.sub('\x00', a)
        nb = b
        for s in syms:
            nb = nb.replace(s, '\x00')
        nb = REF.sub('\x00', nb)   # 未能定位、保持原样的引用，两边同样折叠
        if na != nb:
            bad.append('L%d 只应改引用，但正文也变了:\n  OLD %s\n  NEW %s' % (i, a, b))
    return bad


def main(argv):
    if not argv:
        print('用法：refs_fix.py <md> --dry|--apply')
        return 2
    path = argv[0]
    if '--h-upgrade' in argv:
        with open(path, encoding='utf-8') as f:
            src = f.read()
        idx2 = index_files([REPO, os.path.join(WORKSPACE, '.tools'), os.path.join(WORKSPACE, 'vm')])
        new2, done, weak, samples = h_upgrade(src, idx2)
        print('升级为符号级 = %d 处；保持文件级 = %d 处（弱锚比例 %.0f%%）' % (done, weak, 100.0 * weak / max(1, done + weak)))
        if samples:
            print('弱锚样例：', ', '.join(samples))
        if '--apply' in argv:
            with open(path, 'w', encoding='utf-8', newline='') as f:
                f.write(new2)
            print('已写回（注意：仓库路径可能被沙箱拒绝，必要时走临时副本）')
        return 0
    apply = '--apply' in argv
    with open(path, encoding='utf-8') as f:
        original = f.read()
    idx = index_files([REPO, os.path.join(WORKSPACE, '.tools'), os.path.join(WORKSPACE, 'vm')])
    new, mapping, misses = transform(original, idx)
    left = len(REF.findall(new))
    print('替换种类 = %d；替换后正文裸引用 = %d 处' % (len(mapping), left))
    if misses:
        print('无法定位（保持原样）：')
        for m in sorted(set(misses)):
            print('   ', m)
    bad = verify(original, new, mapping)
    if bad:
        print('中止：归一化校验失败（%d 行）' % len(bad))
        for b in bad[:10]:
            print(b)
        return 1
    print('归一化校验：通过（只有引用被替换）')
    if apply:
        with open(path, 'w', encoding='utf-8', newline='') as f:
            f.write(new)
        print('已写回 %s' % path)
    else:
        print('（dry：未写文件）')
    return 0 if (not misses and left == 0) else 1


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
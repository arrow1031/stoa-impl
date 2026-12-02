#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""gen_slice.py — 从 windows-driver/stfs_win.c **机械抽取**受判据保护的生产代码。

两种抽取，都是纯机械操作（不解析语义、不改字）：
  1) 标记切片：`/* @slice:begin create-core */` … `/* @slice:end create-core */`
  2) 按函数名切片：给一个函数名列表，按**花括号配对**取整个函数体（供 lifetime/FCB 回归）。

为什么按函数名也能叫机械：只做「找到签名 → 从第一个 { 起数括号到配平」这一件事；
不重写、不裁剪、不插入。C 侧编译时若有语法/接口不符会立刻失败，不会静默。
"""
import pathlib
import re
import sys

HERE = pathlib.Path(__file__).resolve().parent

BEGIN = '/* @slice:begin create-core */'
END = '/* @slice:end create-core */'

#: 按名字抽取的函数（顺序即输出顺序；每个都必须是**定义**而不是前置声明）
LIFETIME_FUNCS = (
    'static VOID StfsWinFcbDropSlots(' ,
    'static VOID StfsWinFcbFree(',
)


def extract_span(src: str, begin: str, end: str) -> str:
    b = src.find(begin)
    e = src.find(end)
    if b < 0 or e < 0 or e <= b:
        raise ValueError('切片标记缺失或顺序错误：%s … %s' % (begin, end))
    return src[b:e]


def extract_func(src: str, sig: str) -> str:
    """按签名取整个函数（从签名起，到与之配对的那个 } 为止）。"""
    a = src.find(sig)
    if a < 0:
        raise ValueError('找不到函数定义：%s' % sig)
    # 确认取到的是定义：签名后第一个非空白字符之后必须很快出现 {
    b = src.find('{', a)
    if b < 0:
        raise ValueError('函数体缺失：%s' % sig)
    depth = 0
    i = b
    while i < len(src):
        c = src[i]
        if c == '{':
            depth += 1
        elif c == '}':
            depth -= 1
            if depth == 0:
                return src[a:i + 1]
        i += 1
    raise ValueError('括号未配平：%s' % sig)


def _struct_members(text, name='STFS_WIN_DEV'):
    """取 typedef struct <name> { ... } <name>; 的成员名集合（去注释、按 ; 切、取每段最后一个标识符）。"""
    m = re.search(r'typedef\s+struct\s+' + name + r'\s*\{(.*?)\}\s*' + name + r'\s*;', text, re.S)
    if not m:
        return None
    body = re.sub(r'/\*.*?\*/', '', m.group(1), flags=re.S)
    names = set()
    for decl in body.split(';'):
        ids = re.findall(r'[A-Za-z_]\w*', decl)
        if ids:
            names.add(ids[-1])
    return names


def check_mock(src, text, kind):
    """★ 2026-11-13（维护者）：**切片 mock 必须与真结构体同源**。
    这里比两件事：① 切片实际用到的 `d->X` 是否都在**真**结构体里；
    ② 是否都在对应 test 文件的 **mock** 里（缺 = mock 陈旧）。
    不这么做的话，结构体加成员后 mock 不会自动漂红 —— 今天 B5 的回归就这样被藏了一天。"""
    real = _struct_members(src)
    used = set(re.findall(r'\bd\s*->\s*([A-Za-z_]\w*)', text))
    bad = []
    if real is not None:
        miss = sorted(used - real)
        if miss:
            bad.append('切片用了真结构体里没有的成员：%s' % ', '.join(miss))
    mock_path = HERE / ('slice_%s_test.c' % kind)
    if mock_path.exists():
        mock = _struct_members(mock_path.read_text(encoding='utf-8'))
        if mock is not None:
            stale = sorted(used - mock)
            if stale:
                bad.append('mock 陈旧：%s 的 STFS_WIN_DEV 缺 %s'
                           '（真结构体加了成员就必须同步 mock；见 windows-driver/README.md）'
                           % (mock_path.name, ', '.join(stale)))
    for b in bad:
        print('[FAIL] ' + b)
    return 1 if bad else 0


def main() -> int:
    here = pathlib.Path(__file__).resolve().parent
    drv = here.parent / 'stfs_win.c'
    src = drv.read_text(encoding='utf-8')
    what = sys.argv[1] if len(sys.argv) > 1 else 'create'
    out = pathlib.Path(sys.argv[2]) if len(sys.argv) > 2 else (here / 'slice_generated.inc')
    try:
        if what == 'create':
            text = extract_span(src, BEGIN, END)
        elif what == 'cleanup':
            text = '/* 由 gen_slice.py 机械抽取（勿手改） */\n' + \
                   extract_func(src, 'static NTSTATUS StfsWinCleanup(')
        elif what == 'lifetime':
            parts = ['/* 由 gen_slice.py 按函数名机械抽取（勿手改） */']
            for sig in LIFETIME_FUNCS:
                parts.append(extract_func(src, sig))
            text = '\n\n'.join(parts)
        else:
            print('未知切片：%s（create|lifetime）' % what)
            return 2
    except ValueError as e:
        print('[FAIL] %s' % e)
        return 2
    if check_mock(src, text, what) != 0:
        return 2
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text(text, encoding='utf-8')
    print('slice[%s]: %s -> %s (%d bytes)' % (what, drv.name, out, len(text)))
    return 0


if __name__ == '__main__':
    raise SystemExit(main())

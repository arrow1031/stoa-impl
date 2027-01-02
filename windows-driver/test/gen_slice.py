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

#: 错误码映射段（#14）：组表 + 映射 switch + 遥测/事件日志（整段原样抽取）
BEGIN_ERRCODE = '/* @slice:begin errcode */'
END_ERRCODE = '/* @slice:end errcode */'

#: 按名字抽取的函数（顺序即输出顺序；每个都必须是**定义**而不是前置声明）
LIFETIME_FUNCS = (
    'static VOID StfsWinFcbDropSlots(' ,
    'static VOID StfsWinFcbFree(',
)

#: 配额 FSCTL 的搬运本体（task-193）：标记切片，连同它自己引用的计数器与两个函数指针类型
#: 一起抽出 —— 切片内自带声明，mock 回归不必手抄名字（手抄就会漂）。
BEGIN_QUOTA = '/* @slice:begin quota-core */'
END_QUOTA = '/* @slice:end quota-core */'

#: 压缩移交（map3）FSCTL 的搬运本体（task-244）：标记切片，连同计数器与三个函数指针类型
#: 一起抽出 —— 两段调用（work=NULL 问尺寸 → 按上限分配 → 复调 → 回填）整段原文受判据保护。
BEGIN_COMPRESS = '/* @slice:begin compress-core */'
END_COMPRESS = '/* @slice:end compress-core */'

#: ★task-255：几何包装（Bytes/Sectors/Fit/DiskLba）+ WinRawIo 前置参数门（纯函数 StfsWinRawPlan）。
#: g_geo_ops == NULL 时 plan 必须如实拒（可判），防 S4 接线那种「认领闸门静默卡死」再发生。
BEGIN_GEO = '/* @slice:begin geo-plan */'
END_GEO = '/* @slice:end geo-plan */'

#: ★task-206（驱动双向桥 P0）：六条修法各自落成**纯判据函数**，用标记切片抽出——
#: 判据跑的是生产原文，不是复述。四段各自独立（位置相隔很远，不能合成一段）。
BEGIN_BRIDGE_GATE = '/* @slice:begin bridge-gate */'
END_BRIDGE_GATE = '/* @slice:end bridge-gate */'
BEGIN_BRIDGE_PAGING = '/* @slice:begin bridge-paging */'
END_BRIDGE_PAGING = '/* @slice:end bridge-paging */'
BEGIN_BRIDGE_SECTION = '/* @slice:begin bridge-section */'
END_BRIDGE_SECTION = '/* @slice:end bridge-section */'
BEGIN_BRIDGE_IDENT = '/* @slice:begin bridge-ident */'
END_BRIDGE_IDENT = '/* @slice:end bridge-ident */'
BEGIN_BRIDGE_OUTBUF = '/* @slice:begin bridge-outbuf */'
END_BRIDGE_OUTBUF = '/* @slice:end bridge-outbuf */'
BEGIN_BRIDGE_DIRSTOP = '/* @slice:begin bridge-dirstop */'
END_BRIDGE_DIRSTOP = '/* @slice:end bridge-dirstop */'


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
    """★ 2026-11-13（Lead）：**切片 mock 必须与真结构体同源**。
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
        elif what == 'prep':
            # H-45（WritePrep 并发 ERROR_BUSY）+ H-261（去 drain-abort 抖动）：
            # 抽生产原文：PrepDrainLocked（graceful）+ PrepWriteLocked（head/commit fallback）+
            # MetaSessionJoinExLocked/Locked/NoDrainLocked（drain gate 选路）。
            # 前置声明用 rfind 取定义（同名有 fwd 声明）。
            def _def_func(sig):
                at = src.rfind(sig)
                if at < 0:
                    raise ValueError('找不到函数定义：%s' % sig)
                return extract_func(src[at:], sig)
            parts = ['/* 由 gen_slice.py 按函数名机械抽取（勿手改） */']
            for sig in ('static void StfsWinPrepDrainLocked(',
                        'static BOOLEAN StfsWinPrepWriteLocked(',
                        'static void StfsWinMetaSessionJoinExLocked(',
                        'static void StfsWinMetaSessionJoinLocked(',
                        'static void StfsWinMetaSessionJoinNoDrainLocked('):
                parts.append(_def_func(sig))
            text = '\n\n'.join(parts)
        elif what == 'cleanup':
            # S1：CLEANUP 已拆成「薄壳 + StfsWinCleanupBody」（映射活着时延后到 CLOSE）。
            # 两个都是生产原文；只抽壳会导致 Body 未定义。
            # H-43 P2：把 StfsWinReclaimJournal 定义（rfind 取最后出现，避开前面的前置声明）
            # 一并抽入 —— 救援路径经真实 flush_ex/checkpoint mock 走一遍，而不是只调一个假函数。
            rj_sig = 'static stfs_status_t StfsWinReclaimJournal(STFS_WIN_DEV *d)'
            rj_at = src.rfind(rj_sig)
            if rj_at < 0:
                raise ValueError('找不到 StfsWinReclaimJournal 定义')
            text = '/* 由 gen_slice.py 机械抽取（勿手改） */\n' + \
                   extract_func(src, 'static NTSTATUS StfsWinCleanupBody(') + '\n\n' + \
                   extract_func(src, 'static NTSTATUS StfsWinCleanup(') + '\n\n' + \
                   extract_func(src[rj_at:], rj_sig)
        elif what == 'dirrow':
            # 2026-12-20（QueryDirectory 的 CreationTime/LastAccessTime 恒 1601）：目录行组装纯函数。
            # 与 setaux 同口径：抽生产原文（StfsWinDirRowFill），mock 只提供 WDK 结构/状态码。
            text = '/* 由 gen_slice.py 按函数名机械抽取（勿手改） */\n' + \
                   extract_func(src, 'static NTSTATUS StfsWinDirRowFill(')
        elif what == 'setaux':
            # 39「新建文件夹过大」判据本体（2026-12-20）：辅助 SET_INFO 四类纯判定（分配 0 字节=成功 no-op，
            # virtio-win #506 同源）。与 setbasic 同口径：抽生产原文，mock 只提供状态码。
            text = '/* 由 gen_slice.py 按函数名机械抽取（勿手改） */\n' + \
                   extract_func(src, 'static NTSTATUS StfsWinAuxSetDecide(')
        elif what == 'setbasic':
            # 目录属性写的判定（纯函数）：2026-12-14「删目录 win32=6」的判据本体。
            # 与 create-core 同一个口径：抽生产原文，mock 只提供状态码。
            text = '/* 由 gen_slice.py 按函数名机械抽取（勿手改） */\n' + \
                   extract_func(src, 'static NTSTATUS StfsWinDirAttrDecide(')
        elif what == 'errcode':
            # #14：整段原样（组表 + 映射 + 遥测）——判据要跑的就是生产原文
            text = '/* 由 gen_slice.py 机械抽取（勿手改） */\n' + \
                   extract_span(src, BEGIN_ERRCODE, END_ERRCODE)
        elif what == 'lifetime':
            parts = ['/* 由 gen_slice.py 按函数名机械抽取（勿手改） */']
            for sig in LIFETIME_FUNCS:
                parts.append(extract_func(src, sig))
            text = '\n\n'.join(parts)
        elif what == 'quota':
            # task-193：配额 FSCTL 的搬运本体（计数器 + 两个 fn 类型 + StfsWinQuotaCore）
            text = extract_span(src, BEGIN_QUOTA, END_QUOTA)
        elif what == 'compress':
            # task-244：压缩移交 FSCTL 的搬运本体（计数器 + 三个 fn 类型 + StfsWinCompressCore）
            text = extract_span(src, BEGIN_COMPRESS, END_COMPRESS)
        elif what == 'geo':
            # task-255：几何包装 + WinRawIo 前置参数门 StfsWinRawPlan（纯函数）
            text = extract_span(src, BEGIN_GEO, END_GEO)
        elif what == 'bridge':
            # task-206：四条收口判据的纯函数（闸门 / 节互斥 / 卷身份 / 目录收场）。
            parts = ['/* 由 gen_slice.py 机械抽取（勿手改） */']
            for b, e in ((BEGIN_BRIDGE_GATE, END_BRIDGE_GATE),
                         (BEGIN_BRIDGE_PAGING, END_BRIDGE_PAGING),
                         (BEGIN_BRIDGE_SECTION, END_BRIDGE_SECTION),
                         (BEGIN_BRIDGE_IDENT, END_BRIDGE_IDENT),
                         (BEGIN_BRIDGE_OUTBUF, END_BRIDGE_OUTBUF),
                         (BEGIN_BRIDGE_DIRSTOP, END_BRIDGE_DIRSTOP)):
                parts.append(extract_span(src, b, e))
            text = '\n\n'.join(parts)
        else:
            print('未知切片：%s（create|cleanup|prep|setbasic|setaux|dirrow|lifetime|errcode|quota|compress|geo|bridge）' % what)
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

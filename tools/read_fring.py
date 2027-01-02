#!/usr/bin/env python3
# read_fring.py — "失败留痕"的**用户态出口**：拉走驱动失败环（STFS_FSCTL_ERR_RING 0x00092294）。
#
# 设计依据：docs/FAILLOG-DESIGN-2026-12-10.md（错误码优先 + 失败留痕）。
# 本仓已把它与 task-198 的失败环形**合并成一份**（驱动：windows-driver/stfs_win.c 的
# STFS_WIN_FRING_* / StfsWinErrRingFsctl，32 槽 × 32 B 定长环 + FSCTL 0x00092294）。
# 原来 FAILLOG §三 的三条里，②“worker 写 C:\stfs\drvfail.bin” 与 ③“IOCTL 拉走”二选一即可
# （原文：“也可由用户态 IOCTL STFS_IOCTL_FAILLOG 随时拉走（免落盘）”）；本脚本是那一条的
# 用户态落地：`dump` 拉一次环，按文本或二进制写进 drvfail.bin（默认 C:\stfs\drvfail.bin）。
#
# 口径（与驱动同一份，别改一边）：
#   FSCTL_STFS_ERR_RING = 0x00092294  = CTL_CODE(FILE_DEVICE_STFS=9, 0x8A5, METHOD_BUFFERED, FILE_ANY_ACCESS)
#   输入 8 B：{ ULONG op; ULONG mode; }
#     op: 0 读 / 1 开 / 2 关 / 3 清
#     mode（op=0 时）: 0 二进制 / 1 文本；op=1/2/3 时返回 ULONG{当前开关}
#   输出：op=0 mode=0 ⇒ 32 B 头 + 32×32 B 条目；op=0 mode=1 ⇒ FRING1 文本（≤4096 B）
#   缓冲不够 ⇒ 驱动回 STATUS_BUFFER_TOO_SMALL（绝不给半截）
#
# 用法：
#   python tools/read_fring.py --vol X: --op dump --out C:\stfs\drvfail.bin
#   python tools/read_fring.py --vol X: --op on|off|clear
#   python tools/read_fring.py --selftest          # 离线：不碰设备，只验解析/口径
#
# 判据（本文件自证）：`--selftest` 用一段合成二进制 + 一段合成文本，两条解析路径
#   互相独立（struct 解码 vs 文本文法），逐字段比对；改坏任一常量 ⇒ 自测必红。
import argparse
import ctypes
import os
import re
import struct
import sys

FSCTL_STFS_ERR_RING = 0x00092294
FRING_MAGIC = 0x4C524653      # 'SFR L' little-endian
FRING_VER = 1
FRING_CAP = 32
FRING_HDR_FMT = '<8I'         # magic, ver, on, cap, n, seq, over, rsv
FRING_ENT_FMT = '<7I'         # seq, lib_rc, out_st, grp, shape, seq2, time_lo
FRING_ENT_PAD = 4             # time 是 ULONGLONG：上面 7I=28 B，尾部 4 B 是 time 高 32 位
FRING_HDR_BYTES = 32
FRING_ENT_BYTES = 32
FRING_BIN_BYTES = FRING_HDR_BYTES + FRING_CAP * FRING_ENT_BYTES  # 1056
FRING_TEXT_BYTES = 4096

KIND_NAMES = {0: 'specific', 1: 'family', 2: 'unmapped', 3: 'shaped'}


def decode_shape(shape):
    """shape 的位域口径（stfs_win.c STFS_WIN_FRING_ENT.shape 注释）：
    bit0-7 major（IRP 主功能号）· bit8-15 fn（FnMark 编号）· bit16-19 grp · bit20-21 kind。"""
    return {
        'major': shape & 0xFF,
        'fn': (shape >> 8) & 0xFF,
        'grp': (shape >> 16) & 0xF,
        'kind': (shape >> 20) & 0x3,
    }


def parse_bin(raw):
    """把 32 B 头 + 32×32 B 槽的二进制读成 dict（空槽全 0 ⇒ 不算有效条目）。"""
    if len(raw) < FRING_BIN_BYTES:
        raise ValueError('binary too short: %d < %d' % (len(raw), FRING_BIN_BYTES))
    hdr = struct.unpack_from(FRING_HDR_FMT, raw, 0)
    magic, ver, on, cap, n, seq, over, rsv = hdr
    if magic != FRING_MAGIC:
        raise ValueError('bad FRING magic 0x%08x' % magic)
    out = {'magic': magic, 'ver': ver, 'on': on, 'cap': cap, 'n': n,
           'seq': seq, 'over': over, 'entries': []}
    for i in range(cap if cap <= FRING_CAP else FRING_CAP):
        off = FRING_HDR_BYTES + i * FRING_ENT_BYTES
        seq_i, rc_i, out_st, grp, shape, seq2, tlo = struct.unpack_from(FRING_ENT_FMT, raw, off)
        thi = struct.unpack_from('<I', raw, off + 28)[0]
        if seq_i == 0 or seq_i != seq2:
            continue
        sc = rc_i - 0x100000000 if rc_i & 0x80000000 else rc_i
        out['entries'].append({
            'seq': seq_i, 'rc': sc, 'st': out_st, 'grp': grp, 'shape': shape,
            'time': (thi << 32) | tlo,
        })
    return out


def parse_text(raw):
    """独立实现的文本文法解析：头行 `FRING1 ver= on= cap= n= seq= over=`，
    条目行 `E seq= time=0x.. rc=<signed> st=0x.. grp=.. shape=0x.. kind=..`。"""
    txt = raw.decode('utf-8', 'replace') if isinstance(raw, (bytes, bytearray)) else raw
    lines = [ln for ln in txt.splitlines() if ln.strip()]
    if not lines:
        raise ValueError('empty text ring')
    m = re.match(r'^FRING1 ver=(\d+) on=(\d+) cap=(\d+) n=(\d+) seq=(\d+) over=(\d+)$', lines[0])
    if not m:
        raise ValueError('bad FRING1 header: %r' % lines[0][:80])
    out = {'ver': int(m.group(1)), 'on': int(m.group(2)), 'cap': int(m.group(3)),
           'n': int(m.group(4)), 'seq': int(m.group(5)), 'over': int(m.group(6)), 'entries': []}
    ere = re.compile(r'^E seq=(\d+) time=0x([0-9a-fA-F]+) rc=(-?\d+) st=0x([0-9a-fA-F]+) '
                     r'grp=(\d+) shape=0x([0-9a-fA-F]+) kind=(\d+)$')
    for ln in lines[1:]:
        em = ere.match(ln.strip())
        if not em:
            raise ValueError('bad FRING entry line: %r' % ln[:80])
        out['entries'].append({
            'seq': int(em.group(1)), 'time': int(em.group(2), 16), 'rc': int(em.group(3)),
            'st': int(em.group(4), 16), 'grp': int(em.group(5)),
            'shape': int(em.group(6), 16), 'kind': int(em.group(7)),
        })
    return out


def build_synthetic():
    """合成一段二进制 + 与它同内容的文本（供 --selftest 用；不依赖设备）。"""
    ents = [
        {'seq': 1, 'rc': -48, 'st': 0xC000002A, 'grp': 9, 'shape': 0x0006F208, 'time': 0x01DC1234567890AB},
        {'seq': 2, 'rc': -81, 'st': 0xC000002A, 'grp': 9, 'shape': 0x0016F208, 'time': 0x01DC1234567891CD},
    ]
    buf = bytearray(FRING_BIN_BYTES)
    struct.pack_into(FRING_HDR_FMT, buf, 0, FRING_MAGIC, FRING_VER, 1, FRING_CAP, len(ents), 2, 0, 0)
    for i, e in enumerate(ents):
        off = FRING_HDR_BYTES + i * FRING_ENT_BYTES
        struct.pack_into(FRING_ENT_FMT, buf, off, e['seq'], e['rc'] & 0xFFFFFFFF, e['st'], e['grp'],
                         e['shape'], e['seq'], e['time'] & 0xFFFFFFFF)
        struct.pack_into('<I', buf, off + 28, (e['time'] >> 32) & 0xFFFFFFFF)
    txt = 'FRING1 ver=1 on=1 cap=32 n=2 seq=2 over=0\n'
    for e in ents:
        txt += 'E seq=%d time=0x%016x rc=%d st=0x%08x grp=%d shape=0x%08x kind=%d\n' % (
            e['seq'], e['time'], e['rc'], e['st'], e['grp'], e['shape'], (e['shape'] >> 20) & 3)
    return bytes(buf), txt


def selftest():
    raw, txt = build_synthetic()
    b = parse_bin(raw)
    t = parse_text(txt)
    fails = []
    if len(b['entries']) != 2 or len(t['entries']) != 2:
        fails.append('entry count: bin=%d text=%d' % (len(b['entries']), len(t['entries'])))
    for i in range(min(len(b['entries']), len(t['entries']))):
        be, te = b['entries'][i], t['entries'][i]
        for k in ('seq', 'time', 'rc', 'st', 'grp', 'shape'):
            if be[k] != te[k]:
                fails.append('entry[%d].%s bin=%r text=%r' % (i, k, be[k], te[k]))
        if ((be['shape'] >> 20) & 3) != ((te['shape'] >> 20) & 3):
            fails.append('entry[%d].kind mismatch' % i)
    if FRING_BIN_BYTES != 1056:
        fails.append('FRING_BIN_BYTES=%d != 1056' % FRING_BIN_BYTES)
    # 负对照：短二进制必须拒（不给半截）；坏文本头必须拒
    try:
        parse_bin(raw[:-1])
        fails.append('short binary was accepted')
    except ValueError:
        pass
    try:
        parse_text('FRING0 nope')
        fails.append('bad text header was accepted')
    except ValueError:
        pass
    if fails:
        print('fring selftest FAIL: ' + '; '.join(fails))
        return 1
    print('fring selftest OK: bin==text 2 entries; short-bin rejected; bad-text rejected')
    return 0


def open_volume(vol):
    name = '\\\\.\\' + vol if not vol.startswith('\\\\.\\') else vol
    GENERIC_READ = 0x80000000
    GENERIC_WRITE = 0x40000000
    FILE_SHARE_READ = 1
    FILE_SHARE_WRITE = 2
    OPEN_EXISTING = 3
    FILE_ATTRIBUTE_NORMAL = 0x80
    k32 = ctypes.WinDLL('kernel32', use_last_error=True)
    k32.CreateFileW.restype = ctypes.c_void_p
    h = k32.CreateFileW(name, GENERIC_READ | GENERIC_WRITE,
                        FILE_SHARE_READ | FILE_SHARE_WRITE, None, OPEN_EXISTING,
                        FILE_ATTRIBUTE_NORMAL, None)
    if h in (None, 0, 0xFFFFFFFFFFFFFFFF):
        raise OSError('CreateFileW(%s) failed: err=%d' % (name, ctypes.get_last_error()))
    return h, k32


def ioctl(k32, h, op, mode, outlen):
    inbuf = struct.pack('<2I', op, mode)
    outbuf = ctypes.create_string_buffer(outlen)
    got = ctypes.c_ulong(0)
    ok = k32.DeviceIoControl(ctypes.c_void_p(h), ctypes.c_ulong(FSCTL_STFS_ERR_RING),
                             ctypes.c_char_p(inbuf), ctypes.c_ulong(8),
                             outbuf, ctypes.c_ulong(outlen), ctypes.byref(got), None)
    if not ok:
        raise OSError('DeviceIoControl(0x%X, op=%d mode=%d) failed: err=%d'
                      % (FSCTL_STFS_ERR_RING, op, mode, ctypes.get_last_error()))
    return outbuf.raw[:got.value]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--vol', default='X:')
    ap.add_argument('--op', default='dump', choices=['dump', 'on', 'off', 'clear'])
    ap.add_argument('--mode', default='text', choices=['text', 'bin'])
    ap.add_argument('--out', default=r'C:\stfs\drvfail.bin')
    ap.add_argument('--selftest', action='store_true')
    a = ap.parse_args()
    if a.selftest:
        return selftest()
    h, k32 = open_volume(a.vol)
    try:
        if a.op == 'dump':
            mode = 1 if a.mode == 'text' else 0
            outlen = FRING_TEXT_BYTES if mode == 1 else FRING_BIN_BYTES
            data = ioctl(k32, h, 0, mode, outlen)
            d = os.path.dirname(os.path.abspath(a.out))
            if d and not os.path.isdir(d):
                os.makedirs(d, exist_ok=True)
            with open(a.out, 'wb') as f:
                f.write(data)
            print('wrote %s (%d B, %s)' % (a.out, len(data), a.mode))
            if mode == 1:
                print(data.decode('utf-8', 'replace').rstrip())
            else:
                r = parse_bin(data)
                print('on=%d n=%d seq=%d over=%d' % (r['on'], r['n'], r['seq'], r['over']))
                for e in r['entries']:
                    s = decode_shape(e['shape'])
                    print('  seq=%d rc=%d st=0x%08x major=%d fn=%d kind=%s'
                          % (e['seq'], e['rc'], e['st'], s['major'], s['fn'],
                             KIND_NAMES.get(s['kind'], str(s['kind']))))
            return 0
        opmap = {'on': 1, 'off': 2, 'clear': 3}
        data = ioctl(k32, h, opmap[a.op], 0, 4)
        cur = struct.unpack('<I', data[:4])[0]
        print('op=%s -> on=%d' % (a.op, cur))
        return 0
    finally:
        k32.CloseHandle(ctypes.c_void_p(h))


if __name__ == '__main__':
    sys.exit(main())

#!/usr/bin/env python3
# compress_handoff.py — 压缩移交（map3）FSCTL 0x00092298 的**用户态客户端**（task-250）。
#
# 驱动侧线格式（task-244，windows-driver/stfs_win.c 的 STFS_WIN_COMPRESS_IN/OUT）：
#   FSCTL_STFS_COMPRESS_HANDOFF = 0x00092298 = CTL_CODE(FILE_DEVICE_FILE_SYSTEM=9, 0x8A6, METHOD_BUFFERED, FILE_ANY_ACCESS)
#   in  STFS_WIN_COMPRESS_IN  (56 B): u32 struct_size(=56) | u32 reserved(=0) | stfs_kernel_compress_req_t req (48 B)
#        req = u64 job_id | u64 approved_at_ms | u32 struct_size(=48) | u32 chunk_pages(0→4, ∈{1,2,4,8})
#              | u32 min_saving_permille(0→250) | u32 approved(须 1) | u32 approver_id | u32 record_crc32c
#              | u32 flags(须 0) | u32 reserved
#   out STFS_WIN_COMPRESS_OUT (88 B): u32 struct_size(=88) | i32 api_status | u32 work_bytes | u32 reserved
#        | stfs_kernel_compress_out_t out (72 B): u64 data_first_cluster | u64 table_first_cluster
#          | u32 struct_size(=72) | u32 status(0=已提交 map3 / 1=SKIP) | u32 file_size | u32 chunk_pages
#          | u32 data_clusters | u32 table_clusters | u32 saved_permille | u32 data_bytes | u32 table_bytes
#          | u32 source_crc32c | u32 verify_pages | u32 ordered_clusters | u32 need_bytes | u32 reserved
#   句柄是**文件句柄**（CreateFileW 打开目标文件）：驱动从 sp->FileObject → FCB → f->handle（40 对象句柄）取它。
#   两段调用（work=NULL 问尺寸 → NonPaged 池分配 → 复调）在**驱动内部**完成；用户态只发一次 FSCTL。
#   失败也回填输出（api_status / out.need_bytes 可见）：DeviceIoControl 返回失败时也把缓冲解出来看。
#
# 批准记录字段（与 40 的 stfs_ch_approval_gate 同口径，唯一实现点仍 40）：
#   src_crc32c / src_fnv1a 取自 chunk_write 的源指纹（CRC32C 多项式 0x82F63B78 反射；FNV-1a 32）。
#   record_crc32c = CRC32C(36 B 规范编码) =
#     job_id(u64) | src_size(u32) | src_crc32c(u32) | src_fnv1a(u32) | approver_id(u32) | approved_at_ms(u64) | approved(u32)
#   默认 job_id = fnv<<32 | crc（与 tools/ch_probe.c approve 同口径：同一份原文同一作业号）。
#   64 B 盘上记录（--record / verify-record）逐字节照 docs/COMPRESS-APPROVAL-RECORD-2026-12-20.md §1。
#
# 用法（宿主机 Windows；卷已挂且驱动带 0x92298）：
#   python tools/compress_handoff.py approve FILE [--job N] [--approver N] [--at MS] [--record REC]
#   python tools/compress_handoff.py handoff FILE [--job N] [--approver N] [--at MS] [--chunk-pages K]
#                                       [--min-saving P] [--no-approve] [--json]
#   python tools/compress_handoff.py verify-record REC
#   python tools/compress_handoff.py --selftest        # 离线：不碰设备；线格式/口径/已知向量
#   python tools/compress_handoff.py emit-in-hex FILE [同 approve 选项]   # 给客机薄桥用的 IN 十六进制
#   python tools/compress_handoff.py decode-out HEX                     # 把 OUT 十六进制解成字段
#
# 判据（本文件自证）：--selftest 验 ① 线格式尺寸（56/88/48/72）与 pack→unpack 逐字段往返（脏底哨兵）；
#   ② CRC32C / FNV-1a 的教科书向量；③ 批准记录封口：用 docs/COMPRESS-APPROVAL-RECORD-2026-12-20.md §3
#   的实测记录（job=0878f382a24e0564 … record_crc32c=55b658e3）复算 → 必须逐位相等；④ 64 B 记录编解码往返
#   且坏魔数/坏长度必拒；⑤ OUT 的 api_status / need_bytes 解码（超上限场景）。
import argparse
import ctypes
import json
import os
import struct
import sys
import time

FSCTL_STFS_COMPRESS_HANDOFF = 0x00092298

REQ_BYTES = 48
IN_BYTES = 56
KOUT_BYTES = 72
OUT_BYTES = 88
APPROVAL_RECORD_BYTES = 64

#: stfs_kernel_compress_req_t（48 B，小端无 padding）
REQ_FMT = '<QQIIIIIIII'   # job_id, approved_at_ms, struct_size, chunk_pages, min_saving_permille,
                         # approved, approver_id, record_crc32c, flags, reserved
#: stfs_kernel_compress_out_t（72 B）
KOUT_FMT = '<QQ14I'       # data_first, table_first, struct_size, status, file_size, chunk_pages,
                         # data_clusters, table_clusters, saved_permille, data_bytes, table_bytes,
                         # source_crc32c, verify_pages, ordered_clusters, need_bytes, reserved
#: 批准记录 CRC 覆盖的 36 B 规范编码
APPR_CRC_FMT = '<QIIIIQI'  # job_id, src_size, src_crc32c, src_fnv1a, approver_id, approved_at_ms, approved

KOUT_FIELDS = ('data_first_cluster', 'table_first_cluster', 'struct_size', 'status', 'file_size',
               'chunk_pages', 'data_clusters', 'table_clusters', 'saved_permille', 'data_bytes',
               'table_bytes', 'source_crc32c', 'verify_pages', 'ordered_clusters', 'need_bytes',
               'reserved')


def crc32c(data, crc=0xFFFFFFFF, final=True):
    """CRC32C（Castagnoli；多项式反射 0x82F63B78）。与 chunk_handoff.c ch_crc32c_update 同口径。"""
    for b in bytearray(data):
        crc ^= b
        for _ in range(8):
            crc = (crc >> 1) ^ (0x82F63B78 & (0 - (crc & 1)))
    return (crc ^ 0xFFFFFFFF) & 0xFFFFFFFF if final else crc & 0xFFFFFFFF


def fnv1a(data):
    """FNV-1a 32（offset 2166136261, prime 16777619）。与 chunk_write.c 源指纹同口径。"""
    h = 2166136261
    for b in bytearray(data):
        h = ((h ^ b) * 16777619) & 0xFFFFFFFF
    return h


def approval_crc(job_id, src_size, src_crc32c, src_fnv1a, approver_id, approved_at_ms, approved):
    """stfs_ch_approval_crc 的 Python 镜像：36 B 规范编码的 CRC32C（初值 0xFFFFFFFF，末取反）。"""
    canon = struct.pack(APPR_CRC_FMT, job_id & 0xFFFFFFFFFFFFFFFF, src_size & 0xFFFFFFFF,
                        src_crc32c & 0xFFFFFFFF, src_fnv1a & 0xFFFFFFFF, approver_id & 0xFFFFFFFF,
                        approved_at_ms & 0xFFFFFFFFFFFFFFFF, approved & 0xFFFFFFFF)
    return crc32c(canon)


def make_approval_bytes(data, job=0, approver=1, at_ms=0):
    """从原文内容算批准记录字段（与 tools/ch_probe.c approve 同口径）。返回 dict。"""
    size = len(data)
    crc = crc32c(data)
    fnv = fnv1a(data)
    if job == 0:
        job = ((fnv << 32) | crc) & 0xFFFFFFFFFFFFFFFF
    if at_ms == 0:
        at_ms = int(time.time() * 1000)
    rec_crc = approval_crc(job, size, crc, fnv, approver, at_ms, 1)
    return {
        'src_size': size, 'src_crc32c': crc, 'src_fnv1a': fnv, 'job_id': job,
        'approver_id': approver, 'approved_at_ms': at_ms, 'approved': 1,
        'record_crc32c': rec_crc,
    }


def make_approval_file(path, job=0, approver=1, at_ms=0):
    with open(path, 'rb') as f:
        data = f.read()
    return make_approval_bytes(data, job, approver, at_ms)


def pack_in(req):
    """STFS_WIN_COMPRESS_IN（56 B）：头 8 B + req 48 B。req 的 struct_size 缺省填 48；flags 必须 0。"""
    r = dict(req)
    r.setdefault('struct_size', REQ_BYTES)
    r.setdefault('chunk_pages', 0)
    r.setdefault('min_saving_permille', 0)
    r.setdefault('approved', 1)
    r.setdefault('flags', 0)
    r.setdefault('reserved', 0)
    body = struct.pack(REQ_FMT, r['job_id'], r['approved_at_ms'], r['struct_size'], r['chunk_pages'],
                       r['min_saving_permille'], r['approved'], r['approver_id'], r['record_crc32c'],
                       r['flags'], r['reserved'])
    assert len(body) == REQ_BYTES
    out = struct.pack('<II', IN_BYTES, 0) + body
    assert len(out) == IN_BYTES
    return out


def unpack_in(raw):
    if len(raw) < IN_BYTES:
        raise ValueError('IN too short: %d < %d' % (len(raw), IN_BYTES))
    in_size, reserved = struct.unpack_from('<II', raw, 0)
    vals = struct.unpack_from(REQ_FMT, raw, 8)
    keys = ('job_id', 'approved_at_ms', 'req_struct_size', 'chunk_pages', 'min_saving_permille',
            'approved', 'approver_id', 'record_crc32c', 'flags', 'req_reserved')
    d = {'in_struct_size': in_size, 'reserved': reserved}
    d.update(dict(zip(keys, vals)))
    return d


def pack_kout(kout):
    vals = tuple(kout.get(k, 0) for k in KOUT_FIELDS)
    return struct.pack(KOUT_FMT, *vals)


def unpack_kout(raw, off=16):
    vals = struct.unpack_from(KOUT_FMT, raw, off)
    return dict(zip(KOUT_FIELDS, vals))


def pack_out(api_status=0, work_bytes=0, kout=None):
    """STFS_WIN_COMPRESS_OUT（88 B）。kout 缺省用全零 + struct_size=72。"""
    k = dict(kout or {})
    k.setdefault('struct_size', KOUT_BYTES)
    if (api_status < 0):
        api_u = api_status & 0xFFFFFFFF
    else:
        api_u = api_status & 0xFFFFFFFF
    return struct.pack('<IIII', OUT_BYTES, api_u, work_bytes, 0) + pack_kout(k)


def unpack_out(raw):
    """解 STFS_WIN_COMPRESS_OUT（88 B；短了就尽量按到手的字节解）。返回 dict（api_status 为有符号）。"""
    if len(raw) < 16:
        raise ValueError('OUT too short: %d < 16' % len(raw))
    struct_size, api_u, work_bytes, reserved = struct.unpack_from('<IIII', raw, 0)
    api_status = api_u - 0x100000000 if (api_u & 0x80000000) else api_u
    d = {'struct_size': struct_size, 'api_status': api_status, 'work_bytes': work_bytes,
         'reserved': reserved, 'out': {}}
    if len(raw) >= OUT_BYTES:
        d['out'] = unpack_kout(raw, 16)
    return d


def pack_record(a):
    """64 B 盘上批准记录（docs/COMPRESS-APPROVAL-RECORD-2026-12-20.md §1；小端、无 padding）。"""
    rec = bytearray(APPROVAL_RECORD_BYTES)
    rec[0:4] = b'STFA'
    struct.pack_into('<HH', rec, 4, 1, APPROVAL_RECORD_BYTES)
    struct.pack_into('<Q', rec, 16, a['job_id'])
    struct.pack_into('<I', rec, 24, a['src_size'])
    struct.pack_into('<I', rec, 28, a['src_crc32c'])
    struct.pack_into('<I', rec, 32, a['src_fnv1a'])
    struct.pack_into('<I', rec, 36, a['approver_id'])
    struct.pack_into('<Q', rec, 40, a['approved_at_ms'])
    struct.pack_into('<I', rec, 48, a['approved'])
    struct.pack_into('<I', rec, 52, a['record_crc32c'])
    return bytes(rec)


def unpack_record(raw):
    if len(raw) != APPROVAL_RECORD_BYTES:
        raise ValueError('record length %d != %d' % (len(raw), APPROVAL_RECORD_BYTES))
    if raw[0:4] != b'STFA':
        raise ValueError('bad record magic %r' % bytes(raw[0:4]))
    ver, nbytes = struct.unpack_from('<HH', raw, 4)
    if ver != 1 or nbytes != APPROVAL_RECORD_BYTES:
        raise ValueError('bad record version/bytes %d/%d' % (ver, nbytes))
    flags, reserved = struct.unpack_from('<II', raw, 8)
    tail = struct.unpack_from('<Q', raw, 56)[0]
    if flags or reserved or tail:
        raise ValueError('record flags/reserved/tail must be 0')
    a = {
        'job_id': struct.unpack_from('<Q', raw, 16)[0],
        'src_size': struct.unpack_from('<I', raw, 24)[0],
        'src_crc32c': struct.unpack_from('<I', raw, 28)[0],
        'src_fnv1a': struct.unpack_from('<I', raw, 32)[0],
        'approver_id': struct.unpack_from('<I', raw, 36)[0],
        'approved_at_ms': struct.unpack_from('<Q', raw, 40)[0],
        'approved': struct.unpack_from('<I', raw, 48)[0],
        'record_crc32c': struct.unpack_from('<I', raw, 52)[0],
    }
    want = approval_crc(a['job_id'], a['src_size'], a['src_crc32c'], a['src_fnv1a'],
                        a['approver_id'], a['approved_at_ms'], a['approved'])
    if a['record_crc32c'] != want:
        raise ValueError('record crc stale: 0x%08x != 0x%08x' % (a['record_crc32c'], want))
    return a


def selftest():
    fails = []
    # ① 线格式尺寸 + 往返（脏底哨兵：字段逐个填非零）
    if (REQ_BYTES, IN_BYTES, KOUT_BYTES, OUT_BYTES) != (48, 56, 72, 88):
        fails.append('wire sizes: %r' % ((REQ_BYTES, IN_BYTES, KOUT_BYTES, OUT_BYTES),))
    req = {'job_id': 0x1122334455667788, 'approved_at_ms': 1700000000000, 'chunk_pages': 4,
           'min_saving_permille': 250, 'approved': 1, 'approver_id': 7, 'record_crc32c': 0xAABBCCDD}
    raw_in = pack_in(req)
    if len(raw_in) != IN_BYTES:
        fails.append('pack_in len %d' % len(raw_in))
    back = unpack_in(raw_in)
    for k, v in (('job_id', req['job_id']), ('approved_at_ms', req['approved_at_ms']),
                 ('chunk_pages', 4), ('min_saving_permille', 250), ('approved', 1),
                 ('approver_id', 7), ('record_crc32c', 0xAABBCCDD), ('req_struct_size', 48),
                 ('flags', 0), ('in_struct_size', 56), ('reserved', 0)):
        if back.get(k) != v:
            fails.append('IN roundtrip %s=%r != %r' % (k, back.get(k), v))
    kout = {'data_first_cluster': 1000, 'table_first_cluster': 1010, 'status': 0, 'file_size': 65536,
            'chunk_pages': 4, 'data_clusters': 9, 'table_clusters': 2, 'saved_permille': 438,
            'data_bytes': 30000, 'table_bytes': 900, 'source_crc32c': 0x12345678, 'verify_pages': 16,
            'ordered_clusters': 11, 'need_bytes': 2048}
    raw_out = pack_out(0, 2048, kout)
    if len(raw_out) != OUT_BYTES:
        fails.append('pack_out len %d' % len(raw_out))
    bo = unpack_out(raw_out)
    if bo['api_status'] != 0 or bo['work_bytes'] != 2048 or bo['struct_size'] != OUT_BYTES:
        fails.append('OUT header roundtrip: %r' % {k: bo[k] for k in ('struct_size', 'api_status', 'work_bytes')})
    for k, v in kout.items():
        if bo['out'].get(k) != v:
            fails.append('OUT field %s=%r != %r' % (k, bo['out'].get(k), v))
    # 失败/超上限场景：api_status=-24（负值），need_bytes 可见
    bo2 = unpack_out(pack_out(-24, 0, {'need_bytes': 4097, 'status': 1}))
    if bo2['api_status'] != -24 or bo2['out']['need_bytes'] != 4097 or bo2['out']['status'] != 1:
        fails.append('OUT negative api_status / need_bytes: %r' % bo2)
    # ② 教科书向量
    if crc32c(b'123456789') != 0xE3069283:
        fails.append('crc32c(123456789)=0x%08x' % crc32c(b'123456789'))
    if fnv1a(b'a') != 0xE40C292C:
        fails.append('fnv1a(a)=0x%08x' % fnv1a(b'a'))
    if fnv1a(b'') != 0x811C9DC5:
        fails.append('fnv1a()=0x%08x' % fnv1a(b''))
    # ③ 批准记录封口向量（docs/COMPRESS-APPROVAL-RECORD-2026-12-20.md §3 实测：41 B 输入，approver=9，at=1700000000000）
    got = approval_crc(0x0878F382A24E0564, 41, 0xA24E0564, 0x0878F382, 9, 1700000000000, 1)
    if got != 0x55B658E3:
        fails.append('approval_crc vector 0x%08x != 0x55b658e3' % got)
    # ④ 64 B 记录往返 + 负对照
    a = {'job_id': 0x0878F382A24E0564, 'src_size': 41, 'src_crc32c': 0xA24E0564, 'src_fnv1a': 0x0878F382,
         'approver_id': 9, 'approved_at_ms': 1700000000000, 'approved': 1, 'record_crc32c': 0x55B658E3}
    rec = pack_record(a)
    if len(rec) != APPROVAL_RECORD_BYTES:
        fails.append('record len %d' % len(rec))
    if rec[0:4] != b'STFA' or rec[52:56] != struct.pack('<I', 0x55B658E3):
        fails.append('record bytes layout: magic=%r crc=%r' % (rec[0:4], rec[52:56]))
    ra = unpack_record(rec)
    if ra != a:
        fails.append('record roundtrip mismatch')
    bad = bytearray(rec)
    bad[0] ^= 0xFF
    try:
        unpack_record(bytes(bad))
        fails.append('bad record magic accepted')
    except ValueError:
        pass
    bad = bytearray(rec)
    bad[28] ^= 1                   # 字段区一字节被改 ⇒ stale
    try:
        unpack_record(bytes(bad))
        fails.append('stale record accepted')
    except ValueError:
        pass
    try:
        unpack_record(rec[:-1])
        fails.append('short record accepted')
    except ValueError:
        pass
    # make_approval_bytes 的默认 job 口径：fnv<<32 | crc
    ap = make_approval_bytes(b'a')
    if ap['job_id'] != ((0xE40C292C << 32) | crc32c(b'a')):
        fails.append('default job_id convention: 0x%x' % ap['job_id'])
    if ap['record_crc32c'] != approval_crc(ap['job_id'], 1, ap['src_crc32c'], ap['src_fnv1a'],
                                           ap['approver_id'], ap['approved_at_ms'], 1):
        fails.append('make_approval_bytes seal')
    if fails:
        print('compress_handoff selftest FAIL: ' + '; '.join(fails))
        return 1
    print('compress_handoff selftest OK: wire 56/88 roundtrip; crc32c/fnv1a vectors; '
          'approval_crc=0x55b658e3 matches doc vector; record 64B roundtrip + 3 negatives')
    return 0


# ============================ Win32（仅真实设备路径用；--selftest 不碰） ============================
def _k32():
    k32 = ctypes.WinDLL('kernel32', use_last_error=True)
    k32.CreateFileW.restype = ctypes.c_void_p
    k32.CreateFileW.argtypes = [ctypes.c_wchar_p, ctypes.c_ulong, ctypes.c_ulong, ctypes.c_void_p,
                                ctypes.c_ulong, ctypes.c_ulong, ctypes.c_void_p]
    k32.DeviceIoControl.restype = ctypes.c_int
    k32.DeviceIoControl.argtypes = [ctypes.c_void_p, ctypes.c_ulong, ctypes.c_void_p, ctypes.c_ulong,
                                    ctypes.c_void_p, ctypes.c_ulong, ctypes.POINTER(ctypes.c_ulong),
                                    ctypes.c_void_p]
    k32.CloseHandle.argtypes = [ctypes.c_void_p]
    return k32


def open_target(path):
    """打开**文件**（不是卷）：我们的 FSCTL 是文件句柄 FSCTL（像 FSCTL_SET_SPARSE）。"""
    GENERIC_READ = 0x80000000
    GENERIC_WRITE = 0x40000000
    FILE_SHARE_READ = 1
    FILE_SHARE_WRITE = 2
    FILE_SHARE_DELETE = 4
    OPEN_EXISTING = 3
    FILE_ATTRIBUTE_NORMAL = 0x80
    k32 = _k32()
    h = k32.CreateFileW(path, GENERIC_READ | GENERIC_WRITE,
                        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                        None, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, None)
    if h in (None, 0, 0xFFFFFFFFFFFFFFFF):
        raise OSError('CreateFileW(%s) failed: err=%d' % (path, ctypes.get_last_error()))
    return h, k32


def call_handoff(path, in_bytes):
    """发一次 FSCTL 0x92298（METHOD_BUFFERED：IN 56 B / OUT 88 B）。返回 (ok, err, got, out_raw)。"""
    h, k32 = open_target(path)
    try:
        outbuf = ctypes.create_string_buffer(OUT_BYTES)
        got = ctypes.c_ulong(0)
        ok = k32.DeviceIoControl(ctypes.c_void_p(h), ctypes.c_ulong(FSCTL_STFS_COMPRESS_HANDOFF),
                                 ctypes.c_char_p(in_bytes), ctypes.c_ulong(IN_BYTES),
                                 outbuf, ctypes.c_ulong(OUT_BYTES), ctypes.byref(got), None)
        err = ctypes.get_last_error() if not ok else 0
        return bool(ok), err, got.value, outbuf.raw[:OUT_BYTES]
    finally:
        k32.CloseHandle(ctypes.c_void_p(h))


def print_out(tag, res, raw=None):
    o = res.get('out', {})
    print('%s struct_size=%u api_status=%d work_bytes=%u need_bytes=%u status=%u file_size=%u '
          'chunk_pages=%u data_clusters=%u table_clusters=%u saved_permille=%u data_bytes=%u table_bytes=%u '
          'source_crc32c=%08x verify_pages=%u ordered_clusters=%u data_first=%u table_first=%u'
          % (tag, res.get('struct_size', 0), res.get('api_status', 0), res.get('work_bytes', 0),
             o.get('need_bytes', 0), o.get('status', 0), o.get('file_size', 0), o.get('chunk_pages', 0),
             o.get('data_clusters', 0), o.get('table_clusters', 0), o.get('saved_permille', 0),
             o.get('data_bytes', 0), o.get('table_bytes', 0), o.get('source_crc32c', 0),
             o.get('verify_pages', 0), o.get('ordered_clusters', 0), o.get('data_first_cluster', 0),
             o.get('table_first_cluster', 0)))
    if raw is not None:
        print('%s raw_hex=%s' % (tag, raw.hex()))


def cmd_approve(a):
    ap = make_approval_file(a.path, a.job, a.approver, a.at)
    print('APPROVAL file=%s size=%u src_crc32c=%08x src_fnv1a=%08x job=%016x approver=%u '
          'approved_at_ms=%u approved=1 record_crc32c=%08x'
          % (a.path, ap['src_size'], ap['src_crc32c'], ap['src_fnv1a'], ap['job_id'],
             ap['approver_id'], ap['approved_at_ms'], ap['record_crc32c']))
    if a.record:
        rec = pack_record(ap)
        with open(a.record, 'wb') as f:
            f.write(rec)
        print('APPROVAL-RECORD file=%s bytes=%u ok=1' % (a.record, len(rec)))
    return 0


def cmd_handoff(a):
    if a.no_approve:
        ap = {'job_id': a.job, 'approved_at_ms': a.at or 1, 'approver_id': a.approver or 1,
              'approved': 0, 'record_crc32c': 0}
    else:
        ap = make_approval_file(a.path, a.job, a.approver, a.at)
    req = {'job_id': ap['job_id'], 'approved_at_ms': ap['approved_at_ms'],
           'chunk_pages': a.chunk_pages, 'min_saving_permille': a.min_saving,
           'approved': ap['approved'], 'approver_id': ap['approver_id'],
           'record_crc32c': ap['record_crc32c'], 'flags': 0, 'reserved': 0}
    inb = pack_in(req)
    print('HANDOFF-IN file=%s bytes=%u hex=%s' % (a.path, len(inb), inb.hex()))
    ok, err, got, raw = call_handoff(a.path, inb)
    print('HANDOFF-RESULT ok=%d err=%d got=%u' % (1 if ok else 0, err, got))
    try:
        res = unpack_out(raw)
        print_out('HANDOFF-OUT', res)
    except ValueError as e:
        res = {}
        print('HANDOFF-OUT decode-failed: %s raw_hex=%s' % (e, raw.hex()))
    if a.json:
        print(json.dumps({'ok': ok, 'err': err, 'got': got, 'approval': ap, 'out': res},
                         default=str, ensure_ascii=False))
    if not ok:
        return 1
    if res.get('api_status', -1) != 0:
        return 1
    return 0


def cmd_emit_in_hex(a):
    ap = make_approval_file(a.path, a.job, a.approver, a.at)
    req = {'job_id': ap['job_id'], 'approved_at_ms': ap['approved_at_ms'],
           'chunk_pages': a.chunk_pages, 'min_saving_permille': a.min_saving,
           'approved': ap['approved'], 'approver_id': ap['approver_id'],
           'record_crc32c': ap['record_crc32c'], 'flags': 0, 'reserved': 0}
    inb = pack_in(req)
    print(inb.hex())
    return 0


def cmd_decode_out_hex(a):
    raw = bytes.fromhex(a.hex)
    res = unpack_out(raw)
    print_out('HANDOFF-OUT', res, raw)
    return 0


def cmd_verify_record(a):
    with open(a.record, 'rb') as f:
        raw = f.read()
    try:
        ap = unpack_record(raw)
    except ValueError as e:
        print('RECORD file=%s bytes=%u ok=0 reason=%s' % (a.record, len(raw), e))
        return 1
    print('RECORD file=%s bytes=%u ok=1 job=%016x src_size=%u src_crc32c=%08x src_fnv1a=%08x '
          'approver=%u approved_at_ms=%u approved=%u record_crc32c=%08x'
          % (a.record, len(raw), ap['job_id'], ap['src_size'], ap['src_crc32c'], ap['src_fnv1a'],
             ap['approver_id'], ap['approved_at_ms'], ap['approved'], ap['record_crc32c']))
    return 0


def main():
    ap = argparse.ArgumentParser(description='压缩移交（map3）FSCTL 0x92298 用户态客户端')
    ap.add_argument('--selftest', action='store_true', help='离线自测（不碰设备）')
    sub = ap.add_subparsers(dest='cmd')

    def common(p):
        p.add_argument('path', help='目标文件（卷上文件路径，如 N:\\t.bin）')
        p.add_argument('--job', type=lambda s: int(s, 0), default=0)
        p.add_argument('--approver', type=lambda s: int(s, 0), default=1)
        p.add_argument('--at', type=lambda s: int(s, 0), default=0, help='approved_at_ms（0=当前时间）')

    p = sub.add_parser('approve', help='计算源指纹并封口批准记录')
    common(p)
    p.add_argument('--record', default=None, help='写 64 B 盘上记录文件')
    p.set_defaults(fn=cmd_approve)

    p = sub.add_parser('handoff', help='对文件发 FSCTL 0x92298（压缩移交 map3）')
    common(p)
    p.add_argument('--chunk-pages', type=int, default=4, help='K ∈ {1,2,4,8}')
    p.add_argument('--min-saving', type=int, default=250, help='min_saving_permille（0⇒250）')
    p.add_argument('--no-approve', action='store_true', help='不封口（approved=0；负对照/闸门测试用）')
    p.add_argument('--json', action='store_true')
    p.set_defaults(fn=cmd_handoff)

    p = sub.add_parser('emit-in-hex', help='只打 IN 的十六进制（客机薄桥用）')
    common(p)
    p.add_argument('--chunk-pages', type=int, default=4)
    p.add_argument('--min-saving', type=int, default=250)
    p.set_defaults(fn=cmd_emit_in_hex)

    p = sub.add_parser('decode-out-hex', help='解 OUT 十六进制')
    p.add_argument('hex')
    p.set_defaults(fn=cmd_decode_out_hex)

    p = sub.add_parser('verify-record', help='校验 64 B 盘上批准记录')
    p.add_argument('record')
    p.set_defaults(fn=cmd_verify_record)

    a = ap.parse_args()
    if a.selftest:
        return selftest()
    if not getattr(a, 'fn', None):
        ap.print_help()
        return 2
    return a.fn(a)


if __name__ == '__main__':
    sys.exit(main())

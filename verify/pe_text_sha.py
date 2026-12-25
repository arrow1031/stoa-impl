#!/usr/bin/env python3
# -*- coding: utf-8 -*-
'''PE 段身份：整文件 sha256 + .text 段 sha256（判“逻辑是否相同”的唯一凭据）。
用法: python verify/pe_text_sha.py <x.sys> [more.sys ...]
输出: <name>  full=<sha16|sha256>  text=<sha16|sha256>  text_off=<off> text_size=<n>
'''
import hashlib, struct, sys, pathlib


def pe_sections(b):
    if b[:2] != b'MZ':
        raise SystemExit('not PE: missing MZ')
    pe = struct.unpack_from('<I', b, 0x3C)[0]
    if b[pe:pe + 4] != b'PE\0\0':
        raise SystemExit('not PE: missing PE signature')
    nsec = struct.unpack_from('<H', b, pe + 6)[0]
    optsz = struct.unpack_from('<H', b, pe + 20)[0]
    base = pe + 24 + optsz
    out = []
    for i in range(nsec):
        o = base + i * 40
        name = b[o:o + 8].split(b'\0')[0].decode('latin-1')
        rawsize, rawptr = struct.unpack_from('<II', b, o + 16)
        out.append((name, rawptr, rawsize))
    return out


def report(p):
    b = pathlib.Path(p).read_bytes()
    full = hashlib.sha256(b).hexdigest()
    text = None
    for name, ptr, size in pe_sections(b):
        if name == '.text':
            text = hashlib.sha256(b[ptr:ptr + size]).hexdigest()
            print('%s  full=%s  full16=%s  text=%s  text16=%s  text_off=%d text_size=%d'
                  % (pathlib.Path(p).name, full, full[:16], text, text[:16], ptr, size))
            return
    print('%s  full=%s  full16=%s  text=<no .text>' % (pathlib.Path(p).name, full, full[:16]))


if __name__ == '__main__':
    for a in sys.argv[1:]:
        report(a)

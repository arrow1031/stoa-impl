# -*- coding: utf-8 -*-
# 解析一条 MFT 记录里的 $FILE_NAME (0x30) 属性：打印 allocated/real size + 名字。
import struct, sys

def dump(path):
    rec = open(path, 'rb').read()
    off = struct.unpack_from('<H', rec, 0x14)[0]
    print('record', path, 'bytes_used', struct.unpack_from('<I', rec, 0x18)[0])
    while off + 8 <= len(rec):
        ty = struct.unpack_from('<I', rec, off)[0]
        if ty == 0xFFFFFFFF:
            break
        ln = struct.unpack_from('<I', rec, off + 4)[0]
        if ln == 0:
            break
        if ty == 0x30:
            vo = struct.unpack_from('<H', rec, off + 0x14)[0]
            v = rec[off + vo: off + ln]
            parent = struct.unpack_from('<Q', v, 0)[0] & 0xFFFFFFFFFFFF
            alloc, real = struct.unpack_from('<QQ', v, 0x28)
            nl = v[0x40]; ns = v[0x41]
            name = v[0x42:0x42 + nl * 2].decode('utf-16-le', 'replace')
            print('  FILE_NAME parent=%d alloc=%d real=%d ns=%d name=%r' % (parent, alloc, real, ns, name))
        if ty == 0x80:
            nonres = rec[off + 8]
            if nonres:
                real = struct.unpack_from('<Q', rec, off + 0x30)[0]
                alloc = struct.unpack_from('<Q', rec, off + 0x28)[0]
                print('  DATA nonresident data_size=%d alloc_size=%d' % (real, alloc))
            else:
                print('  DATA resident len=%d' % struct.unpack_from('<I', rec, off + 0x10)[0])
        off += ln

for p in sys.argv[1:]:
    dump(p)

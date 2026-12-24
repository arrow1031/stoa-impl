# -*- coding: utf-8 -*-
# 生成 705,408 字节的写入测试载荷：现网 stfs.sys (700,288 B) + 5,120 B 尾标。
# 目的：让新文件严格大于原文件已分配的 700,416 B，强制走"扩容 + 改 data run"这条最难的写路径。
import hashlib

orig = open('/root/work/out/stfs.orig.sys', 'rb').read()
assert len(orig) == 700288, len(orig)
TARGET = 705408
marker = b'STFS-PAYLOAD-TRAILER v1 (705408-byte write test payload)\n'
pad = TARGET - len(orig)
body = bytes(((i * 31 + 7) & 0xFF) for i in range(pad - len(marker)))
data = orig + marker + body
assert len(data) == TARGET, len(data)
open('/root/work/out/stfs.new.sys', 'wb').write(data)
print('size  ', len(data))
print('sha256', hashlib.sha256(data).hexdigest())

"""trusted_fs.py — 用 Sleuth Kit(pytsk3) 读客机镜像（信任基准，替代自写解析器）。

为什么要它：自己写的 ntfs.py 在 7 个已知魔数文件里错了 5 个（notepad.exe 读到 PE 中间、
SYSTEM hive 读到 0 B）。夜晚的结论因此一度失真。这里改用成熟实现，读 raw 镜像。

准备（不挂载）：
  qemu-img convert -f vhdx -O raw <vhdx> F:/Workspace/tmp/base.raw
之后所有“某文件在不在/内容是什么/sha 多少”都用它回答。
"""
import sys, os, hashlib
import pytsk3

RAW = r'F:\Workspace\tmp\base.raw'
NTFS_OFF = 239616 * 512

def open_fs(raw=RAW, off=NTFS_OFF):
    return pytsk3.FS_Info(pytsk3.Img_Info(raw), offset=off)

def sha_of(fs, path, chunk=1 << 20):
    f = fs.open(path)
    size = f.info.meta.size
    h = hashlib.sha256(); off = 0
    while off < size:
        b = f.read_random(off, min(chunk, size - off))
        if not b: break
        h.update(b); off += len(b)
    return size, h.hexdigest()

def head(fs, path, n=4):
    f = fs.open(path)
    return f.info.meta.size, f.read_random(0, n)

if __name__ == '__main__':
    fs = open_fs()
    if len(sys.argv) > 1 and sys.argv[1] == 'ls':
        for e in fs.open_dir(sys.argv[2] if len(sys.argv) > 2 else '/'):
            if e.info and e.info.name and e.info.name.name:
                print(e.info.name.name.decode('utf-8', 'replace'))
    elif len(sys.argv) > 1:
        for p in sys.argv[1:]:
            try:
                size, h = sha_of(fs, p)
                _, hd = head(fs, p)
                print('%-44s %10d B  head=%-8r sha=%s' % (p, size, hd, h[:16]))
            except Exception as e:
                print('%-44s ERR %s' % (p, str(e)[:60]))
    else:
        print(__doc__)
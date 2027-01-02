"""flash_guest.py — 把宿主文件写进客机镜像（不挂载），并按目录定位。

2026-12-11 教训：旧版按**文件名**找（MFT 扫描），不看目录 ⇒ 两个同名文件只命中第一个，
第二条路径没被写却照样报 OK。这里改成：解析父目录名，只在“名字+父目录”都匹配的记录上写。

用法：python flash_guest.py <镜像> <宿主文件> <目录名:文件名> ...
例：  python flash_guest.py base.vhdx stfs.sys stfs:stfs.sys drivers:stfs.sys
"""
import sys, hashlib
sys.path.insert(0, r'F:\Workspace\nxfs-impl-wt-rename\tools')
from guestfs import GuestFS

def parent_names(g):
    """mft -> 自己的名字（用来判定“父目录叫什么”）。"""
    idx = g.index()
    by_mft = {}
    for nm, hits in idx.items():
        for i, parent in hits:
            by_mft.setdefault(i, nm)
    return by_mft, idx

def main(argv):
    if len(argv) < 4:
        print(__doc__); return 2
    img, src = argv[1], argv[2]
    specs = argv[3:]
    data = open(src, 'rb').read()
    want = hashlib.sha256(data).hexdigest()
    print('source %s  %d B  sha=%s' % (src, len(data), want[:16]))
    g = GuestFS(img, writable=True)
    by_mft, idx = parent_names(g)
    rc = 0
    for spec in specs:
        dirname, _, fname = spec.partition(':')
        if not fname:
            print('  规格错误（要 目录名:文件名）: %s' % spec); rc = 1; continue
        cands = []
        for i, parent in idx.get(fname.lower(), []):
            if by_mft.get(parent, '').lower() == dirname.lower():
                cands.append((i, parent))
        if not cands:
            print('  %-30s 在目录 %s 下找不到 => 拒绝（不回退到同名文件）' % (fname, dirname)); rc = 1; continue
        if len(cands) > 1:
            print('  %-30s 命中 %d 个（%r）=> 拒绝，要求唯一' % (fname, len(cands), cands)); rc = 1; continue
        i, parent = cands[0]
        rec = g.fs.get_record(i)
        alloc = g.fs._attrs(rec)
        al = 0
        for a in alloc:
            if a['type'] == 0x80:
                o = a['off']
                al = (g.fs.read_data(rec) and len(g.fs.read_data(rec))) if rec[o+8] == 0 else __import__('ntfs').u64(rec, o + 0x28)
                break
        print('  %-30s 父目录 MFT=%-7d 文件 MFT=%-7d alloc=%d' % (dirname + ':' + fname, parent, i, al))
        if len(data) > al:
            print('    FAIL 新内容 %d > alloc %d' % (len(data), al)); rc = 1; continue
        g.fs.write_data_inplace(rec, data)
        back = g.fs.read_data(g.fs.get_record(i))
        print('    写入并自读复核: %s' % ('OK' if hashlib.sha256(back).hexdigest() == want else 'MISMATCH'))
    g.close()
    print('注意：自读复核走的是同一个解析器；请再用 trusted_fs.py 独立复核。')
    return rc

if __name__ == '__main__':
    sys.exit(main(sys.argv))
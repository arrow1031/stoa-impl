"""guestfs.py — 把 VHDX 里的 Windows 盘当成一个文件系统来读写（不挂载）。

为什么：人类定调「不要再挂载」。挂载会让宿主存储栈累积上万条错误。
这里用 vhdx.py 读块、ntfs.py 解 NTFS，做到「按名字读/写文件」。

能力边界：
  · 读：任意文件（常驻/非驻留）；
  · 写：**原地覆盖**，新内容长度必须 ≤ 原文件的分配大小（AllocatedSize）；
    因此写脚本时要用 rem 行补足到原长度，否则尾部会残留旧内容。
  · 不建文件、不删文件、不改目录项（那需要改 MFT 与目录索引，风险高，另立）。
"""
import struct, sys
sys.path.insert(0, r'F:\Workspace\nxfs-impl-wt-rename\tools')
from vhdx import VHDX
from ntfs import NTFS, u16, u32, u64

BASIC_DATA = 'ebd0a0a2-b9e5-4433-87c0-68b6b72699c7'

def _guid(b):
    return '%08x-%04x-%04x-%s-%s' % (struct.unpack_from('<I', b, 0)[0],
        struct.unpack_from('<H', b, 4)[0], struct.unpack_from('<H', b, 6)[0], b[8:10].hex(), b[10:16].hex())

class GuestFS:
    def __init__(self, image, writable=False):
        self.v = VHDX(image, writable=writable)
        hdr = self.v.read(512, 92)
        if hdr[0:8] != b'EFI PART':
            raise ValueError('not GPT')
        ent_lba = u64(hdr, 72); num = u32(hdr, 80); esz = u32(hdr, 84)
        tbl = self.v.read(ent_lba * 512, num * esz)
        lba = None
        for i in range(num):
            e = tbl[i*esz:(i+1)*esz]
            if e[:16] == bytes(16): continue
            nm = e[56:128].decode('utf-16-le', errors='ignore').rstrip('\x00')
            if nm.startswith('StFS:'):
                continue   # StFS 分区（basic data + StFS 标识）；不是 NTFS 分区
            if _guid(e[:16]) == BASIC_DATA:
                lba = u64(e, 32); break
        if lba is None: raise ValueError('no basic data partition')
        self.fs = NTFS(self.v, lba)
        self._by_name = None

    def _names(self, rec):
        out = []
        for a in self.fs._attrs(rec):
            if a['type'] != 0x30: continue
            o = a['off']
            if rec[o+8] != 0: continue
            vl = u32(rec, o+0x10); vo = u16(rec, o+0x14)
            vv = rec[o+vo:o+vo+vl]
            if len(vv) < 0x42: continue
            nl = vv[0x40]
            out.append(((u64(vv, 0) & 0x0000FFFFFFFFFFFF), vv[0x42:0x42+nl*2].decode('utf-16-le', 'replace')))
        return out

    def index(self):
        if self._by_name is not None: return self._by_name
        self.fs.get_record(0)
        total = sum(r[2] for r in self.fs._mft_runs) * self.fs.cluster // self.fs.rec_size
        idx = {}
        errs = 0
        for i in range(total):
            # ★2026-12-11：原来是 except: break —— 一条记录解析失败就中止**整个扫描**，
            #   于是 MFT 号靠后的文件（例如 C:\stfs 里新写进去的脚本、驱动）全都进不了索引，
            #   按名字写就会写到别的同名文件上。改成跳过继续，并统计失败数。
            try:
                rec = self.fs.get_record(i)
            except Exception:
                errs += 1
                continue
            if rec[0:4] != b'FILE': continue
            for parent, nm in self._names(rec):
                # ★2026-12-11：原来按“全大写”过滤 8.3 别名 —— 错，真实文件名也可以全大写
                #   （WR_LOAD.CMD 就这样被漏掉）。8.3 别名的特征是名字里带 '~'。
                if '~' in nm: continue
                idx.setdefault(nm.lower(), []).append((i, parent))
        if errs:
            print('index: %d 条记录解析失败（已跳过）' % errs)
        self._by_name = idx
        return idx


    def lookup_path(self, path):
        """按完整路径定位（★2026-12-11：不能只按文件名找 —— 同名文件很多，
        例如 notepad.exe 在 system32 是 364544 B、在别处是 463872 B）���
        返回 (mft, 记录)。根目录 MFT 固定为 5。
        """
        parts = [x for x in path.replace('\\', '/').split('/') if x]
        idx = self.index()
        children = {}
        for nm, hits in idx.items():
            for i, parent in hits:
                children.setdefault(parent, []).append((nm, i))
        cur = 5
        for part in parts:
            want = part.lower()
            nxt = None
            for nm, i in children.get(cur, []):
                if nm.lower() == want:
                    nxt = i
                    break
            if nxt is None:
                raise FileNotFoundError(path)
            cur = nxt
        return cur, self.fs.get_record(cur)

    def find(self, name):
        idx = self.index()
        for i, parent in idx.get(name.lower(), []):
            rec = self.fs.get_record(i)
            if rec[0:4] == b'FILE':
                return i, rec
        raise FileNotFoundError(name)

    def read(self, name):
        i, rec = self.find(name)
        return self.fs.read_data(rec)

    def allocated(self, name):
        i, rec = self.find(name)
        for a in self.fs._attrs(rec):
            if a['type'] != 0x80: continue
            o = a['off']
            if rec[o+8] == 0:
                return u32(rec, o+0x10)
            return u64(rec, o+0x28)
        return 0

    def write_inplace(self, name, data):
        i, rec = self.find(name)
        alloc = self.allocated(name)
        if len(data) > alloc:
            raise ValueError('%s: data %d > allocated %d（原地写不能变长）' % (name, len(data), alloc))
        self.fs.write_data_inplace(rec, data)
        return len(data), alloc

    def close(self):
        self.v.close()
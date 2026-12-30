# ntfs.py — 在 NTFS 卷上按路径读写文件（不挂载）。
# 配套 vhdx.py：它负责按 BAT 读写 VHDX 块，这里负责 NTFS 语义。
# 边界：只做同名同尺寸覆盖；不支持建/删文件、不支持压缩/加密。
import struct

ATTR_DATA = 0x80
ATTR_END = 0xFFFFFFFF
ZERO = bytes(1)

def u16(b, o): return struct.unpack_from('<H', b, o)[0]
def u32(b, o): return struct.unpack_from('<I', b, o)[0]
def u64(b, o): return struct.unpack_from('<Q', b, o)[0]

class NTFS:
    def __init__(self, disk, part_lba=0):
        self.d = disk
        bs = disk.read(part_lba * 512, 512)
        if bs[3:11] != b'NTFS    ':
            raise ValueError('not ntfs: %r' % bs[3:11])
        self.part_off = part_lba * 512
        self.bps = u16(bs, 0x0B)
        self.spc = bs[0x0D]
        self.cluster = self.bps * self.spc
        self.mft_lcn = u64(bs, 0x30)
        self.rec_size = 1024 if bs[0x40] > 0 else (1 << (-bs[0x40]))
        self._mft_runs = None

    def lcn_off(self, lcn): return self.part_off + lcn * self.cluster
    def read_clusters(self, lcn, n): return self.d.read(self.lcn_off(lcn), n * self.cluster)
    def write_clusters(self, lcn, data): self.d.write(self.lcn_off(lcn), data)

    def _attrs(self, rec):
        if rec[0:4] != b'FILE': return []
        off = u16(rec, 0x14); out = []
        while off + 8 <= len(rec):
            typ = u32(rec, off)
            if typ == ATTR_END: break
            ln = u32(rec, off + 4)
            if ln == 0 or off + ln > len(rec): break
            nl = rec[off + 9]; no = u16(rec, off + 10)
            nm = rec[off+no:off+no+nl*2].decode('utf-16-le', 'replace') if nl else ''
            out.append({'type': typ, 'nonres': rec[off+8], 'off': off, 'len': ln, 'name': nm})
            off += ln
        return out

    def runs(self, rec, name=''):
        for a in self._attrs(rec):
            if a['type'] != ATTR_DATA or a['name'] != name: continue
            o = a['off']
            if rec[o+8] == 0: return None
            ro = u16(rec, o + 0x20)
            pos = o + ro; vcn = 0; lcn = 0; rs = []
            while pos < o + a['len']:
                h = rec[pos]; pos += 1
                if h == 0: break
                ls = h & 0x0F; os_ = h >> 4
                rl = int.from_bytes(rec[pos:pos+ls], 'little'); pos += ls
                if os_:
                    dd = int.from_bytes(rec[pos:pos+os_], 'little', signed=True); pos += os_
                    lcn += dd; rs.append((vcn, lcn, rl))
                else:
                    rs.append((vcn, None, rl))
                vcn += rl
            return rs
        return None

    def _rec_at(self, lcn): return self.read_clusters(lcn, 1)[:self.rec_size]

    def get_record(self, idx):
        if self._mft_runs is None:
            self._mft_runs = self.runs(self._rec_at(self.mft_lcn))
        want = idx * self.rec_size
        for vcn, lcn, rl in self._mft_runs:
            base = vcn * self.cluster; size = rl * self.cluster
            if base <= want < base + size:
                return self.d.read(self.lcn_off(lcn) + (want - base), self.rec_size)
        raise ValueError('mft rec %d not mapped' % idx)

    def read_data(self, rec, name=''):
        for a in self._attrs(rec):
            if a['type'] != ATTR_DATA or a['name'] != name: continue
            o = a['off']
            if rec[o+8] == 0:
                vl = u32(rec, o+0x10); vo = u16(rec, o+0x14)
                return rec[o+vo:o+vo+vl]
            vl = u64(rec, o+0x30)
            buf = bytearray()
            for vcn, lcn, rl in self.runs(rec, name):
                buf += self.read_clusters(lcn, rl) if lcn is not None else bytes(rl * self.cluster)
            return bytes(buf[:vl])
        return None

    def write_data_inplace(self, rec, data, name=''):
        for a in self._attrs(rec):
            if a['type'] != ATTR_DATA or a['name'] != name: continue
            o = a['off']
            if rec[o+8] == 0: raise ValueError('resident data, need mft patch')
            alloc = u64(rec, o+0x28)
            if len(data) > alloc: raise ValueError('data %d > allocated %d' % (len(data), alloc))
            pos = 0
            for vcn, lcn, rl in self.runs(rec, name):
                if lcn is None: raise ValueError('sparse run')
                cap = rl * self.cluster
                take = min(cap, len(data) - pos)
                if take <= 0: break
                chunk = data[pos:pos+take]
                if take < cap: chunk = chunk + bytes(cap - take)
                self.write_clusters(lcn, chunk)
                pos += take
            if pos < len(data): raise ValueError('runs too short')
            return
        raise ValueError('no DATA attr')

    def _index_entries(self, rec):
        ents = []
        for a in self._attrs(rec):
            if a['type'] == 0x90:
                buf = rec[a['off']:a['off']+a['len']]
                # INDEX_ROOT 常驻：+0x10 是 index root 头(16B)，+0x20 是 INDEX_HEADER(16B)，
                # 条目从 0x20 + EntriesOffset 开始。
                eo = u32(buf, 0x20)
                walk(buf, 0x20 + eo, ents)
            elif a['type'] == 0xA0:
                for vcn, lcn, rl in (self.runs(rec, a['name']) or []):
                    if lcn is None: continue
                    buf = self.read_clusters(lcn, rl)
                    p = 0
                    while p + 0x18 <= len(buf):
                        if buf[p:p+4] != b'INDX': p += self.cluster; continue
                        io = u32(buf, p + 0x18)
                        walk(buf, p + io + 0x18, ents)
                        p += self.cluster
        return ents

    def lookup(self, path):
        parts = [x for x in path.replace(chr(92), '/').split('/') if x]
        idx = 5; rec = self.get_record(idx)
        for i, want in enumerate(parts):
            hit = None
            for name, ref in self._index_entries(rec):
                if name.lower() == want.lower(): hit = ref & 0x0000FFFFFFFFFFFF; break
            if hit is None: raise FileNotFoundError('/' + '/'.join(parts[:i]) + ' -> ' + want)
            idx = hit; rec = self.get_record(idx)
        return idx, rec

def walk(buf, pos, out):
    while pos + 0x10 <= len(buf):
        elen = u16(buf, pos + 8); nl = buf[pos + 10]
        if elen < 0x10 or pos + elen > len(buf): break
        nm = buf[pos+0x10:pos+0x10+nl*2].decode('utf-16-le', 'replace')
        if nm: out.append((nm, u64(buf, pos)))
        pos += elen
# img-sys-sha.py — 不挂载、不用 nbd，直接从 VHDX 里读出某个 NTFS 路径的 sha256
#
# 为什么：装置每轮要证明「客机实际加载的是哪个 .sys」。挂载 VHDX 会拖垮宿主存储栈，
# qemu-nbd 会碰块设备（WSL 里 modprobe 还要 root 密码，非交互跑不了），所以这里走纯用户态：
# VHDX 的分区 -> NTFS 的 $MFT/$I30 -> 文件内容，全程不挂载。
#
# ★2026-12-14 21:3x（task-112 修复）：**读磁盘那一层换成 qemu 的 VHDX 实现（qemu-io）**。
#   原来这里自己按 VHDX BAT 表算「块号 -> 文件偏移」，在 win11-baked.vhdx 上**读错了内容**，
#   而且读错得极其像成功：size 完全正确（663936 B）、exit 0、输出 OK —— 这是最危险的一种错。
#   证据（同一镜像、同一条命令、连续 12 次全部一致）：
#     · 本脚本（旧版自己算 BAT）  ->  bfe659fb…，首字节 00 00（根本不是 PE）
#     · Windows VHDX 驱动（只读挂载）->  45aafe1a…，首字节 4d 5a 78 00（MZ，正常 PE）
#     · 裸卷读（\\.\P: 按同一簇号读）->  45aafe1a…（与 Windows 一致）
#     · qemu（qemu-io -f vhdx，独立实现）-> 45aafe1a…（与 Windows 一致）
#   ⇒ 两个独立实现都说同一个答案，只有这里自算的 BAT 偏移说另一个 ⇒ 错在这一层，不在 NTFS 解析
#     （$MFT 记录号与 fsutil 报的 0x1c3c3 逐位相同，文件大小/时间戳也与挂载视图一致）。
#   ⇒ 修法：**不再自己算块映射**，把虚拟磁盘读变成 qemu-io 的 read；NTFS 解析保持原样。
#     qemu 是装置本来就依赖的（qemu-system/qemu-img 同目录），不是新引入的外部件，也不起 VM。
#   ★另加一道**自证**：读出来的内容必须是 PE（MZ + PE\0\0），否则报 ERR 退出 1 —— 
#     宁可说「我读不出来」，也不许再把错内容当成 sha 交出去（今晚的教训：读错得像成功）。
#
# 用法: python img-sys-sha.py <vhdx> <ntfs路径>
# 输出: OK sha256=<hex> size=<n> path=<p> part_lba=<n> part=p<n> pe_ts=<hex> (一定有 pe_ts，用来认件)
# 失败: ERR <类型>: <原因>   (退出码 1)
#
# 验证（2026-12-14 21:3x，win11-baked.vhdx，含修复后的对拍）：
#   · NTFS 分区起点 122683392（LBA 239616）——与 GPT 直读、7-Zip 独立解析一致；
#   · /Windows/System32/config/SYSTEM 取出 11010048 B、regf 签名、hive 校验和自校验通过；
#   · /Windows/System32/drivers/stfs.sys：修复前 bfe659fb（错），修复后 45aafe1a（= Windows 挂载读 = 裸卷读）；
#   · 取不出的路径（如 /stfs 大目录的子项）如实 ERR，不再返回 0 字节或旧内容。
#
# 局限：只支持非差分 VHDX（差分由 qemu-img info 的 backing 判定后拒绝）；NTFS 只读；不解压缩/加密属性。
import hashlib, json, os, struct, subprocess, sys, tempfile

CHUNK = 64 << 10         # 小读按 64 KiB 取块缓存（起一个 qemu-io 才 40 ms，别为读 1 KiB 拉 2 MiB）
QEMU_DIRS = [
    os.environ.get('STFS_QEMU_DIR', ''),
    r'F:\Workspace\.tools\qemu',
]
NTFS_SIG = b'NTFS' + b' ' * 4


def u16(b, o): return struct.unpack_from('<H', b, o)[0]
def u32(b, o): return struct.unpack_from('<I', b, o)[0]
def u64(b, o): return struct.unpack_from('<Q', b, o)[0]


def find_qemu(exe):
    for d in QEMU_DIRS:
        if not d:
            continue
        p = os.path.join(d, exe)
        if os.path.exists(p):
            return p
    raise FileNotFoundError('qemu helper not found: ' + exe + '（给 STFS_QEMU_DIR 指目录）')


class VHDX:
    """只读虚拟磁盘：块映射交给 qemu（qemu-io），这里只做按块缓存。

    为什么不用自算 BAT：2026-12-14 实测它在 win11-baked.vhdx 上把「块号 -> 文件偏移」算错，
    读回的是同一尺寸的旧/无关内容（size 对、sha 错 ⇒ 看起来像成功）。qemu 的 VHDX 实现与
    Windows VHDX 驱动、裸卷读三方一致，所以这里以它为准。
    """

    def __init__(self, path):
        self.path = path
        self.qemu_io = find_qemu('qemu-io.exe')
        self.qemu_img = find_qemu('qemu-img.exe')
        info = _qemu_img_info(self.qemu_img, path)
        self.size = int(info['virtual-size'])
        if info.get('backing-filename') or info.get('full-backing-filename'):
            raise ValueError('differencing vhdx not supported')
        if info.get('format') not in (None, 'vhdx'):
            raise ValueError('not a vhdx: format=%r' % (info.get('format'),))
        self._cache = {}
        self._order = []

    def _chunk(self, ci):
        if ci in self._cache:
            return self._cache[ci]
        off = ci * CHUNK
        ln = min(CHUNK, self.size - off)
        if ln <= 0:
            raise ValueError('read past end of virtual disk')
        data = _qemu_io_read(self.qemu_io, self.path, off, ln)
        if len(data) != ln:
            raise ValueError('qemu-io short read: want %d got %d at %d' % (ln, len(data), off))
        self._cache[ci] = data
        self._order.append(ci)
        while len(self._order) > 16:           # 16 块 = 1 MiB 上限
            self._cache.pop(self._order.pop(0), None)
        return data

    def read(self, virt_off, length):
        if virt_off < 0 or virt_off + length > self.size:
            raise ValueError('read out of range: off=%d len=%d size=%d' % (virt_off, length, self.size))
        if length >= CHUNK:                    # 大读（文件内容/run 表）一次读完，走缓存是纯亏
            data = _qemu_io_read(self.qemu_io, self.path, virt_off, length)
            if len(data) != length:
                raise ValueError('qemu-io short read: want %d got %d at %d' % (length, len(data), virt_off))
            return data
        buf = bytearray()
        pos, left = virt_off, length
        while left > 0:
            ci = pos // CHUNK
            inb = pos % CHUNK
            take = min(left, CHUNK - inb)
            buf += self._chunk(ci)[inb:inb + take]
            pos += take
            left -= take
        return bytes(buf)

    def close(self):
        self._cache.clear()
        self._order = []


def _run(argv):
    p = subprocess.run(argv, capture_output=True, text=True)
    return p


def _qemu_img_info(qemu_img, path):
    p = _run([qemu_img, 'info', '-f', 'vhdx', '--output=json', path])
    if p.returncode != 0:
        raise ValueError('qemu-img info failed: ' + (p.stderr or p.stdout).strip()[:300])
    try:
        info = json.loads(p.stdout)
    except Exception as ex:
        raise ValueError('qemu-img info json: %s' % ex)
    # qemu 把真实格式放在顶层；带 children 的版本里顶层也有 format/virtual-size
    if 'virtual-size' not in info:
        raise ValueError('qemu-img info: no virtual-size')
    return info


def _qemu_io_read(qemu_io, path, off, length):
    """用 qemu-io 读一段虚拟磁盘；解析它 `read -v` 的十六进制转储。

    转储格式（每行 16 字节）:  `<off>:  xx xx ... xx  <ascii>`；十六进制区固定 48 列，
    为免把 ascii 当十六进制，这里逐组按 'xx ' 三字符解析，遇到不合法就停。"""
    p = _run([qemu_io, '-r', '-f', 'vhdx', '-c', 'read -v %d %d' % (off, length), path])
    if p.returncode != 0:
        raise ValueError('qemu-io read failed: ' + (p.stderr or p.stdout).strip()[:300])
    hexs = []
    for line in p.stdout.splitlines():
        i = line.find(':')
        if i < 0:
            continue
        try:
            int(line[:i].strip(), 16)
        except ValueError:
            continue
        # 十六进制区：每字节 3 列（'xx '），定宽 48 列（16 字节）；末行更短，取到 ascii 之前即可
        field = line[i + 1:i + 51]     # ':' 后 2 空格 + 48 列十六进制 = 50 字符
        hexs.append(field.replace(' ', ''))
    try:
        return bytes.fromhex(''.join(hexs))
    except ValueError as ex:
        raise ValueError('qemu-io hexdump unparsable: %s' % ex)


class NTFS:
    """在 NTFS 卷上按路径只读取文件（不挂载）。"""

    ATTR_DATA = 0x80
    ATTR_END = 0xFFFFFFFF

    def __init__(self, disk, part_lba):
        self.d = disk
        bs = disk.read(part_lba * 512, 512)
        if bs[3:11] != NTFS_SIG:
            raise ValueError('partition is not NTFS')
        self.part_off = part_lba * 512
        self.bps = u16(bs, 0x0B)
        self.spc = bs[0x0D]
        self.cluster = self.bps * self.spc
        self.mft_lcn = u64(bs, 0x30)
        self.rec_size = 1024 if bs[0x40] > 0 else (1 << (-bs[0x40]))
        self._mft_runs = None

    def lcn_off(self, lcn): return self.part_off + lcn * self.cluster
    def read_clusters(self, lcn, n): return self.d.read(self.lcn_off(lcn), n * self.cluster)

    def _attrs(self, rec):
        if rec[0:4] != b'FILE':
            return []
        off = u16(rec, 0x14)
        out = []
        while off + 8 <= len(rec):
            typ = u32(rec, off)
            if typ == self.ATTR_END:
                break
            ln = u32(rec, off + 4)
            if ln == 0 or off + ln > len(rec):
                break
            nl = rec[off + 9]
            no = u16(rec, off + 10)
            nm = rec[off + no:off + no + nl * 2].decode('utf-16-le', 'replace') if nl else ''
            out.append({'type': typ, 'nonres': rec[off + 8], 'off': off, 'len': ln, 'name': nm})
            off += ln
        return out

    def runs_attr(self, rec, at):
        """非驻留属性的 data run 表（$DATA 与 $I30 的 INDEX_ALLOCATION 都走这里）。"""
        o = at['off']
        if rec[o + 8] == 0:
            return None
        pos = o + u16(rec, o + 0x20)
        vcn = 0
        lcn = 0
        rs = []
        while pos < o + at['len']:
            h = rec[pos]
            pos += 1
            if h == 0:
                break
            ls = h & 0x0F
            os_ = h >> 4
            rl = int.from_bytes(rec[pos:pos + ls], 'little')
            pos += ls
            if os_:
                dd = int.from_bytes(rec[pos:pos + os_], 'little', signed=True)
                pos += os_
                lcn += dd
                rs.append((vcn, lcn, rl))
            else:
                rs.append((vcn, None, rl))
            vcn += rl
        return rs

    def attr_data(self, rec, at):
        """取属性内容；非驻留按 real size 截断（allocated 通常更大）。"""
        o = at['off']
        if rec[o + 8] == 0:
            vl = u32(rec, o + 0x10)
            vo = u16(rec, o + 0x14)
            return rec[o + vo:o + vo + vl]
        buf = bytearray()
        for vcn, lcn, rl in (self.runs_attr(rec, at) or []):
            buf += self.read_clusters(lcn, rl) if lcn is not None else bytes(rl * self.cluster)
        return bytes(buf[:u64(rec, o + 0x30)])

    def _rec_at(self, lcn): return self.read_clusters(lcn, 1)[:self.rec_size]

    def get_record(self, idx):
        if self._mft_runs is None:
            rec0 = self._rec_at(self.mft_lcn)
            for at in self._attrs(rec0):
                if at['type'] == self.ATTR_DATA and at['name'] == '':
                    self._mft_runs = self.runs_attr(rec0, at)
                    break
            if not self._mft_runs:
                raise ValueError('cannot parse $MFT run list')
        want = idx * self.rec_size
        for vcn, lcn, rl in self._mft_runs:
            base = vcn * self.cluster
            size = rl * self.cluster
            if base <= want < base + size:
                return self.d.read(self.lcn_off(lcn) + (want - base), self.rec_size)
        raise ValueError('mft rec %d not mapped' % idx)

    def all_attrs(self, idx, want_types, depth=0, seen=None):
        """收集属性；$ATTRIBUTE_LIST(0x20) 指向的扩展记录一并展开。
        大目录（Windows / System32 / drivers）的 $I30 就在扩展记录里，不展开就查不到子项。"""
        if seen is None:
            seen = set()
        if idx in seen or depth > 3:
            return []
        seen.add(idx)
        rec = self.get_record(idx)
        out = [(rec, at) for at in self._attrs(rec)]
        alist = [x for x in out if x[1]['type'] == 0x20]
        if not alist:
            return out
        data = self.attr_data(alist[0][0], alist[0][1])
        pos = 0
        while pos + 0x18 <= len(data):
            typ = u32(data, pos)
            ln = u16(data, pos + 4)
            if ln < 0x18:
                break
            ref = u64(data, pos + 0x10) & 0xFFFFFFFFFFFF
            if typ in want_types and ref != idx:
                out += self.all_attrs(ref, want_types, depth + 1, seen)
            pos += ln
        return out

    def _walk_index(self, buf, pos, out):
        while pos + 0x18 <= len(buf):
            elen = u16(buf, pos + 8)
            if elen < 0x18 or pos + elen > len(buf):
                break
            flags = u16(buf, pos + 12)
            # 末尾条目（flags & 0x02）可能只有子节点指针、没有 key：长度不足 0x58 就跳过
            if elen >= 0x58:
                key = pos + 0x10
                nl = buf[key + 0x40]
                s = key + 0x42          # 实测：本卷 FILE_NAME 的定长部分就是 0x42 字节
                e = s + nl * 2
                if nl and e <= len(buf):
                    out.append((buf[s:e].decode('utf-16-le', 'replace'), u64(buf, pos) & 0xFFFFFFFFFFFF))
            if flags & 0x02:
                break
            pos += elen

    def entries(self, idx):
        """列目录项：INDEX_ROOT(0x90) 常驻 + INDEX_ALLOCATION(0xA0) 各 INDX 块。"""
        out = []
        for rec, at in self.all_attrs(idx, (0x90, 0xA0)):
            o = at['off']
            if at['type'] == 0x90:
                buf = rec[o:o + at['len']]
                vo = u16(buf, 0x14)
                ih = vo + 0x10
                self._walk_index(buf, ih + u32(buf, ih), out)
            elif at['type'] == 0xA0:
                for vcn, lcn, rl in (self.runs_attr(rec, at) or []):
                    if lcn is None:
                        continue
                    blk = self.read_clusters(lcn, rl)
                    p = 0
                    while p + 0x18 <= len(blk):
                        if blk[p:p + 4] != b'INDX':
                            p += self.cluster
                            continue
                        self._walk_index(blk, p + 0x18 + u32(blk, p + 0x18), out)
                        p += self.cluster
        return out

    def lookup(self, path):
        parts = [x for x in path.replace(chr(92), '/').split('/') if x]
        idx = 5
        for i, want in enumerate(parts):
            hit = None
            for nm, ref in self.entries(idx):
                if nm.lower() == want.lower():
                    hit = ref
                    break
            if hit is None:
                raise FileNotFoundError('not found: /' + '/'.join(parts[:i + 1]))
            idx = hit
        return idx

    def read_file(self, path):
        idx = self.lookup(path)
        for rec, at in self.all_attrs(idx, (0x80,)):
            if at['type'] == 0x80 and at['name'] == '':
                return self.attr_data(rec, at)
        raise ValueError('no $DATA for ' + path)


def gpt_entries(disk):
    """列出 GPT 分区项：(序号, 类型 GUID 原始字节, 起始 LBA, 结束 LBA)。"""
    hdr = disk.read(512, 512)
    if hdr[0:8] != b'EFI PART':
        raise ValueError('no GPT header at LBA1')
    ent_lba = u64(hdr, 0x48)
    n = u32(hdr, 0x50)
    esz = u32(hdr, 0x54)
    if esz < 128 or n == 0 or n > 256:
        raise ValueError('bad GPT entry array')
    out = []
    for i in range(n):
        e = disk.read(ent_lba * 512 + i * esz, esz)
        if e == bytes(esz):
            continue
        first = u64(e, 0x20)
        last = u64(e, 0x28)
        if last <= first:
            continue
        out.append((i + 1, e[0:16], first, last))
    return out


# 这些 GPT 类型**永远不是** Windows 系统分区。WinRE 恢复分区（本镜像 870318080 B ≈ 830 MB）
# 也是 NTFS —— 旧规则「挑第一个 NTFS」或「挑最大 NTFS」都可能落到它/落空，读出来是空或旧数据。
NOT_SYSTEM_TYPES = {
    bytes.fromhex('28732ac11ff8d211ba4b00a0c93ec93b'),  # EFI System
    bytes.fromhex('16e3c9e35c0bb84d817df92df00215ae'),  # Microsoft Reserved
    bytes.fromhex('a4bb94ded106404da16abfd50179d6ac'),  # Windows Recovery (WinRE)
}


def find_system_partition(disk):
    """挑**真正带 Windows 的那个** NTFS 分区，返回 (起始 LBA, 分区序号, 分区字节数)。

    两道关：① 按 GPT 类型 GUID 排除 EFI/MSR/WinRE；② NTFS 层探针——能不能读到
    /Windows/System32/config/SYSTEM。只有两道都过的才算，**不再**用「最大/第一个 NTFS」。
    2026-12-14：本镜像 p1=EFI(100MB) p2=MSR(16MB) p3=Windows(127GiB) p4=WinRE(830MB)，
    正确答案是 p3（offset 122683392 = LBA 239616）。
    """
    tried = []
    for idx, tguid, first, last in gpt_entries(disk):
        size = (last - first + 1) * 512
        if tguid in NOT_SYSTEM_TYPES:
            tried.append('p%d=skip(gpt-type)' % idx)
            continue
        if disk.read(first * 512, 512)[3:11] != NTFS_SIG:
            tried.append('p%d=skip(not-ntfs)' % idx)
            continue
        try:
            NTFS(disk, first).lookup('/Windows/System32/config/SYSTEM')
        except Exception as ex:
            tried.append('p%d=skip(%s)' % (idx, type(ex).__name__))
            continue
        return first, idx, size
    raise ValueError('no partition carries Windows/System32/config/SYSTEM [' + ', '.join(tried) + ']')


PE_EXTS = ('.sys', '.exe', '.dll', '.efi')


def identity(path, data):
    """给「这是不是你以为的那个文件」一个可核的身份串（读错的内容绝不许当成 sha 交出去）。

    对 PE 件（.sys/.exe/.dll/.efi）**强制**校验：没有 MZ / PE 签名就抛 ValueError。
    其它文件只报首 4 字节 magic（例如 SYSTEM hive 的 'regf'、$MFT 的 'FILE'）——
    注意：magic 只证明「读到了某种东西」，不证明「读对了东西」；读对与否由 image-sys 两个读器对拍判。
    返回 (identity_str, 说明)。"""
    if path.lower().endswith(PE_EXTS):
        if len(data) < 0x40 or data[0:2] != b'MZ':
            raise ValueError('not a PE: no MZ magic (first bytes %s)' % data[:8].hex())
        e = u32(data, 0x3C)
        if e + 0x40 > len(data) or data[e:e + 4] != b'PE\x00\x00':
            raise ValueError('not a PE: bad e_lfanew/PE signature (0x%x)' % e)
        return ('pe_ts=0x%08x size_of_image=%d sections=%d'
                % (u32(data, e + 8), u32(data, e + 0x38), u16(data, e + 6)))
    return 'magic=%s' % data[:4].hex()


def main(argv):
    if len(argv) < 3:
        print('usage: img-sys-sha.py <vhdx> <ntfs-path>')
        return 2
    img = argv[1]
    path = argv[2]
    disk = None
    try:
        disk = VHDX(img)
        lba, partno, partsize = find_system_partition(disk)
        fs = NTFS(disk, lba)
        data = fs.read_file(path)
        ident = identity(path, data)
        print('OK sha256=%s size=%d path=%s part=p%d part_lba=%d part_size=%d %s'
              % (hashlib.sha256(data).hexdigest(), len(data), path, partno, lba, partsize, ident))
        return 0
    except Exception as e:
        print('ERR %s: %s' % (type(e).__name__, e))
        return 1
    finally:
        if disk is not None:
            try:
                disk.close()
            except Exception:
                pass


if __name__ == '__main__':
    sys.exit(main(sys.argv))

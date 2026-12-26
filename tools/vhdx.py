"""vhdx.py — 直接按 VHDX 的 BAT 表读写虚拟磁盘（不挂载）。

为什么：人类定调「不要再挂载」。挂载 vhdx 会拖垮宿主存储栈（FilterManager 上万条错误、
卷号到 1713）。所以这里自己解析 VHDX 动态格式：
  · 头（0x10000/0x20000）→ 元数据区 → BAT；
  · BAT 每项 8 字节：低 3 位是状态，高位是文件内偏移（单位 MB）。
  · 只写「已存在块」（状态 6）→ 原地覆盖，不分配、不改元数据。

局限（写清楚，免得以后误用）：
  · 只支持动态 VHDX（不是 fixed / differencing）；
  · 不分配新块：要写的虚拟区间必须落在已存在块里；
  · 不碰日志区（LogGuid 非零时本模块拒绝写）。
"""
import struct, sys

BLOCK_STATE_NOT_PRESENT = 0
BLOCK_STATE_UNDEFINED = 1
BLOCK_STATE_ZERO = 2
BLOCK_STATE_UNMAPPED = 3
BLOCK_STATE_FULLY_PRESENT = 6
BLOCK_STATE_PARTIALLY_PRESENT = 7

GUID_BAT = bytes.fromhex("6677c22d23f600429d64115e9bfd4a08")   # {2DC27766-F623-4200-9D64-115E9BFD4A08}
GUID_FILE_PARAMETERS = bytes.fromhex("3767a1ca36fa434db3b633f0aa44e76b")   # {CAA16737-FA36-4D43-B3B6-33F0AA44E76B}

class VHDX:
    def __init__(self, path, writable=False):
        self.path = path
        self.f = open(path, "r+b" if writable else "rb")
        self.writable = writable
        self._read_header()
        self._read_metadata()
        self._read_bat()

    # ---- 头 ----
    def _read_header(self):
        self.f.seek(0)
        sig = self.f.read(8)
        if sig != b"vhdxfile":
            raise ValueError("不是 VHDX: %r" % sig)
        hdr = None
        for off in (0x10000, 0x20000):
            self.f.seek(off)
            b = self.f.read(80)
            if b[:4] == b"head":
                hdr = b; break
        if hdr is None:
            raise ValueError("找不到有效头")
        self.log_guid = hdr[48:64]
        (self.log_length,) = struct.unpack("<I", hdr[68:72])
        (self.log_offset,) = struct.unpack("<Q", hdr[72:80])
        # 区域表紧跟头之后（0x30000），项 32 字节：GUID(16) FileOffset(8) Length(4) Required(4)
        self.regions = {}
        for base in (0x30000, 0x40000):
            self.f.seek(base)
            b = self.f.read(16 + 4 * 32)
            if b[:4] != b"regi":
                continue
            for i in range(4):
                e = b[16 + i*32: 16 + (i+1)*32]
                if e == b"\x00" * 32:
                    continue
                guid = e[0:16]
                (foff,) = struct.unpack("<Q", e[16:24])
                (flen,) = struct.unpack("<I", e[24:28])
                if flen:
                    self.regions[guid] = (foff, flen)
            break
        if not self.regions:
            raise ValueError("区域表为空")

    # ---- 元数据 ----
    def _read_metadata(self):
        meta = None
        for guid, (foff, flen) in self.regions.items():
            self.f.seek(foff)
            b = self.f.read(32)
            if b[:8] == b"metadata":
                meta = (foff, flen); break
        if meta is None:
            raise ValueError("找不到元数据区")
        foff, flen = meta
        self.f.seek(foff)
        b = self.f.read(flen)
        (count,) = struct.unpack("<H", b[10:12])
        self.meta = {}
        for i in range(count):
            e = b[32 + i*32: 32 + (i+1)*32]
            guid = e[0:16]
            (off,) = struct.unpack("<I", e[16:20])
            (length,) = struct.unpack("<I", e[20:24])
            (flags,) = struct.unpack("<I", e[24:28])
            self.meta[guid] = b[off:off+length]
        if '\u8c03\u8bd5' in sys.argv:
            for g, v in self.meta.items():
                print('meta', g.hex(), 'len', len(v))
        # FileParameters = BlockSize(4) LeaveBlocksAllocated(4) HasParent(4)
        fp = self.meta.get(GUID_FILE_PARAMETERS)
        if fp is None:
            raise ValueError("缺 FileParameters")
        (self.block_size,) = struct.unpack("<I", fp[0:4])
        # FileParameters 这项实测只有 8 字节（BlockSize + LeaveBlocksAllocated）；
        # 是否有父盘改用 ParentLocator 元数据项是否存在来判断。
        GUID_PARENT_LOCATOR = bytes.fromhex("2d5fd3a80bb34d45abf7d3d84834ab0c")   # {A8D35F2D-B30B-454D-ABF7-D3D84834AB0C}
        self.has_parent = GUID_PARENT_LOCATOR in self.meta
        if self.has_parent:
            raise ValueError("differencing VHDX 不支持")

    # ---- BAT ----
    def _read_bat(self):
        loc = self.regions.get(GUID_BAT)
        if loc is None:
            raise ValueError("缺 BAT 区域")
        foff, flen = loc
        self.f.seek(foff)
        bat = self.f.read(flen)
        n = flen // 8
        self.bat = []
        for i in range(n):
            (v,) = struct.unpack("<Q", bat[i*8:(i+1)*8])
            state = v & 0x7
            foff_mb = (v >> 20) & ((1 << 44) - 1)
            self.bat.append((state, foff_mb * 1024 * 1024))

    # ---- 读写 ----
    def _map(self, virt_off, length):
        """把虚拟区间切成 (文件偏移, 长度, 状态) 片段。"""
        out = []
        pos = virt_off; left = length
        while left > 0:
            blk = pos // self.block_size
            in_blk = pos % self.block_size
            take = min(left, self.block_size - in_blk)
            if blk >= len(self.bat):
                raise ValueError("块号超出 BAT: %d" % blk)
            state, foff = self.bat[blk]
            out.append((state, foff + in_blk if state == BLOCK_STATE_FULLY_PRESENT else None, take, in_blk))
            pos += take; left -= take
        return out

    def read(self, virt_off, length):
        buf = bytearray()
        for state, foff, take, _ in self._map(virt_off, length):
            if state == BLOCK_STATE_FULLY_PRESENT:
                self.f.seek(foff); buf += self.f.read(take)
            else:
                buf += b"\x00" * take
        return bytes(buf)

    def write(self, virt_off, data):
        if not self.writable:
            raise PermissionError("未以可写方式打开")
        if self.log_guid != b"\x00" * 16 and self.log_length:
            raise PermissionError("日志区非空（LogGuid=%s），拒绝写，先确认无未重放日志" % self.log_guid.hex())
        pos = 0
        for state, foff, take, _ in self._map(virt_off, len(data)):
            chunk = data[pos:pos+take]
            if state != BLOCK_STATE_FULLY_PRESENT:
                raise ValueError("目标落在未分配块（state=%d）⇒ 不分配，换同大小覆盖或先扩块" % state)
            self.f.seek(foff); self.f.write(chunk)
            pos += take
        self.f.flush()

    def virtual_size(self):
        return None

    def close(self):
        self.f.close()

def _selftest(p):
    v = VHDX(p)
    print("block_size  =", v.block_size)
    print("BAT entries =", len(v.bat))
    print("log_guid    =", v.log_guid.hex(), "(全 0 才允许写)")
    # VHDX 虚拟盘里第一个扇区应是 MBR（0x55AA）或 EFI 分区表
    s = v.read(0, 512)
    print("虚拟偏移 0 前 16 字节:", s[:16].hex())
    print("MBR 签名 0x55AA:", s[510:512].hex())
    v.close()

if __name__ == "__main__":
    _selftest(sys.argv[1] if len(sys.argv) > 1 else r"F:\Workspace\vm\win11\win11-baked.vhdx")
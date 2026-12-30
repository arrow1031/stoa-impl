#!/usr/bin/env python3
"""serial-hang.py -- classify QEMU serial0.log files as KD-loop-hung or healthy.

Pure stdlib. Companion to round_once.ps1 (E1).

用法:
  python serial-hang.py <serial0.log>   单文件 -> 一行 report 格式（round_once.ps1 就调这个）
  python serial-hang.py <dir>           批量 -> 递归扫 <dir> 下所有 serial0.log，
                                        每行 "<轮次>  hang=<0|1>  kd240=<n>  size=<n>  <verdict>"

判据（2026-12-14 由另一条流定位，本脚本是可复算实现）:
  串口日志里的 KD 包结构: leader = 4 B ASCII "0000" (u32 LE 0x30303030),
  紧跟 u16 type + u16 size, 然后 size 字节载荷.
    健康轮: (type=7,size=274) x N + (type=3,size=51) x N, 结尾 40 B 是 ASCII,
            含 "KDTARGET: Refreshing KD connection"  => 7564 B 典型值.
    挂死轮: 多出 N x (type=7,size=240) STATE_CHANGE 包, 结尾是二进制.  => hang=1.
  hang=0 且 kdtarget=0 是第三种情况: 客机死在 boot 早期（根本没到 KD 握手），
  既不能当健康、也不是 KD 环 —— 单列 NO-KD-TARGET，别把 hang=0 一律读成“好”。

单文件输出（供 report.txt 直接追加）:
  serial-hang=<0|1> kd240=<n> tail=<TEXT|BINARY> size=<bytes> [kdpkts=.. tailascii=.. kdtarget=..]
"""
import os
import sys

LEADER = b"0000"          # u32 LE 0x30303030
KD240 = (7, 240)          # (type, size) of the STATE_CHANGE packet seen only in hung rounds
MAXSIZE = 4096


def scan_packets(b):
    """Walk the KD packet chain. Returns list of (offset, type, size)."""
    out = []
    i = 0
    n = len(b)
    while i < n - 8:
        j = b.find(LEADER, i)
        if j < 0 or j + 8 > n:
            break
        typ = b[j + 4] | (b[j + 5] << 8)
        size = b[j + 6] | (b[j + 7] << 8)
        if size > MAXSIZE or typ > 64:      # 假头（数据里偶然出现 "0000"）: 滑 4 B 重扫
            i = j + 4
            continue
        out.append((j, typ, size))
        i = j + 8 + size
    return out


def tail_is_ascii(b, width=40):
    """尾 width 字节的可打印比例 (tab/CR/LF 计为可打印)."""
    t = b[-width:] if len(b) >= width else b
    if not t:
        return 0.0
    ok = sum(1 for x in t if x in (9, 10, 13) or 32 <= x <= 126)
    return ok / float(len(t))


def classify(path):
    b = open(path, "rb").read()
    pkts = scan_packets(b)
    kd240 = sum(1 for _, t, s in pkts if (t, s) == KD240)
    ratio = tail_is_ascii(b)
    has_kdtarget = b"KDTARGET" in b[-64:]
    tail = "TEXT" if (ratio >= 0.75 and has_kdtarget) else "BINARY"
    hang = 1 if kd240 > 0 else 0
    return dict(hang=hang, kd240=kd240, tail=tail, size=len(b), pkts=len(pkts),
                ratio=ratio, kdtarget=has_kdtarget)


def verdict_of(r):
    if r["hang"]:
        return "KD-LOOP-HANG"
    if not r["kdtarget"]:
        return "NO-KD-TARGET"
    return "HEALTHY"


def one_line(path, with_name=False):
    r = classify(path)
    line = "serial-hang=%d kd240=%d tail=%s size=%d kdpkts=%d tailascii=%.2f kdtarget=%d" % (
        r["hang"], r["kd240"], r["tail"], r["size"], r["pkts"], r["ratio"], 1 if r["kdtarget"] else 0)
    if with_name:
        line = "%s %s" % (path, line)
    return line


def batch(root):
    """扫 <root> 下所有 serial0.log，按轮次目录名输出一行一个。"""
    hits = []
    for dirpath, _dirnames, filenames in os.walk(root):
        if "serial0.log" in filenames:
            hits.append(os.path.join(dirpath, "serial0.log"))
    if not hits:
        print("# no serial0.log under %s" % root)
        return 1
    hits.sort(key=lambda p: os.path.getmtime(p))
    print("# %-10s %-5s %-6s %-9s %s" % ("round", "hang", "kd240", "size", "verdict"))
    n_hang = n_nokd = n_ok = 0
    for p in hits:
        label = os.path.basename(os.path.dirname(p)) or p
        try:
            r = classify(p)
        except Exception as e:                                        # noqa: BLE001
            print("%-11s hang=NA kd240=NA size=NA ERR %s" % (label, e))
            continue
        v = verdict_of(r)
        if r["hang"]:
            n_hang += 1
        elif not r["kdtarget"]:
            n_nokd += 1
        else:
            n_ok += 1
        print("%-11s hang=%d  kd240=%-4d size=%-8d %s" % (label, r["hang"], r["kd240"], r["size"], v))
    print("# total=%d hang=%d no-kd-target=%d healthy=%d" % (len(hits), n_hang, n_nokd, n_ok))
    return 0


def main(argv):
    if len(argv) < 2:
        print(__doc__.strip())
        return 2
    if len(argv) == 2 and os.path.isdir(argv[1]):
        return batch(argv[1])
    rc = 0
    for p in argv[1:]:
        try:
            print(one_line(p, with_name=(len(argv) > 2)))
        except Exception as e:                                        # noqa: BLE001
            print("serial-hang=NA kd240=NA tail=NA size=NA err=%s" % (e,))
            rc = 1
    return rc


if __name__ == "__main__":
    sys.exit(main(sys.argv))

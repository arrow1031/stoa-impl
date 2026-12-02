#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""vnc_idle.py —— 先确认客机控制台空闲，再动手（VMware 键盘注入的保险）。

为什么需要：VMware 客机里若有一份开机自动化在循环跑（2026-12-01 的 CEMENT-REACH-22.bat 就是），
控制台**永远不闲**；这时注入字符会和它同一行串起来，命令变乱码还污染对方数据。
判据：每 2 s 抓一帧 VNC 屏、算缩小后的像素哈希，要求连续 --stable 秒不变才认为空闲。

用法：
  python verify/vnc_idle.py --port 5902 --stable 20            # 只探测，空闲则退出码 0
  python verify/vnc_idle.py --port 5902 --stable 20 --exec "net user Administrator <PASSWORD>"

--exec 会在确认空闲后**只打这一条命令**（回车），随后立刻退出；打完请自己再截一次图确认回显。

口令等敏感值**不要写进命令行历史**：从环境变量取，例如 PowerShell：
$pw = $env:VNC_EXEC_PASSWORD; python verify/vnc_idle.py --port 5902 --stable 20 --exec "net user Administrator $pw"
"""
import argparse
import hashlib
import socket
import struct
import sys
import time

from PIL import Image


def grab(port: int, host: str = "127.0.0.1") -> Image.Image:
    s = socket.create_connection((host, port), 10)
    s.settimeout(25)

    def recv(n: int) -> bytes:
        b = b""
        while len(b) < n:
            c = s.recv(n - len(b))
            if not c:
                raise RuntimeError("closed")
            b += c
        return b

    recv(12)
    s.sendall(b"RFB 003.008\n")
    n = recv(1)[0]
    types = recv(n)
    if 1 not in types:
        raise RuntimeError("VNC 需要认证，类型=%r" % types)
    s.sendall(bytes([1]))
    recv(4)
    s.sendall(bytes([1]))
    hdr = recv(24)
    w, h = struct.unpack(">HH", hdr[:4])
    bpp = hdr[4]
    nl = struct.unpack(">I", hdr[20:24])[0]
    if nl:
        recv(nl)
    img = Image.new("L", (w, h))
    px = img.load()
    s.sendall(struct.pack(">BBHHHH", 3, 0, 0, 0, w, h))
    while True:
        t = recv(1)[0]
        if t == 0:
            break
        recv(3)
        nn = struct.unpack(">H", recv(2))[0]
        recv(6 * nn)
    recv(1)
    nr = struct.unpack(">H", recv(2))[0]
    for _ in range(nr):
        x, y, rw, rh = struct.unpack(">HHHH", recv(8))
        recv(4)
        data = recv(rw * rh * (bpp // 8))
        step = max(1, rw // 160)
        row = max(1, rh // 80)
        for yy in range(0, rh, row):
            base = yy * rw * 4
            for xx in range(0, rw, step):
                o = base + xx * 4
                px[x + xx, y + yy] = (data[o + 2] * 30 + data[o + 1] * 59 + data[o] * 11) // 100
    s.close()
    return img


def type_text(port: int, text: str) -> None:
    """最小键盘注入：只支持 ASCII 可见字符 + 空格；每个字符 90 ms（30 ms 实测会被吃掉）。"""
    s = socket.create_connection(("127.0.0.1", port), 10)
    s.settimeout(20)

    def recv(n: int) -> bytes:
        b = b""
        while len(b) < n:
            c = s.recv(n - len(b))
            if not c:
                raise RuntimeError("closed")
            b += c
        return b

    recv(12)
    s.sendall(b"RFB 003.008\n")
    nn = recv(1)[0]
    recv(nn)
    s.sendall(bytes([1]))
    recv(4)
    s.sendall(bytes([1]))
    hdr = recv(24)
    nl = struct.unpack(">I", hdr[20:24])[0]
    if nl:
        recv(nl)

    def key(ks, down):
        s.sendall(struct.pack(">BBxxI", 4, 1 if down else 0, ks))
        time.sleep(0.09)

    for ch in text:
        if ch == " ":
            ks = 0x20
        elif ch.isdigit() or ch.isalpha():
            ks = ord(ch.lower()) if ch.isalpha() else ord(ch)
        else:
            ks = ord(ch)
        key(ks, True)
        key(ks, False)
    key(0xFF0D, True)
    key(0xFF0D, False)
    s.close()


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", type=int, default=5902)
    ap.add_argument("--stable", type=float, default=20.0)
    ap.add_argument("--timeout", type=float, default=600.0)
    ap.add_argument("--exec", dest="cmd", default="")
    a = ap.parse_args()
    last = None
    since = time.time()
    t0 = time.time()
    print("等待控制台空闲（连续 %.0f s 画面不变）…" % a.stable, flush=True)
    while time.time() - t0 < a.timeout:
        try:
            h = hashlib.sha256(grab(a.port).tobytes()).hexdigest()
        except Exception as e:
            print("抓帧失败：%s" % e, flush=True)
            time.sleep(3)
            continue
        if h != last:
            last = h
            since = time.time()
        elif time.time() - since >= a.stable:
            print("空闲（等了 %.0f s）" % (time.time() - t0), flush=True)
            if a.cmd:
                type_text(a.port, a.cmd)
                print("已注入：%s" % a.cmd, flush=True)
            return 0
        time.sleep(2)
    print("超时：控制台一直没闲（多半有循环自动化在跑）", flush=True)
    return 1


if __name__ == "__main__":
    sys.exit(main())

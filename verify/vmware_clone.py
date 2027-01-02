#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""vmware_clone.py —— 从一台能用的 VMware 客机克隆出一台**专用** e2e 客机。

为什么要有这个脚本（2026-12-01 的协调事故）：两个 agent 被派到同一台客机的同一个控制台，
两路输入互相串行、都不可信。专用机的代价是一份磁盘，收益是以后谁都不抢控制台。

把这一轮踩出来的四条一次性烘进去：
  1) virtualHW.version = 19 —— HW21 下这台镜像**没有空余 PCIe 槽**，加网卡会让 VMware
     直接 panic（No PCIe slot available for Ethernet0 → 0xc0000005）；
  2) ethernet0: e1000 + nat + pciSlotNumber=18；
  3) 去掉 CD（sata0:2 present=FALSE）；
  4) VNC 端口错开（默认 5902，不要用源机的 5901）。

用法：
  python verify/vmware_clone.py --src-vmx <源.vmx> --dst-dir D:\\vm\\w11-e2e \\
         --name w11-e2e --vnc-port 5902 [--copy] [--disk Windows11.vmdk]

--copy 会把源目录里列出的 vmdk 拷到目标目录（同盘复制很慢，默认只生成 vmx 并打印命令）。
"""
import argparse
import os
import shutil
import sys
from pathlib import Path


def read_kv(vmx: Path) -> dict:
    kv = {}
    for ln in vmx.read_text(encoding='utf-8', errors='replace').splitlines():
        s = ln.strip()
        if not s or s.startswith('#') or '=' not in s:
            continue
        k, v = s.split('=', 1)
        kv[k.strip()] = v.strip().strip('"')
    return kv


def build_vmx(src: dict, name: str, vnc_port: int, disk: str, serial: Path) -> str:
    """按'能起、能连、别抢控制台'的最小集合生成 vmx（其它设备一概不写）。"""
    lines = [
        '.encoding = "UTF-8"',
        'config.version = "8"',
        'virtualHW.version = "19"',            # ★HW21 没有空余 PCIe 槽：加网卡会把 vmx 打崩
        'displayName = "%s"' % name,
        'guestOS = "%s"' % src.get('guestOS', 'windows11-64'),
        'firmware = "efi"',
        'uefi.secureBoot.enabled = "FALSE"',
        'memsize = "%s"' % src.get('memsize', '8192'),
        'numvcpus = "%s"' % src.get('numvcpus', '4'),
        'cpuid.coresPerSocket = "2"',
        'sata0.present = "TRUE"',
        'sata0:0.present = "TRUE"',
        'sata0:0.fileName = "%s"' % disk,
        'sata0:0.deviceType = "disk"',
        'sata0:2.present = "FALSE"',           # ★不要 CD：少一个设备、少一个启动源
        'serial0.present = "TRUE"',
        'serial0.fileType = "file"',
        'serial0.fileName = "%s"' % str(serial),
        'serial0.tryNoRxLoss = "TRUE"',
        'serial0.yieldOnMsrRead = "TRUE"',
        # ★网卡：e1000（不是 e1000e）+ NAT + 显式槽位 18
        'ethernet0.present = "TRUE"',
        'ethernet0.connectionType = "nat"',
        'ethernet0.virtualDev = "e1000"',
        'ethernet0.pciSlotNumber = "18"',
        'ethernet0.startConnected = "TRUE"',
        'ethernet0.addressType = "generated"',
        'mks.enable3d = "FALSE"',
        'gui.fullScreenAtPowerOn = "FALSE"',
        'msg.autoAnswer = "TRUE"',
        'tools.syncTime = "FALSE"',
        # ★VNC 端口必须错开源机，否则两台机的控制台在同一个端口上抢
        'RemoteDisplay.vnc.enabled = "TRUE"',
        'RemoteDisplay.vnc.port = "%d"' % vnc_port,
        'virtualHW.productCompatibility = "hosted"',
        'nvram = "%s.nvram"' % name,
    ]
    return '\r\n'.join(lines) + '\r\n'


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument('--src-vmx', required=True)
    ap.add_argument('--dst-dir', required=True)
    ap.add_argument('--name', default='w11-e2e')
    ap.add_argument('--vnc-port', type=int, default=5902)
    ap.add_argument('--disk', default='Windows11.vmdk', help='目标目录里的系统盘文件名')
    ap.add_argument('--copy', action='store_true', help='真的把源 vmdk 拷过来（慢）')
    a = ap.parse_args()
    src_vmx = Path(a.src_vmx)
    dst = Path(a.dst_dir)
    dst.mkdir(parents=True, exist_ok=True)
    kv = read_kv(src_vmx)
    disk_src = src_vmx.parent / kv.get('sata0:0.fileName', 'Windows11.vmdk')
    if a.copy:
        if not disk_src.is_file():
            print('源盘不存在：%s' % disk_src)
            return 2
        tgt = dst / a.disk
        if tgt.is_file() and tgt.stat().st_size == disk_src.stat().st_size:
            print('已存在同尺寸副本，跳过复制：%s' % tgt)
        else:
            print('复制 %s → %s（%.1f GB）' % (disk_src, tgt, disk_src.stat().st_size / 1e9))
            shutil.copyfile(disk_src, tgt)
    serial = dst / 'com1.log'
    vmx = dst / (a.name + '.vmx')
    vmx.write_bytes(build_vmx(kv, a.name, a.vnc_port, a.disk, serial).encode('utf-8'))
    print('已写：%s（VNC %d，串口 %s）' % (vmx, a.vnc_port, serial))
    return 0


if __name__ == '__main__':
    sys.exit(main())

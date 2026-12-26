#!/usr/bin/env bash
# nbd-image-sys.sh — 用 qemu-nbd + ntfscat 读 VHDX 里 /Windows/System32/drivers/stfs.sys 的 sha256
#
# 为什么单独成脚本：round_once.ps1 里内联 bash 太容易把引号写坏；而且这条路径本机**默认跑不了**
#   （WSL 里 modprobe nbd 要 root，sudo -n 要密码），所以做成可独立手动验证的小工具。
#
# 用法: bash nbd-image-sys.sh /mnt/f/Workspace/vm/win11/win11-baked.vhdx
# 输出: nbd sha256=<hex> size=<n> part=<dev> part_no=<n>
#       NBD-NO-MODULE / NBD-NO-FREE-DEV / NBD-CONNECT-FAIL / NBD-NO-SYSTEM-PART
#
# 纪律（2026-12-14 装置血泪）：
#   ① 只读 attach（--read-only），绝不给写权限；
#   ② **不 pkill qemu-nbd**、不抢占别人的 /dev/nbdN —— 只挑一个空闲的 nbd 设备；
#   ③ 自己 attach 的自己 detach（trap EXIT/INT/TERM）；
#   ④ 分区按**内容**选（哪个分区能读到 /Windows/System32/config/SYSTEM），
#      不按「第一个 NTFS」也不按「最大 NTFS」—— WinRE 恢复分区也是 NTFS，会选错。
set -uo pipefail

IMG=${1:-}
if [ -z "$IMG" ]; then echo 'usage: nbd-image-sys.sh <vhdx-path>'; exit 2; fi
if [ ! -f "$IMG" ]; then echo "NBD-IMG-MISSING $IMG"; exit 3; fi

if ! modprobe nbd max_part=16 2>/dev/null; then
  if ! ls /sys/module/nbd >/dev/null 2>&1; then echo 'NBD-NO-MODULE（需要 root：sudo modprobe nbd max_part=16）'; exit 9; fi
fi

# 挑一个空闲的 nbd 设备（size=0 或没有 pid 文件 = 没人用）
NBD=''
for i in 0 1 2 3 4 5 6 7; do
  d=/dev/nbd$i
  [ -e "$d" ] || continue
  sz=$(cat /sys/block/nbd$i/size 2>/dev/null || echo 0)
  if [ "${sz:-0}" = '0' ]; then NBD=$d; break; fi
done
if [ -z "$NBD" ]; then echo 'NBD-NO-FREE-DEV（nbd0..7 都被占用）'; exit 8; fi

cleanup() { qemu-nbd -d "$NBD" >/dev/null 2>&1 || true; }
trap cleanup EXIT INT TERM

qemu-nbd --read-only --format=vhdx -c "$NBD" "$IMG" || { echo 'NBD-CONNECT-FAIL'; exit 7; }
sleep 0.5
partx -a -u "$NBD" >/dev/null 2>&1 || true
sleep 0.5

DEV=''; PARTNO=''
for cand in ${NBD}p*; do
  [ -b "$cand" ] || continue
  if ntfscat -f "$cand" /Windows/System32/config/SYSTEM >/dev/null 2>&1; then
    DEV=$cand; PARTNO=${cand##*p}; break
  fi
done
if [ -z "$DEV" ]; then echo 'NBD-NO-SYSTEM-PART（没有分区能读到 /Windows/System32/config/SYSTEM）'; exit 6; fi

SH=$(ntfscat -f "$DEV" /Windows/System32/drivers/stfs.sys 2>/dev/null | sha256sum | cut -d' ' -f1)
SZ=$(ntfscat -f "$DEV" /Windows/System32/drivers/stfs.sys 2>/dev/null | wc -c)
echo "nbd sha256=$SH size=$SZ part=$DEV part_no=$PARTNO"
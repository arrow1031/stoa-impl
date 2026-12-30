#!/usr/bin/env bash
# vhdx-ntfs.sh — 零中转 VHDX 内 NTFS 文件级读写（WSL2 + qemu-nbd + ntfs-3g）
#
# 为什么不挂载、为什么不转 raw：
#   qemu-nbd 把 .vhdx 直接暴露成 /dev/nbd0 块设备；partx 放出分区节点；ntfs-3g 的用户态
#   工具（ntfsls / ntfscat / ntfscp / ntfsinfo）直接对分区设备做文件级读写。
#   全程不 mount 任何文件系统、不生成 128 GiB 的 raw 中转、不碰 Windows 宿主卷。
#
# 用法：
#   vhdx-ntfs.sh part <image>                              # 列分区表，标出 NTFS 分区
#   vhdx-ntfs.sh ls   <image> <dir-in-image>               # 列目录，例如 /stfs
#   vhdx-ntfs.sh stat <image> <file-in-image>              # ntfsinfo：大小/簇/数据 run
#   vhdx-ntfs.sh get  <image> <file-in-image> <out-local>  # 读镜像里文件到本地
#   vhdx-ntfs.sh put  <image> <in-local> <file-in-image>   # 用本地文件覆盖镜像内文件
#
# 每次调用都是自包含的（attach → 操作 → detach）：WSL 可能在两次 wsl.exe 调用之间重启
# 发行版，nbd 设备会丢；trap 保证失败/中断时也断开连接，不残留文件锁。
set -euo pipefail

NBD=${NBD_DEV:-/dev/nbd0}

cleanup() { qemu-nbd -d "$NBD" >/dev/null 2>&1 || true; }
trap cleanup EXIT INT TERM

# 把 vhdx 接到 $NBD；成功时 stdout 只输出 NTFS 分区设备节点（如 /dev/nbd0p3）
attach() {
  local img=$1 nr start dev
  [ -f "$img" ] || { echo "image not found: $img" >&2; return 1; }
  # 1) nbd 是内核模块（CONFIG_BLK_DEV_NBD=m），WSL 重启后要重新加载
  modprobe nbd max_part=16 2>/dev/null || true
  # 2) 清掉残留连接，否则 qemu-nbd 报 Failed to get "write" lock
  pkill -f 'qemu-nbd' >/dev/null 2>&1 || true
  qemu-nbd -d "$NBD" >/dev/null 2>&1 || true
  sleep 0.3
  # 3) --format=vhdx 显式指定格式；writethrough 让写入立即落盘到 vhdx，
  #    这样写完马上就能用另一条路径读回校验
  qemu-nbd --format=vhdx --cache=writethrough --discard=unmap -c "$NBD" "$img"
  sleep 0.5
  partx -a -u "$NBD" >/dev/null 2>&1 || true   # 4) 放出分区节点
  sleep 0.5
  # 5) 认 NTFS 分区：读每个分区的第一个扇区，偏移 3 处应为魔数 "NTFS"（不硬编码分区号）
  while read -r nr start; do
    [ "$nr" = "NR" ] && continue
    dev="${NBD}p${nr}"
    [ -b "$dev" ] || continue
    if dd if="$NBD" bs=512 skip="$start" count=1 2>/dev/null | dd bs=1 skip=3 count=4 2>/dev/null | grep -q 'NTFS'; then
      echo "$dev"; return 0
    fi
  done < <(partx -r -o NR,START "$NBD" 2>/dev/null)
  echo "no NTFS partition found on $img" >&2; return 1
}

cmd=${1:-}; shift || true
case "$cmd" in
  part)
    dev=$(attach "$1"); strip=$(partx -s "$NBD" 2>/dev/null || true)
    echo "$strip"; echo "NTFS partition -> $dev"; partx -r -o NR,START "$NBD" | tail -n +2 | while read -r nr st; do echo "  p$nr starts at sector $st (byte $((st*512)))"; done
    ;;
  # 该镜像的 NTFS 卷带着 "scheduled for check" 脏标志（Windows 上次没干净关机的痕迹），
  # ntfs-3g 默认拒绝操作。用 -f（Use less caution）绕过检查，而不是去改卷状态：
  # 不写 $Volume 的 dirty 位，也不重放日志，卷本身还是原样。
  ls)   dev=$(attach "$1"); ntfsls -f -l -p "$2" "$dev" ;;
  stat) dev=$(attach "$1"); ntfsinfo -f -F "$2" "$dev" ;;
  get)  dev=$(attach "$1"); ntfscat -f "$dev" "$2" > "$3"; echo "read $(wc -c < "$3") bytes -> $3"; sha256sum "$3" ;;
  put)  dev=$(attach "$1"); ntfscp -f "$dev" "$2" "$3"; echo "wrote $(wc -c < "$2") bytes: $2 -> $3 ($dev on $1)" ;;
  *) sed -n '2,17p' "$0"; exit 2 ;;
esac

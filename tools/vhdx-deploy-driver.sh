#!/usr/bin/env bash
# vhdx-deploy-driver.sh — 把一个本地文件覆盖进 VHDX 里的若干 NTFS 路径，并逐项读回校验
#
# 通道：qemu-nbd 把 .vhdx 直接暴露成 /dev/nbd0 → partx 出分区 → ntfscp 写 / ntfscat 读。
# 不挂载文件系统、不转 128 GiB raw、不碰 Windows 宿主卷；读完即 qemu-nbd -d 断开。
#
# 用法：
#   vhdx-deploy-driver.sh <image> <local-file> <path-in-image> [<path-in-image> ...]
# 例：
#   vhdx-deploy-driver.sh /mnt/f/Workspace/vm/win11/win11-baked.vhdx \
#       /mnt/f/Workspace/.tools/drv-out/stfs.sys \
#       /stfs/stfs.sys /Windows/System32/drivers/stfs.sys
#
# 退出码：0 全部一致；1 有任一项不一致或操作失败。
set -uo pipefail

IMG=${1:?image required}; SRC=${2:?source file required}; shift 2
TARGETS=("$@")
[ ${#TARGETS[@]} -gt 0 ] || { echo 'no target path given' >&2; exit 2; }
NBD=${NBD_DEV:-/dev/nbd0}

cleanup() { qemu-nbd -d "$NBD" >/dev/null 2>&1 || true; }
trap cleanup EXIT INT TERM

SRC_SHA=$(sha256sum "$SRC" | cut -d' ' -f1)
SRC_LEN=$(wc -c < "$SRC")
echo "source : $SRC"
echo "sha256 : $SRC_SHA"
echo "size   : $SRC_LEN bytes"
echo "image  : $IMG"

# --- 1) 接块设备 ---
modprobe nbd max_part=16 2>/dev/null || true
pkill -f 'qemu-nbd' >/dev/null 2>&1 || true; qemu-nbd -d "$NBD" >/dev/null 2>&1 || true; sleep 0.3
# --cache=writethrough：写入立即落到 vhdx，读回校验看到的就是磁盘上的内容
qemu-nbd --format=vhdx --cache=writethrough --discard=unmap -c "$NBD" "$IMG"
sleep 0.5
partx -a -u "$NBD" >/dev/null 2>&1 || true
sleep 0.5

# --- 2) 认 NTFS 分区：分区首扇区偏移 3 处是魔数 NTFS ---
DEV=''
while read -r nr start; do
  [ "$nr" = 'NR' ] && continue
  cand="${NBD}p${nr}"
  [ -b "$cand" ] || continue
  if dd if="$NBD" bs=512 skip="$start" count=1 2>/dev/null | dd bs=1 skip=3 count=4 2>/dev/null | grep -q NTFS; then DEV=$cand; break; fi
done < <(partx -r -o NR,START "$NBD" 2>/dev/null)
[ -n "$DEV" ] || { echo 'FAIL: no NTFS partition found' >&2; exit 1; }
echo "ntfs   : $DEV"
echo

# --- 3) 写入 + 读回校验 ---
fail=0
for t in "${TARGETS[@]}"; do
  echo "--- $t"
  # 该镜像的 NTFS 卷带 'scheduled for check' 脏标志，ntfs-3g 默认拒绝操作；
  # -f 只是放过检查，不改卷状态（不写 dirty 位、不重放日志）
  if ! ntfscp -f "$DEV" "$SRC" "$t" 2>/dev/null; then echo '    FAIL: ntfscp failed'; fail=1; continue; fi
  got_len=$(ntfscat -f "$DEV" "$t" 2>/dev/null | wc -c)
  got_sha=$(ntfscat -f "$DEV" "$t" 2>/dev/null | sha256sum | cut -d' ' -f1)
  echo "    readback size: $got_len"
  echo "    readback sha : $got_sha"
  if [ "$got_sha" = "$SRC_SHA" ] && [ "$got_len" = "$SRC_LEN" ]; then
    echo '    PASS'
  else
    echo '    FAIL: sha/size mismatch'; fail=1
  fi
done

echo
echo '--- 断开 nbd ---'
cleanup; trap - EXIT INT TERM
echo 'detached'
exit $fail

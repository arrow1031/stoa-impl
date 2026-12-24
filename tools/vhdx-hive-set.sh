#!/usr/bin/env bash
# vhdx-hive-set.sh — **一次 attach** 完成：取 SYSTEM hive → 合并 reg 片段 → 写回。
# 为什么：vhdx-ntfs.sh 的 get/put 各自 attach 一次（2 次块设备）；本脚本把两次合成一次。
# 用法：vhdx-hive-set.sh <image> <patch.reg>
set -euo pipefail
IMG=$1; REG=$2
NBD=${NBD_DEV:-/dev/nbd0}
cleanup() { qemu-nbd -d "$NBD" >/dev/null 2>&1 || true; }
trap cleanup EXIT INT TERM
modprobe nbd max_part=16 2>/dev/null || true
pkill -f 'qemu-nbd' >/dev/null 2>&1 || true
qemu-nbd -d "$NBD" >/dev/null 2>&1 || true
sleep 0.3
qemu-nbd --format=vhdx --cache=writethrough --discard=unmap -c "$NBD" "$IMG"
sleep 0.5
partx -a -u "$NBD" >/dev/null 2>&1 || true
sleep 0.5
DEV=""
for nr in 1 2 3 4; do
  cand="${NBD}p${nr}"
  [ -b "$cand" ] || continue
  if ntfsinfo -m "$cand" >/dev/null 2>&1; then DEV="$cand"; break; fi
done
[ -n "$DEV" ] || { echo "NTFS partition not found"; exit 1; }
ntfscat -f "$DEV" /Windows/System32/config/SYSTEM > /tmp/_hive_in 2>/dev/null
cp /tmp/_hive_in /tmp/_hive_out
hivexregedit --merge /tmp/_hive_out "$REG" >/dev/null 2>&1 || { echo "merge failed"; exit 1; }
ntfscp -f "$DEV" /tmp/_hive_out /Windows/System32/config/SYSTEM
ntfscat -f "$DEV" /Windows/System32/config/SYSTEM > /tmp/_hive_chk 2>/dev/null
echo "hive sha before=$(sha256sum /tmp/_hive_in | cut -c1-16) after=$(sha256sum /tmp/_hive_chk | cut -c1-16) size=$(stat -c%s /tmp/_hive_chk)"
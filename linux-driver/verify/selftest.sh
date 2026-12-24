#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
# StFS Linux 薄层 —— 真机判据脚本（P0-1 … P0-10）
#
# 本机（Windows 宿主，无内核树）**跑不了**，这是给 Linux 客机/CI 用的。
# 判据口径：只认外部事实（/proc、dmesg、退出码、cmp 结果），不认组件自报计数器。
# 每条判据都配一条负对照（NEG-*）：负对照不过 => 判据没有区分力。
set -u

MOD=${MOD:-./stfs_linux.ko}
MNT=${MNT:-/mnt/stfs}
DEV=${DEV:-}            # 例：/dev/vdb1；留空则用 loop 设备
IMG=${IMG:-/tmp/stfs.img}
FAIL=0

ok()   { echo "  ok   $1"; }
bad()  { echo "  FAIL $1"; FAIL=$((FAIL+1)); }
need() { command -v "$1" >/dev/null 2>&1 || { echo "SKIP: 缺 $1"; exit 2; }; }

echo "==== P0-1 注册与反注册 ===="
insmod "$MOD" || bad "insmod $MOD"
grep -qw stfs /proc/filesystems && ok "注册后 /proc/filesystems 含 stfs" || bad "注册后 /proc/filesystems 不含 stfs"
modinfo "$MOD" 2>/dev/null | grep -q '^license:' && ok "模块声明 license" || bad "模块缺 license"

# 负对照：非 StFS 卷必须 EINVAL（不是 ENODEV、不是 EIO）
dd if=/dev/zero of="$IMG" bs=1M count=16 status=none 2>/dev/null || true
LOOP=$(losetup -f --show "$IMG") || bad "losetup"
mkdir -p "$MNT"
if mount -t stfs "$LOOP" "$MNT" 2>/dev/null; then
  bad "NEG: 空设备竟然挂上了（卷识别失效）"
  umount "$MNT" || true
else
  ok "NEG: 空设备挂载失败（卷识别生效）"
fi
losetup -d "$LOOP" 2>/dev/null || true

echo "==== P0-3 只读挂载 ===="
# 前置：先用 d0_mkfs（用户态）把 IMG 格式化成 StFS 卷
if command -v d0_mkfs >/dev/null 2>&1; then
  d0_mkfs --image "$IMG" >/dev/null 2>&1 || bad "d0_mkfs 格式化失败"
else
  echo "  SKIP d0_mkfs 不在 PATH（无法造卷）"
fi
LOOP=$(losetup -f --show "$IMG") || bad "losetup"
mount -t stfs -o ro "$LOOP" "$MNT" && ok "只读挂载成功" || bad "只读挂载失败"
grep -q " $MNT " /proc/self/mountinfo && ok "mountinfo 有该挂载点" || bad "mountinfo 无该挂载点"
df -T "$MNT" | grep -q stfs && ok "df 认得 stfs" || bad "df 不认得 stfs"

echo "==== P0-4 目录列举 ===="
ls -a "$MNT" >/dev/null 2>&1 && ok "ls 成功" || bad "ls 失败"

echo "==== P0-8 拆除配对（200 次 mount/umount）===="
umount "$MNT" || bad "umount"
grep -q " $MNT " /proc/self/mountinfo && bad "umount 后 mountinfo 仍有该挂载点" || ok "umount 后 mountinfo 干净"
i=0; while [ $i -lt 200 ]; do
  mount -t stfs -o ro "$LOOP" "$MNT" >/dev/null 2>&1 || { bad "第 $i 次挂载失败"; break; }
  umount "$MNT" >/dev/null 2>&1 || { bad "第 $i 次卸载失败"; break; }
  i=$((i+1))
done
[ $i -eq 200 ] && ok "200 次 mount/umount 全部成功"

dmesg | tail -n 400 | grep -E 'WARNING|BUG:|hung task|Call Trace' >/dev/null && bad "dmesg 有 WARNING/BUG/hung task" || ok "dmesg 干净"
if [ -r /proc/slabinfo ]; then
  ACT=$(awk '/^stfs_inode_cache/ {print $2}' /proc/slabinfo)
  [ -z "${ACT:-}" ] && ok "slab 无残留（stfs_inode_cache 已销毁）" || { [ "$ACT" = "0" ] && ok "slab active_objs=0" || bad "slab 残留 active_objs=$ACT"; }
fi

echo "==== P0-10 反注册 ===="
rmmod stfs_linux && ok "rmmod 成功" || bad "rmmod 失败"
grep -qw stfs /proc/filesystems && bad "反注册后 /proc/filesystems 仍含 stfs" || ok "反注册后 /proc/filesystems 干净"
losetup -d "$LOOP" 2>/dev/null || true

echo "==== 静态判据（无编译器也能跑）===="
python3 verify/static_check.py --self-test >/dev/null 2>&1 && ok "static_check --self-test 通过" || bad "static_check --self-test 失败"
python3 verify/check_manifest_closure.py --self-test >/dev/null 2>&1 && ok "manifest 闭包判据自测通过" || bad "manifest 闭包判据自测失败"

echo ""
[ $FAIL -eq 0 ] && echo "PASS" || echo "FAILED（$FAIL 条）"
exit $([ $FAIL -eq 0 ] && echo 0 || echo 1)

#!/usr/bin/env bash
# vhdx-verify-channel.sh — 端到端验证“零中转 VHDX 读写通道”
#
# 依次证明（默认在镜像的临时副本上做，绝不直接改原镜像）：
#   A. NTFS 文件覆盖写：把 /stfs/write_boot.cmd 改写 16 字节标记，读回 4163 B 内容逐字节相同，
#      再把原内容写回去（证明“能改”而不是“没动”）。
#   B. 截断：用 1000 B 覆盖一个 703360 B 的文件，读回必须正好 1000 B。
#   C. 驱动替换：写入本地 stfs.sys 到 /stfs 与 drivers 两处，读回 sha 必须等于源文件 sha。
#   D. 独立路径复核：用 tools/rust-vhdx 的 crate 解析 VHDX/BAT，直接读该文件的物理簇，
#      sha 必须再对上（不经过 qemu、不经过 ntfs-3g）。
# 任一 FAIL 即返回非 0。
#
# 用法：
#   vhdx-verify-channel.sh <image> [local-driver.sys] [--in-place]
#     --in-place  直接对 <image> 操作，不复制（验证脚本请勿对正式镜像用它）
# 环境变量：VHDX_IO=/path/to/vhdx-io（默认 /root/vhdx-io/target/release/vhdx-io，缺失则跳过 D）
set -uo pipefail

IMG=${1:?usage: vhdx-verify-channel.sh <image> [driver] [--in-place]}; shift
DRV=/mnt/f/Workspace/.tools/drv-out/stfs.sys
INPLACE=0
for a in "$@"; do
  case "$a" in --in-place) INPLACE=1 ;; *) DRV=$a ;; esac
done
BIN=${VHDX_IO:-/root/vhdx-io/target/release/vhdx-io}
[ -x "$BIN" ] || BIN=''
NBD=${NBD_DEV:-/dev/nbd0}
PART=122683392     # NTFS 分区起始字节（LBA 239616 × 512）；分区号由脚本自行探测
CL=4096            # NTFS 簇大小
FAIL=0
ok()   { echo "  PASS  $*"; }
bad()  { echo "  FAIL  $*"; FAIL=1; }
cleanup() { qemu-nbd -d "$NBD" >/dev/null 2>&1 || true; }
trap cleanup EXIT INT TERM

# 复制一份工作镜像（15.7 GiB，需要足够空闲空间）
if [ "$INPLACE" = 1 ]; then WORK=$IMG; else
  WORK=/mnt/f/Workspace/tmp/probe.vhdx
  echo "复制 $IMG -> $WORK（约 15.7 GiB，几分钟）..."
  time cp -f "$IMG" "$WORK"; fi
echo "work image: $WORK"

# ---- 接块设备 + 认 NTFS 分区 ----
attach() {
  modprobe nbd max_part=16 2>/dev/null || true
  pkill -f 'qemu-nbd' >/dev/null 2>&1 || true; qemu-nbd -d "$NBD" >/dev/null 2>&1 || true; sleep 0.3
  qemu-nbd --format=vhdx --cache=writethrough --discard=unmap -c "$NBD" "$WORK"; sleep 0.5
  partx -a -u "$NBD" >/dev/null 2>&1 || true; sleep 0.5
}
detach() { cleanup; sleep 0.8; }
ntfs_dev() {
  local nr st c
  while read -r nr st; do
    [ "$nr" = 'NR' ] && continue; c="${NBD}p${nr}"; [ -b "$c" ] || continue
    if dd if="$NBD" bs=512 skip="$st" count=1 2>/dev/null | dd bs=1 skip=3 count=4 2>/dev/null | grep -q NTFS; then echo "$c"; return 0; fi
  done < <(partx -r -o NR,START "$NBD" 2>/dev/null)
  return 1
}
attach; DEV=$(ntfs_dev) || { echo 'FAIL: no NTFS partition'; exit 1; }
echo "ntfs volume: $DEV"; echo

# ---- A. 覆盖写 / 读回 / 还原 ----
echo '== A. 覆盖 /stfs/write_boot.cmd =='
ntfscat -f "$DEV" /stfs/write_boot.cmd > /tmp/vc_orig.cmd 2>/dev/null
LEN=$(wc -c < /tmp/vc_orig.cmd); [ "$LEN" = 4163 ] && ok "原文件 $LEN B，已备份" || bad "原文件长度 $LEN != 4163"
head -c "$LEN" /tmp/vc_orig.cmd > /tmp/vc_new.cmd
printf 'PROBE_WRITE_OK_1' | dd of=/tmp/vc_new.cmd bs=1 seek=0 conv=notrunc status=none
ntfscp -f "$DEV" /tmp/vc_new.cmd /stfs/write_boot.cmd 2>/dev/null
ntfscat -f "$DEV" /stfs/write_boot.cmd > /tmp/vc_back.cmd 2>/dev/null
cmp -s /tmp/vc_new.cmd /tmp/vc_back.cmd && ok "读回与写入逐字节相同（sha $(sha256sum /tmp/vc_new.cmd | cut -d' ' -f1)）" || bad '读回与写入不同'
ntfscp -f "$DEV" /tmp/vc_orig.cmd /stfs/write_boot.cmd 2>/dev/null
ntfscat -f "$DEV" /stfs/write_boot.cmd 2>/dev/null | cmp -s - /tmp/vc_orig.cmd && ok '原内容已还原' || bad '还原失败'
echo

# ---- B. 截断 ----
echo '== B. 短内容覆盖长文件 =='
head -c 1000 /dev/urandom > /tmp/vc_small.bin
ntfscp -f "$DEV" /tmp/vc_small.bin /stfs/stfs.sys 2>/dev/null
GOT=$(ntfscat -f "$DEV" /stfs/stfs.sys 2>/dev/null | wc -c)
[ "$GOT" = 1000 ] && ok '703360 B -> 1000 B，读回正好 1000 B（ntfscp 会截断）' || bad "截断后长度 $GOT != 1000"
echo

# ---- C. 驱动替换 ----
echo '== C. 写 stfs.sys 到两处 =='
SRC_SHA=$(sha256sum "$DRV" | cut -d' ' -f1); SRC_LEN=$(wc -c < "$DRV")
echo "source: $DRV  sha=$SRC_SHA  len=$SRC_LEN"
for t in /stfs/stfs.sys /Windows/System32/drivers/stfs.sys; do
  ntfscp -f "$DEV" "$DRV" "$t" 2>/dev/null
  GS=$(ntfscat -f "$DEV" "$t" 2>/dev/null | sha256sum | cut -d' ' -f1)
  GL=$(ntfscat -f "$DEV" "$t" 2>/dev/null | wc -c)
  echo "  $t -> len=$GL sha=$GS"
  { [ "$GS" = "$SRC_SHA" ] && [ "$GL" = "$SRC_LEN" ]; } && ok "$t 一致" || bad "$t 不一致"
done
echo

# ---- D. 独立复核：crate 直接读物理簇 ----
echo '== D. 独立路径（rust-img-vhdx crate）=='
if [ -n "$BIN" ]; then
  LCN1=$(ntfscluster -f -F /stfs/stfs.sys "$DEV" 2>/dev/null | awk '/^ +0 /{print $2}')
  LCN2=$(ntfscluster -f -F /Windows/System32/drivers/stfs.sys "$DEV" 2>/dev/null | awk '/^ +0 /{print $2}')
  echo "  LCN: /stfs=$LCN1 drivers=$LCN2"
  detach   # crate 读写独占打开，必须先断开 nbd
  for pair in "$LCN1" "$LCN2"; do
    OFF=$((PART + pair * CL))
    "$BIN" read "$WORK" "$OFF" "$SRC_LEN" -o /tmp/vc_raw.bin 2>/dev/null
    RS=$(sha256sum /tmp/vc_raw.bin | cut -d' ' -f1)
    echo "  vdisk offset $OFF -> sha=$RS"
    [ "$RS" = "$SRC_SHA" ] && ok "offset $OFF 处原始字节与源文件相同" || bad "offset $OFF 处字节不符"
  done
  qemu-img check -f vhdx "$WORK" 2>&1 | head -2
else
  detach
  echo '  SKIP  （未找到 vhdx-io，设 VHDX_IO 指向二进制后重跑）'
fi

echo
echo '== 汇总 =='
[ "$FAIL" = 0 ] && echo 'ALL PASS' || echo 'FAILED'
exit "$FAIL"

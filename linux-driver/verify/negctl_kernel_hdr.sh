#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
# StFS Linux 薄层 —— T20 负对照（**打现在真正承重的那一环**）
#
# 为什么重做：原负对照是「注释掉 -ffreestanding ⇒ 必须红在 safepath.h 的 <string.h>」。
# lib-20-30 给 safepath.h 加了 __KERNEL__ 档（用 <linux/string.h>）之后，
# 注释 -ffreestanding **照样出 .ko**（实测 4066616 B / 0 error）⇒ 那条负对照已无牙。
#
# 新负对照（打承重环）：把 safepath.h 的 __KERNEL__ 档临时改回 `#include <string.h>`（旧行为）
#   ⇒ 必须**编译失败**，且错误里出现 string.h（内核 -nostdinc 下没有 libc 的 string.h）。
#
# ★ 变异只发生在**构建目录的副本**上（$BUILD），仓库文件一个字节都不动。
# ★ 旧二进制陷阱（铁则）：kbuild 失败时**不会删掉**已存在的 stfs_linux.ko，
#   若只看「有没有 .ko」会把旧产物当成「本次成功」。本脚本的处置：
#   变异前 `make clean` + 删 .ko，失败后**断言 .ko 不存在**，并且要求 make 退出码非 0 + 日志有 error。
#   三段同时成立才算「红」；任何一段不成立 ⇒ 判「负对照无效」。
#
# 用法：
#   ./verify/negctl_kernel_hdr.sh            # 跑：基线绿 → 变异必红 → 还原必绿
#   KDIR=... BUILD=... ./verify/negctl_kernel_hdr.sh
set -u

HERE=$(cd "$(dirname "$0")/.." && pwd)
REPO=$(cd "$HERE/.." && pwd)
BUILD=${BUILD:-$HOME/ld}
LOG=${LOG:-$HOME/negctl.log}
SAFE_REL="20-兼容层与安全路径/safepath.h"

pick_kdir() {
    if [ -n "${KDIR:-}" ]; then echo "$KDIR"; return; fi
    for d in "/lib/modules/$(uname -r)/build" /usr/src/linux-headers-*-generic; do
        [ -e "$d/Makefile" ] && { echo "$d"; return; }
    done
    echo ""
}
KDIR=$(pick_kdir)
[ -z "$KDIR" ] || [ ! -e "$KDIR/Makefile" ] && { echo "环境不具备：找不到完整内核头树"; exit 2; }

FAIL=0
ok()  { echo "  ok   $1"; }
bad() { echo "  FAIL $1"; FAIL=$((FAIL+1)); }

# ── 0. 基线：同步 + 正常构建（绿）───────────────────────────────────────────
# ★ 基线必须**自己证明绿**，不能只"看见 .ko 在"。三个条件同时成立才算：
#   t20_build.sh 退出码 0 + 日志 error 数 0 + .ko 存在。
#   否则后面"变异必红"可能红在一个本来就红的地方（归因不成立）。
echo "== 0. 基线构建（应为绿）=="
LOG0=${LOG0:-$HOME/negctl.baseline.log}
"$HERE/verify/t20_build.sh" >"$LOG0" 2>&1
RC0=$?
cd "$BUILD/linux-driver" || { echo "构建目录不存在（t20_build.sh 没跑起来？见 $LOG0）"; exit 2; }
[ $RC0 -eq 0 ] && ok "基线 t20_build.sh 退出码 = 0" || bad "基线 t20_build.sh 退出码 = $RC0（见 $LOG0）"
E0=$(grep -c 'error:' "$LOG0" 2>/dev/null || true); E0=${E0:-0}
[ "$E0" = "0" ] && ok "基线日志 error 数 = 0" || bad "基线日志 error 数 = $E0"
if [ -e stfs_linux.ko ]; then ok "基线：stfs_linux.ko 存在（$(wc -c < stfs_linux.ko) B）";
else bad "基线构建没出 .ko —— 负对照无从谈起"; fi
[ $FAIL -eq 0 ] || { echo "基线不绿 ⇒ 先修基线，负对照无从谈起"; exit 1; }

# ── 1. 变异（只改构建目录里的两份副本）──────────────────────────────────────
echo "== 1. 变异：safepath.h 的 __KERNEL__ 档改回 <string.h> =="
T1="$BUILD/$SAFE_REL"
T2="$BUILD/linux-driver/libsrc/safepath.h"
BACKUP=$(mktemp -d)
restore() {
    [ -f "$BACKUP/s1" ] && cp "$BACKUP/s1" "$T1" 2>/dev/null
    [ -f "$BACKUP/s2" ] && cp "$BACKUP/s2" "$T2" 2>/dev/null
    return 0
}
trap 'restore' EXIT INT TERM

MISS=0
for f in "$T1" "$T2"; do
    [ -f "$f" ] || { bad "缺文件：$f（t20_build.sh 应把包 *.h 平铺到 libsrc/）"; MISS=1; }
done
[ $MISS -eq 0 ] || exit 1
cp "$T1" "$BACKUP/s1" 2>/dev/null || true
[ -f "$T2" ] && cp "$T2" "$BACKUP/s2" || true

# 精确替换：文件里 <linux/string.h> 只出现在 __KERNEL__ 档（现读确认）
N=$(grep -c 'include <linux/string.h>' "$T1" 2>/dev/null); N=${N:-0}; N=$(echo "$N" | head -1)
if [ "$N" != "1" ]; then
    bad "safepath.h 里 'include <linux/string.h>' 出现 $N 次（期望 1）—— 变异点已漂移，本脚本要更新"
    exit 1
fi
sed -i 's|#  include <linux/string.h>|#  include <string.h>   /* 负对照变异：旧行为 */|' "$T1"
[ -f "$T2" ] && sed -i 's|#  include <linux/string.h>|#  include <string.h>   /* 负对照变异：旧行为 */|' "$T2"
ok "已变异（仓库文件未动）"

# ── 2. 变异体构建：必须红 ───────────────────────────────────────────────────
echo "== 2. 变异体构建（必须红）=="
make -C "$KDIR" M="$PWD" clean >/dev/null 2>&1
rm -f stfs_linux.ko
make -C "$KDIR" M="$PWD" modules >"$LOG" 2>&1
RC=$?
[ $RC -ne 0 ] && ok "make 退出码非 0（$RC）" || bad "make 竟然成功 —— 变异没被咬住"
if grep -q 'string\.h' "$LOG"; then ok "日志里出现 string.h（变异点被命中）";
else bad "日志里没有 string.h —— 红的原因不是我们打的那一环"; fi
if grep -q 'safepath\.h' "$LOG"; then ok "错误指向 safepath.h";
else bad "错误没指向 safepath.h（可能是别处先炸，红的归因不成立）"; fi
if [ -e stfs_linux.ko ]; then bad "失败后 .ko 仍存在 ⇒ 可能是旧二进制，本次红的归因不成立";
else ok "失败后 .ko 不存在（旧二进制陷阱已排除）"; fi

# ── 3. 还原 + 重建：必须绿 ─────────────────────────────────────────────────
echo "== 3. 还原后重建（必须绿）=="
restore
make -C "$KDIR" M="$PWD" clean >/dev/null 2>&1
make -C "$KDIR" M="$PWD" modules >"$LOG.restore" 2>&1
RC2=$?
[ $RC2 -eq 0 ] && ok "还原后 make 成功" || bad "还原后仍失败（rc=$RC2，见 $LOG.restore）"
[ -e stfs_linux.ko ] && ok "还原后 .ko 产出（$(wc -c < stfs_linux.ko) B）" || bad "还原后没出 .ko"

# ── 4. 汇总 ────────────────────────────────────────────────────────────────
echo ""
if [ $FAIL -eq 0 ]; then
    echo "PASS：负对照成立（变异必红、还原必绿、旧二进制陷阱已排除）"
    exit 0
fi
echo "FAILED（$FAIL 条）"
exit 1

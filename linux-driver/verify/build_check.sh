#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
# StFS Linux 薄层 —— **可编判据**（在 Linux 上一键跑，含负对照）
#
# 设计口径（AUDIT-LINUX.md:271 L8）：
#   1. 环境不具备 => exit 2（**不许**当成 PASS）；
#   2. 正向编译成功还不够 —— 必须再做一次**负对照**：往临时副本注入语法错误，
#      编译**必须**失败。若仍成功 => 本脚本「无牙」，判 FAILED。
#
# 用法：
#   ./verify/build_check.sh
#   KDIR=/usr/src/linux-headers-6.1.0 ./verify/build_check.sh
set -u

HERE=$(cd "$(dirname "$0")/.." && pwd)
KDIR=${KDIR:-/lib/modules/$(uname -r)/build}
WORK=${WORK:-$(mktemp -d)}
FAIL=0
ok()  { echo "  ok   $1"; }
bad() { echo "  FAIL $1"; FAIL=$((FAIL+1)); }

echo "==== 0. 环境探测 ===="
echo "  KDIR=$KDIR"
if [ ! -e "$KDIR/Makefile" ]; then
  echo "  SKIP: 没有内核树（$KDIR/Makefile 不存在）"
  echo "  => 环境不具备，exit 2（这不是 PASS）"
  exit 2
fi
if [ ! -e "$HERE/../fs-api-design/stfs.h" ]; then
  echo "  SKIP: 找不到 fs-api-design/stfs.h（子模块没拉？）"
  exit 2
fi
ok "内核树与 API 头都在"

# ── 2026-11-12（T20 打通后）：本脚本不再给结论 ────────────────────────────────
# 模块必须带库对象才能链（libsrc.mk + lib_p*.c 由 t20_build.sh 生成并拷进模块目录），
# 而本脚本不拷库源 ⇒ 下面的 make 段按构造只会停在 undefined 符号上，红/绿都是假的。
# ⇒ 有库源清单就明确 exit 2 并指路：正向 t20_build.sh；负对照 negctl_kernel_hdr.sh。
if [ -e "$HERE/libsrc.manifest" ]; then
  NSRC=$(grep -vc '^#\|^$' "$HERE/libsrc.manifest" 2>/dev/null); NSRC=${NSRC:-0}
  if [ "$NSRC" != "0" ]; then
    echo "  SKIP: libsrc.manifest 有 $NSRC 条库源 ⇒ 模块必须带库对象才能链"
    echo "        本脚本不拷库源，make 段按构造只会停在 undefined 符号上。"
    echo "  => 正向用 verify/t20_build.sh；负对照用 verify/negctl_kernel_hdr.sh"
    echo "  => 环境/口径不具备，exit 2（这不是 PASS）"
    exit 2
  fi
fi

echo "==== 1. 正向编译（make -C KDIR M=源码）===="
make -C "$KDIR" M="$HERE" modules >"$WORK/build.log" 2>&1
RC=$?
if [ $RC -eq 0 ]; then ok "编译成功"; else
  bad "编译失败（rc=$RC），最后 20 行："
  tail -n 20 "$WORK/build.log"
fi
[ -e "$HERE/stfs_linux.ko" ] && ok "产出 stfs_linux.ko" || bad "没有 stfs_linux.ko"

echo "==== 2. 负对照：副本正向必须先成功，注入错误后必须失败 ===="
# 复制源码到临时目录（不污染工作树），并把 Makefile 里的 -I 依赖按**同一相对布局**链进去。
# 为什么先做 2a：若副本布局不对，2b 会因为'找不到头文件'而失败 —— 那是假有牙。
mkdir -p "$WORK/neg"
ln -sfn "$HERE/../fs-api-design" "$WORK/fs-api-design"
ln -sfn "$HERE/../20-兼容层与安全路径" "$WORK/20-兼容层与安全路径"
ln -sfn "$HERE/../30-存储抽象层" "$WORK/30-存储抽象层"
ln -sfn "$HERE/../40-元数据引擎" "$WORK/40-元数据引擎"
cp -a "$HERE/." "$WORK/neg/" 2>/dev/null || true
make -C "$KDIR" M="$WORK/neg" modules >"$WORK/neg0.log" 2>&1
if [ $? -eq 0 ]; then
  ok "2a 副本（未注入）编译成功 —— 布局可用"
  printf '\nint stfs_neg_control( = 0;\n' >> "$WORK/neg/stfs_linux_dev.c"
  make -C "$KDIR" M="$WORK/neg" modules >"$WORK/neg.log" 2>&1
  if [ $? -ne 0 ]; then
    ok "2b 负对照：注入错误后编译失败（判据有区分力）"
  else
    bad "2b 负对照：注入语法错误竟然编过 => 本脚本无牙，结果不可信"
  fi
else
  bad "2a 副本编译失败 => 负对照无法成立（先看 $WORK/neg0.log），本次不给 PASS"
  tail -n 15 "$WORK/neg0.log"
fi

echo "==== 3. 用户态转译表（gcc 版，等价于 MSVC 那一轮）===="
if command -v gcc >/dev/null 2>&1; then
  gcc -std=c11 -Wall -Wextra -Werror \
      -I "$HERE/../fs-api-design" -I "$HERE/usermode" \
      "$HERE/usermode/stfs_errno_map.c" "$HERE/usermode/test_errno_map.c" \
      -o "$WORK/test_errno_map" >"$WORK/um.log" 2>&1 \
    && ok "用户态转译表编译通过（-Werror）" \
    || { bad "用户态转译表编译失败"; tail -n 20 "$WORK/um.log"; }
  if [ -x "$WORK/test_errno_map" ]; then
    "$WORK/test_errno_map" >"$WORK/um.run" 2>&1 \
      && ok "用户态判据运行 PASS" \
      || { bad "用户态判据运行 FAILED"; tail -n 20 "$WORK/um.run"; }
  fi
else
  echo "  SKIP: 没有 gcc（内核编译能过说明有 cc，这条可忽略）"
fi

echo "==== 4. 静态判据 ===="
if command -v python3 >/dev/null 2>&1; then
  ( cd "$HERE" && python3 verify/static_check.py --self-test >"$WORK/static.log" 2>&1 ) \
    && ok "static_check --self-test 通过" \
    || { bad "static_check --self-test 失败"; tail -n 20 "$WORK/static.log"; }
else
  echo "  SKIP: 没有 python3"
fi

echo ""
echo "工作目录：$WORK（日志在里面）"
[ $FAIL -eq 0 ] && { echo "PASS"; exit 0; } || { echo "FAILED（$FAIL 条）"; exit 1; }

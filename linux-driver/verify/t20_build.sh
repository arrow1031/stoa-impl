#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
# StFS Linux 薄层 —— T20 构建脚本（在 Linux 上一键跑）
#
# 第 9 轮 modpost 报 stfs_query_interface undefined ⇒ 库必须**编进模块**；
# kbuild 复合对象只认模块目录下的源 ⇒ 库 .c 要拷进来。
#
# ★ 同步策略（Lead 2026-11-12 01:5x 实测）：**只拷需要的**，绝不整仓 cp -a。
#   需要：linux-driver/ 全部 + 各包 *.h（编译期）+ 按 manifest 的库 *.c。
#   整仓 2 GB+（.git 与各包 build/ 是大头），拷它等于把脚本做成不可用。
#   ⇒ 先跑 --dry-run 看量级，再决定跑不跑。
#
# 用法：
#   ./verify/t20_build.sh --dry-run        # 只报「将拷多少文件 / 多少 MB」，不落盘
#   ./verify/t20_build.sh                  # 构建 + 报告
#   ./verify/t20_build.sh --add <符号名>    # 找到定义该符号的库源，加进清单
#   ./verify/t20_build.sh --list           # 看当前清单
set -u

HERE=$(cd "$(dirname "$0")/.." && pwd)
REPO=$(cd "$HERE/.." && pwd)
BUILD=${BUILD:-$HOME/ld}
# ── 选内核树：**必须有 Makefile 才算完整树** ────────────────────────────────
# 教训（Lead 2026-11-12 02:0x 实测）：WSL 的 `/lib/modules/$(uname -r)/build`
# 指向 6.18 头，但那个目录**只有 include/**、没有 Makefile/scripts ⇒ 编不了模块。
# 完整树来自 `apt install linux-headers-generic`（如 6.8.0-149-generic）。
# 所以这里按「有 Makefile」筛选，而不是盲信 uname -r。
pick_kdir() {
    if [ -n "${KDIR:-}" ]; then echo "$KDIR"; return; fi
    for d in "/lib/modules/$(uname -r)/build" /usr/src/linux-headers-*-generic; do
        [ -e "$d/Makefile" ] && { echo "$d"; return; }
    done
    echo ""
}
KDIR=$(pick_kdir)
MANIFEST="$HERE/libsrc.manifest"
LOG=${LOG:-$HOME/t20.log}
PKG_DIRS="05-API装配层 20-兼容层与安全路径 30-存储抽象层 40-元数据引擎 50-日志体系与恢复 60-跨文件区 70-文件块与分配 80-翻译层与热缓存 90-程序文件夹优化 D0-卷与分区管理"

if [ "${1:-}" = "--list" ]; then grep -v '^#' "$MANIFEST" | grep -v '^$'; exit 0; fi

if [ "${1:-}" = "--add" ]; then
    SYM=${2:-}
    [ -z "$SYM" ] && { echo "用法：--add <符号名>"; exit 2; }
    FOUND=$(grep -rln --include='*.c' -E "^[A-Za-z_][A-Za-z0-9_ *]*[ *]$SYM[ ]*\(" "$REPO" 2>/dev/null | grep -v '/build/' | grep -v '/test/' | head -1)
    [ -z "$FOUND" ] && { echo "找不到 $SYM 的定义（宏/内联/结构体成员？）"; exit 1; }
    REL=${FOUND#$REPO/}
    if grep -qxF "$REL" "$MANIFEST"; then echo "已在清单里：$REL"; else echo "$REL" >> "$MANIFEST"; echo "已加入清单：$REL"; fi
    exit 0
fi

if [ "${1:-}" = "--dry-run" ]; then
    echo "== 将同步的东西（**不落盘**）=="
    echo "-- linux-driver/ --"
    rsync -a --dry-run --stats "$REPO/linux-driver/" "$BUILD/linux-driver/" 2>/dev/null | grep -E 'Number of files|Total file size' | sed 's/^/   /'
    echo "-- 各包头（*.h）--"
    for d in $PKG_DIRS; do
        rsync -a --dry-run --stats --include='*.h' --exclude='*' "$REPO/$d/" "$BUILD/$d/" 2>/dev/null | grep -E 'Number of files|Total file size' | sed "s/^/   $d: /"
    done
    rsync -a --dry-run --stats --include='*.h' --exclude='*' "$REPO/fs-api-design/" "$BUILD/fs-api-design/" 2>/dev/null | grep -E 'Number of files|Total file size' | sed 's/^/   fs-api-design: /'
    echo "-- 库源（按 manifest）--"
    n=0; b=0
    while read -r rel; do
        [ -z "$rel" ] && continue
        case "$rel" in \#*) continue;; esac
        if [ -f "$REPO/$rel" ]; then n=$((n+1)); b=$((b + $(wc -c < "$REPO/$rel"))); else echo "   缺文件：$rel"; fi
    done < "$MANIFEST"
    echo "   库源 $n 个文件，约 $((b / 1024)) KB"
    echo "== 量级：整仓 2 GB+（.git/与各包 build/）**不拷**；上面合计通常 < 10 MB =="
    exit 0
fi

if [ -z "$KDIR" ] || [ ! -e "$KDIR/Makefile" ]; then
    echo "== 环境不具备：找不到**完整**内核头树（要有 Makefile，不是只有 include/）=="
    echo "   候选：/lib/modules/$(uname -r)/build（WSL 下常只有 include/）、/usr/src/linux-headers-*-generic"
    echo "   装法：sudo apt-get install -y linux-headers-generic   （或用 KDIR=... 显式覆盖）"
    exit 2
fi
echo "== KDIR = $KDIR（Makefile 存在 ⇒ 完整树）=="
echo "== 定向同步 =="
mkdir -p "$BUILD"
rsync -a --delete --exclude 'build/' --exclude '__pycache__/' "$REPO/linux-driver/" "$BUILD/linux-driver/" || { echo "同步 linux-driver 失败"; exit 2; }
# 库源被「搬进模块目录」编译 ⇒ 它原来的相对位置没了，包根头之间的 `#include "xxx.h"` 也找不到。
# 做法：把各包 *.h 与 fs-api-design/*.h **平铺**到 linux-driver/libsrc/，一条 -I 就够
#（包根头本来就是互相平铺 include 的关系，不需要保留原目录层级）。
cd "$BUILD/linux-driver" || exit 2
mkdir -p libsrc
for d in $PKG_DIRS; do
    mkdir -p "$BUILD/$d"
    rsync -a --include='*.h' --exclude='*' "$REPO/$d/" "$BUILD/$d/" 2>/dev/null
    rsync -a --include='*.h' --exclude='*' "$REPO/$d/" libsrc/ 2>/dev/null
done
mkdir -p "$BUILD/fs-api-design"
rsync -a --include='*.h' --exclude='*' "$REPO/fs-api-design/" "$BUILD/fs-api-design/" 2>/dev/null
rsync -a --include='*.h' --exclude='*' "$REPO/fs-api-design/" libsrc/ 2>/dev/null
echo "== 库头平铺到 libsrc/：$(ls libsrc/*.h 2>/dev/null | wc -l) 个 .h =="
# ── 常驻判据（Lead 2026-11-12 02:3x 要求）：让「两份头」「旧副本」「stdint 地雷」当场暴露 ──
NSTFS=$(find "$PWD" -name stfs.h 2>/dev/null | wc -l)
echo "  [判据] 本目录下 stfs.h 份数 = $NSTFS（必须 == 1；>1 说明有两份头在起作用）"
KBR=$(grep -c "__KERNEL__" libsrc/stfs.h 2>/dev/null || echo 0)
echo "  [判据] libsrc/stfs.h 里 __KERNEL__ 出现 = $KBR（必须 >= 1；0 = 平铺的是旧副本）"
# 第三类地雷：**其它**库头仍无条件 include <stdint.h> ⇒ 与内核 <linux/types.h> 的 int64_t 冲突
BOMB=$(grep -l "#include <stdint.h>" libsrc/*.h 2>/dev/null | xargs -r -n1 basename | tr "\n" " ")
if [ -n "$BOMB" ]; then
    echo "  [判据][警告] 这些库头无条件 include <stdint.h>，内核档会与 <linux/types.h> 冲突："
    echo "      $BOMB"
    echo "      ⇒ 它们需要和 stfs.h 一样的 __KERNEL__ 分支（属 60/70 的活，报给 Lead，不在驱动侧改）"
fi

echo "== 库源清单 =="
: > libsrc.mk
while read -r rel; do
    [ -z "$rel" ] && continue
    case "$rel" in \#*) continue;; esac
    if [ ! -f "$REPO/$rel" ]; then echo "  缺文件（仓库里就没有）：$rel"; continue; fi
    pkg=$(echo "$rel" | cut -d/ -f1 | cut -c1-2)
    obj="lib_p${pkg}_$(basename "$rel" .c)"
    # ★ 从**仓库**取源，不从 $BUILD 取：同步阶段对包目录只拷了 *.h（省流量），
    # ⚠️ 2026-11-12 修：这里原来**只 echo 不拷**（注释写着"从仓库取源"却没有 cp）⇒
    #    libsrc.mk 有行、lib_p*.c 一个都没有 ⇒ make 报 No rule to make target。
    #    报错指向"没规则"，根因是"源不在" —— 同一族第四次（-include 少 src/、src 被 bash 展开、--delete 删产物）。
    #    ⇒ 拷完必须自己核一遍（见下面的清单行数 vs 实际个数）。
    cp "$REPO/$rel" "${obj}.c" || { echo "  拷贝失败：$rel"; exit 2; }
    echo "stfs_linux-y += ${obj}.o" >> libsrc.mk
    echo "  + ${obj}.c  <- $rel"
done < libsrc.manifest
echo "== libsrc.mk：$(grep -c 'stfs_linux-y' libsrc.mk) 个库对象 =="
# ★ 自证：清单有效行 vs 实际拷到的 .c 个数 —— 两个数必须相等。
#   这是"脚本自己把产物弄没了"那族的通用闸（前三次都表现为 make 报别处的错）。
NEED=$(grep -vc '^#\|^$' libsrc.manifest 2>/dev/null || echo 0)
GOT=$(ls lib_p*.c 2>/dev/null | wc -l)
echo "  [判据] 清单有效行 = $NEED ；实际 lib_p*.c = $GOT（必须相等）"
if [ "$NEED" != "$GOT" ]; then
    echo "  X 库源个数不符 ⇒ 别往下跑（make 会报没规则，根因在这里）"
    exit 2
fi

echo "== make =="
make -C "$KDIR" M="$PWD" modules >"$LOG" 2>&1
RC=$?
echo "  make 退出码 = $RC ；error 数 = $(grep -c 'error:' "$LOG" 2>/dev/null || echo 0) ；日志 $LOG"

UND=$(grep -o 'modpost: "[A-Za-z0-9_]*"' "$LOG" 2>/dev/null | sed 's/.*"\(.*\)"/\1/' | sort -u)
if [ -n "$UND" ]; then
    echo "== undefined 符号（下一批要加的库源）=="
    for s in $UND; do
        f=$(grep -rln --include='*.c' -E "^[A-Za-z_][A-Za-z0-9_ *]*[ *]$s[ ]*\(" "$BUILD" 2>/dev/null | grep -v '/build/' | grep -v '/test/' | head -1)
        [ -n "$f" ] && echo "  $s  <- ${f#$BUILD/}" || echo "  $s  <- （找不到定义）"
    done
fi

# ── 5. 失败时**自证二分**（Lead 2026-11-12 02:1x 建议）：modpost 只说「缺」，不说「为什么缺」──
#   有 .o 但 undefined ⇒ 没进 stfs_linux-y（变量名/路径/顺序）；
#   没有 .o          ⇒ 源没被 kbuild 看到（文件名/路径/`-include` 基准）。
if [ -e stfs_linux.ko ]; then
    echo "== .ko 已产出 =="; ls -l stfs_linux.ko
else
    echo "== NO_KO =="
    grep -m10 'error:' "$LOG" 2>/dev/null
    echo "== 自证二分 =="
    echo "-- 1) Makefile / libsrc.mk 里的变量与 include --"
    grep -n 'stfs_linux-y\|include.*libsrc' Makefile libsrc.mk 2>/dev/null | sed 's/^/   /'
    echo "-- 2) 库对象有没有真的编出来 --"
    if ls lib_p*.o >/dev/null 2>&1; then
        ls -l lib_p*.o | sed 's/^/   /'
        echo "   有 .o ⇒ 源被编译了；若仍 undefined ⇒ **没进 stfs_linux-y**（查变量名/顺序/-include 基准）"
    else
        echo '   NO_OBJ ⇒ 源没被 kbuild 看到（查文件名/路径/-include $(src)/libsrc.mk 是否写对）'
    fi
fi
[ $RC -eq 0 ] && exit 0 || exit 1
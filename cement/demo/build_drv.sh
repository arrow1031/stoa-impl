#!/usr/bin/env bash
# 水泥测试驱动构建 + 签名（完整链路，含五个踩过的坑）
set -e
cd "$(dirname "$0")/../.."
Z=/f/Workspace/.tools/ziglang/zig.exe
# 坑1：WDK 22621 的 Include/shared 缺 specstrings.h ⇒ Include 用 26100
W="/c/Program Files (x86)/Windows Kits/10/Include/10.0.26100.0"
# 坑2：26100 的 Lib/km/x64 没有 ntoskrnl.lib ⇒ Lib 用 22621
L="/c/Program Files (x86)/Windows Kits/10/Lib/10.0.22621.0/km/x64"
SIG="/c/Program Files (x86)/Windows Kits/10/bin/10.0.26100.0/x64/signtool.exe"
OUT=${1:-/f/Workspace/.tools/drv-pkg/mtn-testdrv.sys}
# 坑3：链接失败过一次的 zig 缓存会持续报「找不到库」⇒ 每次用新缓存
export ZIG_GLOBAL_CACHE_DIR=/tmp/zgc-$$
export ZIG_LOCAL_CACHE_DIR=/tmp/zlc-$$
# 坑4：bash 把 signtool 的 /fd 当路径转换 ⇒ 关掉；且用 Windows 形式路径
export MSYS_NO_PATHCONV=1

"$Z" cc -target x86_64-windows-msvc -ffreestanding -fno-builtin \
  -fno-stack-protector -mno-red-zone -fno-sanitize=all -Wno-everything \
  -D_WIN64 -D_AMD64_ -DAMD64 -DINITGUID \
  -I"$W/km" -I"$W/km/crt" -I"$W/shared" -I"$W/ucrt" -Icement/include \
  -Wl,--subsystem,native -Wl,--entry,DriverEntry -nostdlib \
  cement/demo/mtn_testdrv.c cement/src/mtn_win.c cement/src/mtn_core.c \
  -L"$L" -lntoskrnl -lhal -lntstrsafe -lwdmsec -lBufferOverflowK \
  -o "$OUT"

# 坑5：手工链接的 .sys 必须补 PE 头，否则 sc start 报 487
python "$(dirname "$0")/patch_pe.py" "$OUT"

WINPATH=$(printf '%s' "$OUT" | sed 's|^/f/|F:\\|; s|/|\\|g')
"$SIG" sign /fd SHA256 /a /s My /n "NXFS Test Driver" "$WINPATH" >/dev/null
"$SIG" verify /pa "$WINPATH" >/dev/null && echo "OK  $OUT  ($(stat -c %s "$OUT") B)"

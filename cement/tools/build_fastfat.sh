#!/usr/bin/env bash
# 可复现的 fastfat 编译尝试（记录用；不是产品构建）
set -u
SRC=/f/Workspace/.tools/fsd-corpus/wds/filesys/fastfat
WORK=/tmp/fatbuild
rm -rf "$WORK"; mkdir -p "$WORK"; cp "$SRC"/*.c "$SRC"/*.h "$WORK"/ 2>/dev/null
cd "$WORK"
python - "$(cygpath -w "$WORK/allocsup.c")" <<'EOF'
import sys, pathlib
p = pathlib.Path(sys.argv[1]); s = p.read_text(encoding="utf-8", errors="replace")
old = "FatEntry = *((PULONG)FatBuffer)++;"
new = "FatEntry = *(PULONG)FatBuffer; FatBuffer = (PUSHORT)((PUCHAR)FatBuffer + sizeof(ULONG));"
if old in s: p.write_text(s.replace(old, new), encoding="utf-8"); print("patched allocsup.c")
EOF
export ZIG_GLOBAL_CACHE_DIR=/tmp/zgE-$$ ZIG_LOCAL_CACHE_DIR=/tmp/zlE-$$
Z=/f/Workspace/.tools/ziglang/zig.exe
W="/c/Program Files (x86)/Windows Kits/10/Include/10.0.26100.0"
ok=0; fail=0; errs=""
for f in *.c; do
  if "$Z" cc -target x86_64-windows-msvc -c -ffreestanding -fno-builtin -Wno-everything \
      -D_WIN64 -D_AMD64_ -DAMD64 -DPOOL_NX_OPTIN=1 \
      -Dtry=__try -Dexcept=__except -Dfinally=__finally -Dleave=__leave \
      -I"$W/km" -I"$W/km/crt" -I"$W/shared" -I"$W/ucrt" -I. \
      "$f" -o "${f%.c}.obj" 2>"${f%.c}.err"; then ok=$((ok+1)); else fail=$((fail+1)); errs="$errs $f"; fi
done
echo "compiled_ok=$ok fail=$fail"; [ -n "$errs" ] && echo "failed:$errs"

#!/usr/bin/env bash
set -u
SRC=/f/Workspace/.tools/fsd-corpus/winbtrfs
OUT=/tmp/btrfsbuild
rm -rf "$OUT"; mkdir -p "$OUT"
cd "$SRC" || exit 1
export ZIG_GLOBAL_CACHE_DIR=/tmp/zgL-$$ ZIG_LOCAL_CACHE_DIR=/tmp/zlL-$$
Z=/f/Workspace/.tools/ziglang/zig.exe
W="/c/Program Files (x86)/Windows Kits/10/Include/10.0.26100.0"
ok=0; fail=0; errs=""
for f in src/*.c; do
  b=$(basename "$f" .c)
  if "$Z" cc -target x86_64-windows-msvc -c -ffreestanding -fno-builtin -Wno-everything \
      -D_WIN64 -D_AMD64_ -DAMD64 -DPOOL_NX_OPTIN=1 \
      -Dtry=__try -Dexcept=__except -Dfinally=__finally -Dleave=__leave \
      -I"$W/km" -I"$W/km/crt" -I"$W/shared" -I"$W/ucrt" -Isrc \
      "$f" -o "$OUT/$b.o" 2>"$OUT/$b.err"; then
    ok=$((ok+1))
  else
    fail=$((fail+1)); errs="$errs $b"
  fi
done
echo "compiled_ok=$ok fail=$fail"
[ -n "$errs" ] && echo "failed:$errs"
for e in "$OUT"/*.err; do
  if grep -q "error:" "$e" 2>/dev/null; then echo "--- $(basename "$e")"; grep "error:" "$e" | head -2; fi
done
exit 0

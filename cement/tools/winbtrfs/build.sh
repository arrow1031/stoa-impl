#!/usr/bin/env bash
set -u
SRC=/f/Workspace/.tools/fsd-corpus/winbtrfs
OUT=/tmp/btrfsbuild
cd "$SRC" || exit 1
python "$(cygpath -w /f/Workspace/.tools/patch_fileinfo.py)" "$(cygpath -w src/fileinfo.c)" >/dev/null 2>&1 || true
rm -rf "$OUT"; mkdir -p "$OUT"
export ZIG_GLOBAL_CACHE_DIR=/tmp/zgR-$$ ZIG_LOCAL_CACHE_DIR=/tmp/zlR-$$
Z=/f/Workspace/.tools/ziglang/zig.exe
W="/c/Program Files (x86)/Windows Kits/10/Include/10.0.26100.0"

cc_base() {
  "$Z" cc -target x86_64-windows-msvc -c -ffreestanding -fno-builtin -fno-sanitize=all -Wno-everything \
    -D_WIN64 -D_AMD64_ -DAMD64 -DPOOL_NX_OPTIN=1 \
    -Dtry=__try -Dexcept=__except -Dfinally=__finally -Dleave=__leave \
    -DFILE_RENAME_IGNORE_READONLY_ATTRIBUTE=0x40 -DFILE_RENAME_REPLACE_IF_EXISTS=0x1 \
    -DFILE_RENAME_POSIX_SEMANTICS=0x2 \
    -DFILE_LINK_REPLACE_IF_EXISTS=0x1 -DFILE_LINK_POSIX_SEMANTICS=0x2 \
    -DFILE_LINK_IGNORE_READONLY_ATTRIBUTE=0x40 \
    -I"$W/km" -I"$W/km/crt" -I"$W/shared" -I"$W/ucrt" -Isrc "$@"
}

ok=0; fail=0; errs=""
for f in src/*.c; do
  b=$(basename "$f" .c)
  if cc_base "$f" -o "$OUT/$b.o" 2>"$OUT/$b.err"; then ok=$((ok+1)); else fail=$((fail+1)); errs="$errs $b"; fi
done
echo "[main] ok=$ok fail=$fail $errs"

ZSTD="entropy_common error_private fse_compress fse_decompress hist huf_compress huf_decompress zstd_common zstd_compress zstd_compress_literals zstd_compress_sequences zstd_compress_superblock zstd_ddict zstd_decompress zstd_decompress_block zstd_double_fast zstd_fast zstd_lazy zstd_ldm zstd_opt xxhash"
zok=0; zfail=0; zerrs=""
for n in $ZSTD; do
  f=$(ls src/zstd/lib/*/"$n".c 2>/dev/null | head -1)
  if [ -z "$f" ]; then zfail=$((zfail+1)); zerrs="$zerrs $n(missing)"; continue; fi
  if cc_base -DZSTD_DEPS_MALLOC -DXXH_NO_STDLIB -include src/zstd-shim.h "$f" -o "$OUT/zs_$n.o" 2>"$OUT/zs_$n.err"; then zok=$((zok+1)); else zfail=$((zfail+1)); zerrs="$zerrs $n"; fi
done
echo "[zstd] ok=$zok fail=$zfail $zerrs"

ZLIB="adler32 deflate inffast inflate inftrees trees zutil"
lok=0; lfail=0; lerrs=""
for n in $ZLIB; do
  if cc_base -DNO_GZIP -DZ_SOLO "src/zlib/$n.c" -o "$OUT/zl_$n.o" 2>"$OUT/zl_$n.err"; then lok=$((lok+1)); else lfail=$((lfail+1)); lerrs="$lerrs $n"; fi
done
echo "[zlib] ok=$lok fail=$lfail $lerrs"

for e in "$OUT"/*.err; do
  if grep -q "error:" "$e" 2>/dev/null; then echo "--- $(basename "$e")"; grep "error:" "$e" | head -2; fi
done
exit 0

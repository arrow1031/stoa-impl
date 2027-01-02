"""build.py — C0 压缩引擎（独立小库）构建/测试/读数入口

用法（python 用仓库约定的 DSH 运行时）：
    python build.py build            编译内核对象（freestanding 符号检查）+ measure.exe
    python build.py test             独立测试（plain 必须绿 + 4 个变异变体必须红）
    python build.py readout          真实语料读数（生成 build/readout.json 并打印表）
    python build.py readout-index    v4 页级 chunk 索引读数（生成 build/index-readout.json）

产物全部落在 C0-压缩引擎/build/（已被 .gitignore 忽略），不进仓。
"""
from __future__ import annotations

import os
import shutil
import subprocess
import sys
from pathlib import Path

PKG = Path(__file__).resolve().parent
REPO = PKG.parent
# ★task-227：压缩引擎 6 个源已并入 40（唯一实现点在 40-元数据引擎/）——
#   本脚本（C0 原型证据面）只保留测试/度量，源码路径改指 40。
SRC = REPO / "40-元数据引擎"
BUILD = Path(os.environ.get("STFS_C0_BUILD_DIR", str(PKG / "build")))


def find_zig() -> str | None:
    env = os.environ.get("ZIG")
    if env and Path(env).is_file():
        return env
    try:
        sys.path.insert(0, str(REPO / "verify"))
        import stfs_pkg  # type: ignore
        z = stfs_pkg.find_zig(REPO)
        if z:
            return z
    except Exception:
        pass
    for cand in (REPO / ".tools" / "ziglang" / "zig.exe",
                 Path(r"F:\Workspace\.tools\ziglang\zig.exe")):
        if cand.is_file():
            return str(cand)
    return shutil.which("zig")


def _env() -> dict[str, str]:
    BUILD.mkdir(parents=True, exist_ok=True)
    tmp = BUILD / "zig-tmp"
    tmp.mkdir(parents=True, exist_ok=True)
    cache = BUILD / "zig-cache"
    cache.mkdir(parents=True, exist_ok=True)
    e = dict(os.environ)
    for k in ("TMP", "TEMP", "TMPDIR"):
        e[k] = str(tmp)
    e["ZIG_GLOBAL_CACHE_DIR"] = str(cache)
    e["ZIG_LOCAL_CACHE_DIR"] = str(cache)
    return e


def _coff_undefined_externals(path: Path) -> list[str]:
    """解析 COFF 对象符号表：返回 SectionNumber==0 且 StorageClass==2 的外部符号名。"""
    data = path.read_bytes()
    if len(data) < 20:
        raise SystemExit("object too small")
    sym_ptr = int.from_bytes(data[8:12], "little")
    sym_cnt = int.from_bytes(data[12:16], "little")
    if sym_ptr == 0 or sym_cnt == 0:
        return []
    strtab_off = sym_ptr + sym_cnt * 18
    undef: list[str] = []
    i = 0
    while i < sym_cnt:
        off = sym_ptr + i * 18
        rec = data[off:off + 18]
        name_field = rec[0:8]
        sec_num = int.from_bytes(rec[12:14], "little", signed=True)
        storage_class = rec[16]
        aux = rec[17]
        if name_field[0:4] == b"\x00\x00\x00\x00":
            stroff = int.from_bytes(name_field[4:8], "little")
            if stroff < len(data) - strtab_off:
                base = strtab_off + stroff
                end = data.find(b"\x00", base)
                name = data[base:end].decode("utf-8", "replace") if end >= 0 else ""
            else:
                name = ""
        else:
            name = name_field.split(b"\x00", 1)[0].decode("utf-8", "replace")
        if sec_num == 0 and storage_class == 2 and name:
            undef.append(name)
        i += 1 + aux
    return undef


def _coff_defined_externals(path: Path) -> set[str]:
    """解析 COFF 对象符号表：返回 StorageClass==2 且已定义（SectionNumber!=0）的符号名。"""
    data = path.read_bytes()
    sym_ptr = int.from_bytes(data[8:12], "little")
    sym_cnt = int.from_bytes(data[12:16], "little")
    if sym_ptr == 0 or sym_cnt == 0:
        return set()
    strtab_off = sym_ptr + sym_cnt * 18
    out: set[str] = set()
    i = 0
    while i < sym_cnt:
        off = sym_ptr + i * 18
        rec = data[off:off + 18]
        name_field = rec[0:8]
        sec_num = int.from_bytes(rec[12:14], "little", signed=True)
        storage_class = rec[16]
        aux = rec[17]
        if name_field[0:4] == b"\x00\x00\x00\x00":
            stroff = int.from_bytes(name_field[4:8], "little")
            base = strtab_off + stroff
            end = data.find(b"\x00", base) if stroff < len(data) - strtab_off else -1
            name = data[base:end].decode("utf-8", "replace") if end >= 0 else ""
        else:
            name = name_field.split(b"\x00", 1)[0].decode("utf-8", "replace")
        if sec_num != 0 and storage_class == 2 and name:
            out.add(name)
        i += 1 + aux
    return out


KERNEL_FLAGS = [
    "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2",
    "-ffreestanding", "-fno-builtin", "-fno-stack-protector",
    "-fno-asynchronous-unwind-tables",
    "-Wframe-larger-than=1024",
]


def run(cmd: list[str], cwd: Path | None = None, input_bytes: bytes | None = None,
        timeout: int = 600) -> subprocess.CompletedProcess:
    proc = subprocess.run(cmd, cwd=str(cwd or PKG), env=_env(), input=input_bytes,
                          capture_output=True, timeout=timeout)
    return proc


def compile_kernel_object() -> Path:
    zig = find_zig()
    if not zig:
        raise SystemExit("找不到 zig（设 ZIG / 放 .tools/ziglang/）")
    out = BUILD / "lz4_block.o"
    cmd = [zig, "cc", *KERNEL_FLAGS, "-I", str(PKG), "-I", str(SRC), "-c", str(SRC / "lz4_block.c"),
           "-o", str(out)]
    proc = run(cmd)
    if proc.returncode != 0:
        raise SystemExit("kernel compile failed:\n" + proc.stdout.decode("utf-8", "replace") + proc.stderr.decode("utf-8", "replace"))
    # freestanding 自证：对象里不能有未定义外部符号（无 memcpy/printf/malloc 依赖）。
    undef = _coff_undefined_externals(out)
    if undef:
        raise SystemExit("kernel object has undefined external symbols: " + ", ".join(undef))
    print("kernel object OK (freestanding, no undefined external symbols):", out.name)
    return out


def compile_chunk_index_object() -> Path:
    zig = find_zig()
    if not zig:
        raise SystemExit("找不到 zig（设 ZIG / 放 .tools/ziglang/）")
    out = BUILD / "chunk_index.o"
    cmd = [zig, "cc", *KERNEL_FLAGS, "-I", str(PKG), "-I", str(SRC), "-c", str(SRC / "chunk_index.c"),
           "-o", str(out)]
    proc = run(cmd)
    if proc.returncode != 0:
        raise SystemExit("chunk_index compile failed:\n" + proc.stdout.decode("utf-8", "replace") + proc.stderr.decode("utf-8", "replace"))
    undef = _coff_undefined_externals(out)
    if undef:
        raise SystemExit("chunk_index object has undefined external symbols: " + ", ".join(undef))
    print("chunk_index object OK (freestanding, no undefined external symbols):", out.name)
    return out


def compile_chunk_read_object() -> Path:
    zig = find_zig()
    if not zig:
        raise SystemExit("找不到 zig（设 ZIG / 放 .tools/ziglang/）")
    out = BUILD / "chunk_read.o"
    cmd = [zig, "cc", *KERNEL_FLAGS, "-I", str(PKG), "-I", str(SRC), "-c", str(SRC / "chunk_read.c"),
           "-o", str(out)]
    proc = run(cmd)
    if proc.returncode != 0:
        raise SystemExit("chunk_read compile failed:\n" + proc.stdout.decode("utf-8", "replace") + proc.stderr.decode("utf-8", "replace"))
    # chunk_read 是**子系统**的一层：它按设计会引用同目录另外两个 freestanding 对象
    # （chunk_index.o 的索引解码、lz4_block.o 的解压）。所以判据是「未定义符号全部由
    # 本子系统自己提供」——出现任何别的东西（memcpy/malloc/printf…）就是外部依赖 ⇒ 红。
    siblings = set()
    for name in ("lz4_block.o", "chunk_index.o"):
        path = BUILD / name
        if not path.is_file():
            raise SystemExit(f"missing sibling object {name} (run compile_kernel_object/compile_chunk_index_object first)")
        siblings |= _coff_defined_externals(path)
    undef = [s for s in _coff_undefined_externals(out) if s not in siblings]
    if undef:
        raise SystemExit("chunk_read object has external symbol dependencies (not provided by the freestanding subsystem): " + ", ".join(undef))
    print("chunk_read object OK (freestanding; only sibling symbols unresolved):", out.name)
    return out


def compile_chunk_write_object() -> Path:
    zig = find_zig()
    if not zig:
        raise SystemExit("找不到 zig（设 ZIG / 放 .tools/ziglang/）")
    out = BUILD / "chunk_write.o"
    cmd = [zig, "cc", *KERNEL_FLAGS, "-I", str(PKG), "-I", str(SRC), "-c", str(SRC / "chunk_write.c"),
           "-o", str(out)]
    proc = run(cmd)
    if proc.returncode != 0:
        raise SystemExit("chunk_write compile failed:\n" + proc.stdout.decode("utf-8", "replace") + proc.stderr.decode("utf-8", "replace"))
    # 与 chunk_read 同口径：写侧按设计引用同目录的 chunk_index / chunk_read / lz4_block
    # （索引编码、读回校验、压缩器）。出现任何**别的**未定义符号（memcpy/malloc/printf…）
    # 就说明 freestanding 破了 ⇒ 红。
    siblings = set()
    for name in ("lz4_block.o", "chunk_index.o", "chunk_read.o"):
        path = BUILD / name
        if not path.is_file():
            raise SystemExit(f"missing sibling object {name} (compile siblings first)")
        siblings |= _coff_defined_externals(path)
    undef = [s for s in _coff_undefined_externals(out) if s not in siblings]
    if undef:
        raise SystemExit("chunk_write object has external symbol dependencies (not provided by the freestanding subsystem): " + ", ".join(undef))
    print("chunk_write object OK (freestanding; only sibling symbols unresolved):", out.name)
    return out


def compile_cw_test(tag: str, defines: list[str] | None = None) -> Path:
    zig = find_zig()
    if not zig:
        raise SystemExit("找不到 zig")
    out = BUILD / f"test_chunk_write_{tag}.exe"
    cmd = [zig, "cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2",
           *(defines or []), "-I", str(PKG), "-I", str(SRC),
           str(PKG / "test" / "test_chunk_write.c"), str(SRC / "chunk_write.c"),
           str(SRC / "chunk_read.c"), str(SRC / "chunk_index.c"),
           str(SRC / "lz4_block.c"), "-o", str(out)]
    proc = run(cmd)
    if proc.returncode != 0:
        raise SystemExit(f"cw test build failed ({tag}):\n" + proc.stdout.decode("utf-8", "replace") + proc.stderr.decode("utf-8", "replace"))
    return out


def compile_chunk_sched_object() -> Path:
    zig = find_zig()
    if not zig:
        raise SystemExit("找不到 zig")
    out = BUILD / "chunk_sched.o"
    cmd = [zig, "cc", *KERNEL_FLAGS, "-I", str(PKG), "-I", str(SRC), "-c", str(SRC / "chunk_sched.c"),
           "-o", str(out)]
    proc = run(cmd)
    if proc.returncode != 0:
        raise SystemExit("chunk_sched compile failed:\n" + proc.stdout.decode("utf-8", "replace") + proc.stderr.decode("utf-8", "replace"))
    undef = _coff_undefined_externals(out)
    if undef:
        raise SystemExit("chunk_sched object has undefined external symbols: " + ", ".join(undef))
    print("chunk_sched object OK (freestanding, no undefined external symbols):", out.name)
    return out


def compile_chunk_handoff_object() -> Path:
    zig = find_zig()
    if not zig:
        raise SystemExit("找不到 zig")
    out = BUILD / "chunk_handoff.o"
    cmd = [zig, "cc", *KERNEL_FLAGS, "-I", str(PKG), "-I", str(SRC), "-c", str(SRC / "chunk_handoff.c"),
           "-o", str(out)]
    proc = run(cmd)
    if proc.returncode != 0:
        raise SystemExit("chunk_handoff compile failed:\n" + proc.stdout.decode("utf-8", "replace") + proc.stderr.decode("utf-8", "replace"))
    siblings = set()
    for name in ("lz4_block.o", "chunk_index.o", "chunk_read.o", "chunk_write.o"):
        path = BUILD / name
        if not path.is_file():
            raise SystemExit(f"missing sibling object {name} (compile C0 siblings first)")
        siblings |= _coff_defined_externals(path)
    undef = [s for s in _coff_undefined_externals(out) if s not in siblings]
    if undef:
        raise SystemExit("chunk_handoff object has external symbol dependencies (not provided by the freestanding subsystem): " + ", ".join(undef))
    print("chunk_handoff object OK (freestanding; only sibling symbols unresolved):", out.name)
    return out


def compile_csg_test(tag: str, defines: list[str] | None = None) -> Path:
    zig = find_zig()
    if not zig:
        raise SystemExit("找不到 zig")
    out = BUILD / f"test_chunk_sched_{tag}.exe"
    cmd = [zig, "cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2",
           *(defines or []), "-I", str(PKG), "-I", str(SRC),
           str(PKG / "test" / "test_chunk_sched.c"), str(SRC / "chunk_sched.c"),
           "-o", str(out)]
    proc = run(cmd)
    if proc.returncode != 0:
        raise SystemExit(f"csg test build failed ({tag}):\n" + proc.stdout.decode("utf-8", "replace") + proc.stderr.decode("utf-8", "replace"))
    return out


def compile_ch_test(tag: str, defines: list[str] | None = None) -> Path:
    zig = find_zig()
    if not zig:
        raise SystemExit("找不到 zig")
    out = BUILD / f"test_chunk_handoff_{tag}.exe"
    cmd = [zig, "cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2",
           *(defines or []), "-I", str(PKG), "-I", str(SRC), "-I", str(PKG / "test"),
           str(PKG / "test" / "test_chunk_handoff.c"), str(SRC / "chunk_handoff.c"),
           str(SRC / "chunk_write.c"), str(SRC / "chunk_read.c"),
           str(SRC / "chunk_index.c"), str(SRC / "lz4_block.c"),
           "-o", str(out)]
    proc = run(cmd)
    if proc.returncode != 0:
        raise SystemExit(f"ch test build failed ({tag}):\n" + proc.stdout.decode("utf-8", "replace") + proc.stderr.decode("utf-8", "replace"))
    return out


def compile_index_tool(defines: list[str] | None = None) -> Path:
    zig = find_zig()
    if not zig:
        raise SystemExit("找不到 zig")
    out = BUILD / "measure_index.exe"
    cmd = [zig, "cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2",
           *(defines or []), "-I", str(PKG), "-I", str(SRC), str(PKG / "measure_index.c"),
           str(SRC / "chunk_index.c"), str(SRC / "lz4_block.c"), "-o", str(out)]
    proc = run(cmd)
    if proc.returncode != 0:
        raise SystemExit("index tool compile failed:\n" + proc.stdout.decode("utf-8", "replace") + proc.stderr.decode("utf-8", "replace"))
    return out


def compile_index_test(tag: str, defines: list[str] | None = None) -> Path:
    zig = find_zig()
    if not zig:
        raise SystemExit("找不到 zig")
    out = BUILD / f"test_chunk_index_{tag}.exe"
    cmd = [zig, "cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2",
           *(defines or []), "-I", str(PKG), "-I", str(SRC),
           str(PKG / "test" / "test_chunk_index.c"), str(SRC / "chunk_index.c"),
           "-o", str(out)]
    proc = run(cmd)
    if proc.returncode != 0:
        raise SystemExit(f"index test build failed ({tag}):\n" + proc.stdout.decode("utf-8", "replace") + proc.stderr.decode("utf-8", "replace"))
    return out


def compile_cr_test(tag: str, defines: list[str] | None = None) -> Path:
    zig = find_zig()
    if not zig:
        raise SystemExit("找不到 zig")
    out = BUILD / f"test_chunk_read_{tag}.exe"
    cmd = [zig, "cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2",
           *(defines or []), "-I", str(PKG), "-I", str(SRC),
           str(PKG / "test" / "test_chunk_read.c"), str(SRC / "chunk_read.c"),
           str(SRC / "chunk_index.c"), str(SRC / "lz4_block.c"),
           "-o", str(out)]
    proc = run(cmd)
    if proc.returncode != 0:
        raise SystemExit(f"cr test build failed ({tag}):\n" + proc.stdout.decode("utf-8", "replace") + proc.stderr.decode("utf-8", "replace"))
    return out


def compile_tool(defines: list[str] | None = None, out_name: str = "measure.exe") -> Path:
    zig = find_zig()
    if not zig:
        raise SystemExit("找不到 zig")
    out = BUILD / out_name
    cmd = [zig, "cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2",
           *(defines or []), "-I", str(PKG), "-I", str(SRC), str(PKG / "measure.c"),
           str(SRC / "lz4_block.c"), "-o", str(out)]
    proc = run(cmd)
    if proc.returncode != 0:
        raise SystemExit("tool compile failed:\n" + proc.stdout.decode("utf-8", "replace") + proc.stderr.decode("utf-8", "replace"))
    return out


def compile_test(tag: str, defines: list[str] | None = None) -> Path:
    zig = find_zig()
    if not zig:
        raise SystemExit("找不到 zig")
    out = BUILD / f"test_lz4_{tag}.exe"
    cmd = [zig, "cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2",
           *(defines or []), "-I", str(PKG), "-I", str(SRC),
           str(PKG / "test" / "test_lz4.c"), str(SRC / "lz4_block.c"),
           "-o", str(out)]
    proc = run(cmd)
    if proc.returncode != 0:
        raise SystemExit(f"test build failed ({tag}):\n" + proc.stdout.decode("utf-8", "replace") + proc.stderr.decode("utf-8", "replace"))
    return out


def main(argv: list[str]) -> int:
    if len(argv) < 2 or argv[1] in ("-h", "--help"):
        print("usage: build.py build|test|readout|readout-index")
        return 0
    action = argv[1]
    if action == "build":
        compile_kernel_object()
        compile_chunk_index_object()
        compile_chunk_read_object()
        compile_chunk_write_object()
        compile_chunk_sched_object()
        compile_chunk_handoff_object()
        exe = compile_tool()
        iexe = compile_index_tool()
        cexe = compile_cr_test("plain", [])
        wexe = compile_cw_test("plain", [])
        sexe = compile_csg_test("plain", [])
        hexe = compile_ch_test("plain", [])
        print("built:", exe, iexe, cexe, wexe, sexe, hexe)
        return 0
    if action == "test":
        sys.path.insert(0, str(PKG / "test"))
        import run_tests  # type: ignore
        return run_tests.main([])
    if action == "readout":
        sys.path.insert(0, str(PKG / "test"))
        import run_readout  # type: ignore
        return run_readout.main(sys.argv[2:])
    if action == "readout-index":
        sys.path.insert(0, str(PKG / "test"))
        import run_index_readout  # type: ignore
        return run_index_readout.main(sys.argv[2:])
    print("unknown action:", action)
    return 2


if __name__ == "__main__":
    raise SystemExit(main(sys.argv))
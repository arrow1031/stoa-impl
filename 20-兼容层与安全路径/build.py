#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
build.py — 动作 20（兼容层与安全路径）构建 / 测试 / 静态检查
============================================================================
本文件是**适配器**：六阶段构建与静态检查的实现在共享库
`verify/stfs_pkg.py`（实现仓基础设施，所有实现包复用）。

用法：
    python build.py                 # 阶段 0（规范常量字面量锁定）+ 构建 + 跑全部测试与检查
    python build.py --clean         # 先清 build/ 再构建
    python build.py --skip-tests    # 只编译与静态检查
    python build.py --spec-lock-check [--root DIR]   # 只跑阶段 0（可指向副本目录做负对照）
    python build.py --self-test     # 用**合成违规**验证阶段 0 的检测器**有牙**

依赖：Python ≥ 3.8；zig（ZIG 环境变量 / PATH / <仓库根>/.tools/ziglang/）；
      stfs.h（fs-api-design 子模块：git submodule update --init）。

────────────────────────────────────────────────────────────────────────────
阶段 0：**规范常量的字面量锁定**（机械判据；`W5`，见 `FREEZE.md` §0.2）
────────────────────────────────────────────────────────────────────────────
病根：**字面量不取自规范**。已造成两次**只在真固件现形**的缺陷
（`last_block` 偏移 20→24 的容量误读；`STFS_EFI_TIMEOUT` 15→18 /
`STFS_EFI_MEDIA_CHANGED` 11→13 的误判）。补几条断言只是治标——**治本是把"漏锁"变成机器能查的规则**：

    规则：`safepath_uefi_types.h` 里**每一个规范常量**（对象式宏）
          都必须在 `safepath_platform_uefi.c` 里有一条 **取值对拍** 的
          `STFS_STATIC_ASSERT(<常量> == <取自规范的字面量>...)`。

将来在该头里**新增一个常量而忘了锁** ⇒ 本阶段立刻红（并指名道姓）。函数式宏
（`STFS_EFIERR(n)` / `STFS_EFI_IS_ERROR(s)`）不是常量，不在此列。

为什么做在**本包 build.py** 而不是共享设施：本包是"字面量对拍"纪律的**所有者**
（`safepath_uefi_types.h` 的全部常量都是 UEFI 规范字面量）。改 `verify/**` 的结构
需先上报统筹（`尾巴流-起流.md` §4），而包内阶段化检查是**锁定面内**的加性改动。
"""

import os
import re
import sys
import subprocess
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "verify"))
import stfs_pkg as pkg  # noqa: E402

SPEC = pkg.PackageSpec(
    name="20-兼容层与安全路径",
    sources=[
        "safepath.c",
        "safepath_crc32c.c",
        "safepath_platform_user.c",
        "safepath_platform_uefi.c",
        # task-200：卷头 v3 的构造/校验/判定（纯函数，三端与库的唯一判定实现点）
        "stfs_volhead.c",
    ],
    headers=["safepath.h", "stfs_disk_layout.h", "safepath_uefi_types.h", "stfs_volhead.h"],
    # S5 的取证用例（硬件 CRC32C 的等价性与加速比）在**独立 TU**里：
    # 由 test_main.c 的 run_test() 调 `stfs_test_crc32c_hw_run()` 并回填计数。
    tests=["test/test_main.c", "test/test_device.c", "test/test_crc32c_hw.c",
           # task-200：卷头 v3 的 7 格判定用例 + 写读回环 + 预留/CRC 有牙 + 三端翻译表
           "test/test_volhead.c"],
    # 测试引用的共享夹具头（verify/fixtures/stfs_fixture.h）：
    # 最小卷参数与摆放以夹具为唯一来源（COORDINATION §4.1 U3 收敛），
    # 本包测试只读引用，不自建第二份字面量。
    includes=["verify/fixtures"],
    # 可进 UEFI 固件（B0）的单元：核心 + CRC + UEFI 包装
    uefi_sources=["safepath.c", "safepath_crc32c.c", "safepath_platform_uefi.c",
                  "stfs_volhead.c"],
    # B6（一块对一库、多系统同库）：opt-in 静态库产物 —— 同一份源码出 Windows/Linux/UEFI 三库。
    # 落点与命名见 `verify/stfs_pkg.py` 文件头；本项**只影响构建产物**，功能源码零改动。
    lib_targets=["windows-x86_64", "linux-x86_64", "uefi-x86_64"],
    ac_prefix="AC-20",
    ac_first=1,
    ac_last=14,
    format_header="stfs_disk_layout.h",
    format_constants={
        "STFS_DISK_FORMAT_VERSION": "2",
        # task-200：卷头 v3（卷首 512 B）。总账版本仍是 2 —— 卷头版本与总账版本是两个字段。
        "STFS_VOLHEAD_VERSION": "3",
        "STFS_VOLHEAD_STRUCT_SIZE": "512",
        "STFS_VOLHEAD_FEATURE_SET_SIZE": "24",
        "STFS_VOLHEAD_PRIMARY_LBA": "0",
        "STFS_VOLHEAD_COPY_LBA": "2",
        "STFS_VOLHEAD_INCOMPAT_CHUNK_COMPRESSION": "1",  # 头里是 0x…1ull；format_constants 按十进制比较（_header_defines）
        "STFS_LAYOUT_COMPAT_SECTORS": "65536",
        "STFS_LAYOUT_LEDGER_SECTORS": "512",
        "STFS_LAYOUT_LEDGER_PRIMARY_LBA": "65536",
        "STFS_LAYOUT_BOOT_TABLE_LBA": "66048",
        "STFS_LAYOUT_EVENT_LOG_LBA": "66049",
        "STFS_LAYOUT_EVENT_LOG_SECTORS": "256",
        "STFS_LAYOUT_EVENT_BORROW_LBA": "66305",
        "STFS_LAYOUT_EVENT_BORROW_SECTORS": "64",
        "STFS_LAYOUT_MIN_PARTITION_SECTORS": "136832",
    },
    struct_sizes=[
        ("stfs_disk_ledger_t", 104, "总账"),
        ("stfs_disk_boot_table_t", 120, "引导表"),
        ("stfs_disk_event_record_t", 64, "事件记录"),
    ],
    size_anchor=("stfs_disk_event_record_t", "STFS_SAFEPATH_EVENT_SIZE"),
    stale_tokens=("六个操作", "六个入口"),
    meta_doc="20-兼容层与安全路径/开发包.md",
)

# ═══════════════════════════════════════════════════════════════════════════
# 阶段 0：规范常量的字面量锁定（机械判据）
# ═══════════════════════════════════════════════════════════════════════════

SPEC_CONST_HEADER = "safepath_uefi_types.h"
SPEC_CONST_ASSERT_SRC = "safepath_platform_uefi.c"

# 对象式宏：`#define STFS_X <body>`（名字后**紧跟 `(`** 的才是函数式宏，见下）
_OBJ_DEF_RE = re.compile(r"^\s*#\s*define\s+(STFS_[A-Z0-9_]+)(?!\()\s*(.*?)\s*$")
# 函数式宏：C 语言规定 `#define NAME(args)` 的 `(` 必须**紧贴**名字
_FUNC_DEF_RE = re.compile(r"^\s*#\s*define\s+(STFS_[A-Z0-9_]+)\(")


def spec_constant_names(header_text: str) -> list[str]:
    """头文件里的**规范常量**（对象式宏）名字，按出现次序、去重。

    排除两类（都是**不是常量**的东西）：
      · 函数式宏（`STFS_EFIERR(n)` / `STFS_EFI_IS_ERROR(s)`）—— 它们没有"取值"可对拍；
      · 无宏体的 `#define`（如守卫用的裸 `#ifndef` 形态里不会出现，稳妥起见跳过）。
    """
    names: list[str] = []
    for line in header_text.splitlines():
        if _FUNC_DEF_RE.match(line):
            continue
        m = _OBJ_DEF_RE.match(line)
        if not m:
            continue
        name, body = m.group(1), m.group(2)
        if not body:
            continue
        if name not in names:
            names.append(name)
    return names


def has_value_lock(assert_src_text: str, name: str) -> bool:
    """断言源里是否有一条**取值对拍**：`STFS_STATIC_ASSERT(<name> == ...)`。

    只认 `==`：`>=` / `!=` 之类不是"锁住规范字面量"，锁不住就不算锁。
    """
    return re.search(rf"STFS_STATIC_ASSERT\(\s*{re.escape(name)}\s*==",
                     assert_src_text) is not None


def check_spec_constant_locks(root: Path, quiet: bool = False) -> int:
    """返回 0 = 全部常量都有取值对拍断言；1 = 有漏锁（并逐条指名）。"""
    header = root / SPEC_CONST_HEADER
    assert_src = root / SPEC_CONST_ASSERT_SRC
    problems: list[str] = []
    if not header.is_file():
        problems.append(f"缺头文件：{header}")
    if not assert_src.is_file():
        problems.append(f"缺断言源：{assert_src}")
    if problems:
        for p in problems:
            print(f"  FAIL  {p}")
        return 1

    names = spec_constant_names(header.read_text(encoding="utf-8", errors="replace"))
    text = assert_src.read_text(encoding="utf-8", errors="replace")
    missing = [n for n in names if not has_value_lock(text, n)]
    if not quiet:
        print("=== [0/6] 阶段 0：规范常量字面量锁定 ===")
        print(f"  规范常量 {len(names)} 个（{SPEC_CONST_HEADER}）"
              f"，取值对拍断言覆盖 {len(names) - len(missing)} 个（{SPEC_CONST_ASSERT_SRC}）")
    if missing:
        print(f"  FAIL  这些规范常量在 {SPEC_CONST_ASSERT_SRC} 里**没有取值对拍断言**："
              f"{', '.join(missing)}")
        print("       —— 字面量必须取自规范并逐值锁住；漏锁 ⇒ 只在真固件现形的静默缺陷"
              "（先例：last_block 偏移、TIMEOUT/MEDIA_CHANGED 取值）")
        return 1
    if not quiet:
        print(f"  OK    全部 {len(names)} 个规范常量都有取值对拍断言")
    return 0


# 自检用例：(说明, 头文本, 断言文本, 期望 rc)
_SELF_TEST_CASES = [
    ("全覆盖 ⇒ 通过",
     "#define STFS_A 1u\n#define STFS_B 2u\n",
     "STFS_STATIC_ASSERT(STFS_A == 1u, \"a\");\nSTFS_STATIC_ASSERT(STFS_B == 2u, \"b\");\n", 0),
    ("漏锁一个 ⇒ 必红",
     "#define STFS_A 1u\n#define STFS_B 2u\n",
     "STFS_STATIC_ASSERT(STFS_A == 1u, \"a\");\n", 1),
    ("右值不平移（只写 >= 不算锁）⇒ 必红",
     "#define STFS_A 1u\n",
     "STFS_STATIC_ASSERT(STFS_A >= 1u, \"a\");\n", 1),
    ("**头里新增常量、断言文件未同步**（本条判据的存在理由）⇒ 必红",
     "#define STFS_A 1u\n#define STFS_B 2u\n#define STFS_C_NEW 3u\n",
     "STFS_STATIC_ASSERT(STFS_A == 1u, \"a\");\nSTFS_STATIC_ASSERT(STFS_B == 2u, \"b\");\n", 1),
    ("函数式宏不算常量（不误伤 STFS_EFIERR(n) / STFS_EFI_IS_ERROR(s)）",
     "#define STFS_F(n) (0x8000000000000000ULL | (uint64_t)(n))\n"
     "#define STFS_G(s) (((int64_t)(s)) < 0)\n#define STFS_A 1u\n",
     "STFS_STATIC_ASSERT(STFS_A == 1u, \"a\");\n", 0),
    ("带空格的 `#define X (…)` 是**对象式**宏（EFI_SUCCESS 就是这个形态）",
     "#define STFS_A ((stfs_efi_status_t)0)\n",
     "", 1),
    ("未定义的常量不算（空头文件 ⇒ 无事可锁）",
     "", "", 0),
]


def run_self_test() -> int:
    """用**合成违规**验证阶段 0 的检测器**有牙**（"不会报警的检测器等于没有"）。"""
    print("==== 阶段 0（规范常量锁定）自检 ====")
    bad = 0
    for i, (label, hdr, src, want) in enumerate(_SELF_TEST_CASES, 1):
        names = spec_constant_names(hdr)
        missing = [n for n in names if not has_value_lock(src, n)]
        got = 1 if missing else 0
        ok = (got == want)
        if not ok:
            bad += 1
        print(f"  {'OK  ' if ok else 'FAIL'} [{i}] {label}   "
              f"（常量={names} 漏={missing} 期望 rc={want} 实得 {got}）")
    print(f"\n{len(_SELF_TEST_CASES)} 例：通过 {len(_SELF_TEST_CASES) - bad}，失败 {bad}")
    if bad:
        print("==> 检测器**没有牙**，先修它再用它判别人。")
        return 1
    print("==> 检测器有牙（能抓到合成的漏锁/劣质断言）。")
    return 0


# ═══════════════════════════════════════════════════════════════════════════
# 阶段 K：`__KERNEL__` 档（内核构建）的**独立**编译判据
#
# 为什么必须单独一段、**不能**塞进 UEFI 那段：UEFI 走第 ③ 档（freestanding 自声明），
# 内核走第 ① 档（`<linux/string.h>`）。混在一起就会出现"UEFI 编过 ⇒ 以为内核档也对"
# —— 那是判据问错了问题（本仓已踩过多次）。
#
# 正例：`-D__KERNEL__ -ffreestanding -nostdinc -I<假 linux 头>` 编 `safepath.c` ⇒ EXIT=0。
# 负例：把内核档临时改回 `<string.h>` ⇒ **必须红**（证明这一档是**承重**的，不是装饰）。
# 夹具：`test/kfake/linux/{types,stddef,string,limits}.h` —— 其中 `string.h` 刻意把
# `memcpy`/`memset` 定义成**宏**（模拟内核 FORTIFY），负例才咬得住。
# ═══════════════════════════════════════════════════════════════════════════

KFAKE_DIR = "test/kfake"
KERNEL_TIER_SRC = "safepath.c"


def _resolve_zig(root: Path) -> str | None:
    """阶段 K 的 zig 解析：比 `pkg.find_zig(root)` 多认几级（**本函数在包目录上调**）。

    为什么不能只用 `pkg.find_zig(root)`：那个函数的 `root` 约定是**仓根**（它内部只试
    `<root>/.tools` 与 `<root>/../.tools`）。阶段 K 传进来的是**包目录**，于是
    `<包>/../.tools` = `<仓根>/.tools` —— 而本机 zig 在 **`<工作区>/.tools`**（仓根再上一级）
    ⇒ 直接跑 `python 20-.../build.py` 会**假红**"找不到 zig"，门禁 `gate_all` 同理。
    **假红的代价是有人会把判据关掉**（本仓已发生过），所以这里把三级都试一遍：
    环境变量 `ZIG` / PATH（沿用 `pkg.find_zig`）→ `STFS_TOOLS`（与 `windows-driver/drvbuild.py`
    同一约定）→ `<包>` / `<仓根>` / `<工作区>` 三级的 `.tools/ziglang/`。
    """
    zig = pkg.find_zig(root)
    if zig is not None:
        return zig
    cands: list[Path] = []
    env_tools = os.environ.get("STFS_TOOLS")
    if env_tools:
        cands += [Path(env_tools) / "ziglang/zig.exe", Path(env_tools) / "ziglang/zig"]
    for up in (root, root.parent, root.parent.parent):
        cands += [up / ".tools/ziglang/zig.exe", up / ".tools/ziglang/zig"]
    for c in cands:
        if c.is_file():
            return str(c.resolve())
    return None


def check_kernel_tier(root: Path, quiet: bool = False) -> int:
    """返回 0 = 内核档正例编得过、负例编不过（两半都成立）；1 = 判据失效。"""
    zig = _resolve_zig(root)
    api = pkg.find_api_dir(root)
    kfake = root / KFAKE_DIR
    if not quiet:
        print("=== [K] 阶段 K：内核档（__KERNEL__）编译判据 ===")
    if zig is None:
        print("  FAIL  找不到 zig（阶段 K 需要真编译；设 ZIG 或把 zig 放进 PATH）")
        return 1
    if api is None:
        print("  FAIL  找不到 stfs.h（设 STFS_API_DIR 或初始化 fs-api-design）")
        return 1
    if not (kfake / "linux/string.h").is_file():
        print("  FAIL  缺假内核头夹具：" + str(kfake) + "/linux/string.h")
        return 1

    work = root / "build" / "kernel-tier"
    work.mkdir(parents=True, exist_ok=True)
    # zig 的缓存目录：与 `pkg.build()` 同一处口径。阶段 K 可能**先于** build() 独立运行
    # （`--kernel-tier-check`），那时环境里还没有这两个变量 ⇒ 这里补上（setdefault 不覆盖已有值）。
    os.environ.setdefault("ZIG_GLOBAL_CACHE_DIR", str(root / "build" / "zig-cache"))
    os.environ.setdefault("ZIG_LOCAL_CACHE_DIR", os.environ["ZIG_GLOBAL_CACHE_DIR"])
    common = ["-std=c11", "-Wall", "-Wextra", "-Werror", "-D__KERNEL__",
              "-ffreestanding", "-nostdinc", "-nostdlibinc", "-I", str(kfake),
              "-I", str(root), "-I", api]
    rc, out = pkg._capture([zig, "cc", *common, "-c", str(root / KERNEL_TIER_SRC),
                            "-o", str(work / "kernel_pos.o")])
    ok_pos = (rc == 0)
    if not quiet:
        print(("  OK    " if ok_pos else "  FAIL  ")
              + "正例：-D__KERNEL__ -nostdinc 编 " + KERNEL_TIER_SRC
              + "（取 <linux/string.h>）")
    if not ok_pos:
        print("        " + "\n        ".join(out.splitlines()[:8]))
        print("       —— 内核档编不过 ⇒ drv-linux 的 kbuild 会直接红；先修这一档，别去改夹具。")
        return 1

    # 负例：把内核档**临时改回** <string.h>（改的是 work 里的副本，绝不碰真源）。
    hdr = (root / "safepath.h").read_text(encoding="utf-8", errors="replace")
    mutated = hdr.replace("#  include <linux/string.h>", "#  include <string.h>", 1)
    if mutated == hdr:
        print("  FAIL  负例夹具失效：safepath.h 里找不到 "
              + repr("#  include <linux/string.h>") + "（内核档被改名/挪位了？）")
        return 1
    src = (root / KERNEL_TIER_SRC).read_text(encoding="utf-8", errors="replace")
    (work / "safepath_mut.c").write_text(src, encoding="utf-8")
    (work / "safepath.h").write_text(mutated, encoding="utf-8")
    # 负例额外挂**毒丸** `test/kfake/poison/string.h`（内容只有一条 `#error`）：
    # 判据要证明的是"内核档取 `<linux/string.h>` 是承重的"，而本机 zig 即便给了
    # `-nostdinc -nostdlibinc` 仍可能搜到自带的 C 库头 ⇒ 负例编得过、判据没牙（实测踩到）。
    # 真 kbuild 里没有 libc 头，毒丸把这件事**显式化**：正例不含 `<string.h>`，不受影响。
    rc_neg, out_neg = pkg._capture([zig, "cc", *common, "-I", str(kfake / "poison"),
                                    "-I", str(work),
                                    "-c", str(work / "safepath_mut.c"),
                                    "-o", str(work / "kernel_neg.o")])
    ok_neg = (rc_neg != 0)
    if not quiet:
        print(("  OK    " if ok_neg else "  FAIL  ")
              + "负例：把内核档改回 <string.h> ⇒ **必须编不过**（实得 EXIT="
              + str(rc_neg) + "）")
    if not ok_neg:
        print("       —— 负例编过了 ⇒ 这条判据**没有牙**：说明 <string.h> 在该编译面上可用，"
              "内核档的存在理由（-nostdinc）没被真正验到。")
        return 1
    if not quiet:
        first = next((ln for ln in out_neg.splitlines() if "error" in ln), "")
        print("        （负例首条错误：" + first.strip()[:120] + "）")
        print("  OK    内核档两半都成立：正例编得过 / 负例编不过")
    return 0


def _main() -> int:
    argv = sys.argv[1:]
    root = Path(__file__).resolve().parent
    if "--root" in argv:
        idx = argv.index("--root")
        try:
            root = Path(argv[idx + 1]).resolve()
        except IndexError:
            print("--root 需要一个目录参数")
            return 2
        del argv[idx:idx + 2]
    if "--self-test" in argv:
        return run_self_test()
    if "--spec-lock-check" in argv:
        rc = check_spec_constant_locks(root)
        print(f"==> 阶段 0 结论：{'FAIL' if rc else 'PASS'}")
        return rc
    if "--kernel-tier-check" in argv:
        rc = check_kernel_tier(root)
        print(f"==> 阶段 K 结论：{'FAIL' if rc else 'PASS'}")
        return rc
    rc = check_spec_constant_locks(Path(__file__).resolve().parent)
    if rc != 0:
        return rc
    # 阶段 K 在内核档这一维上**独立**判定（与 UEFI 段无关，理由见函数注释）。
    rc = check_kernel_tier(Path(__file__).resolve().parent)
    if rc != 0:
        return rc
    root = Path(__file__).resolve().parent
    rc = pkg.build_cli(SPEC, root)
    if rc != 0:
        return rc
    return run_durability_probe(root)


def run_durability_probe(pkg_root: Path) -> int:
    """写块落介质判据（同一实现、两种调用形状）。Windows 才跑；其余平台跳过。"""
    if os.name != "nt":
        print("=== [7/7] 写落介质判据：非 Windows ⇒ 跳过（POSIX 分支走 fsync，交叉编译已过）===")
        return 0
    zig = pkg.find_zig(pkg_root.parent)
    if not zig:
        print("  跳过：找不到 zig")
        return 0
    build_dir = pkg_root / "build"
    build_dir.mkdir(parents=True, exist_ok=True)
    exe = build_dir / "write_durability.exe"
    api = pkg_root.parent / "fs-api-design"
    src = pkg_root / "test" / "write_durability.c"
    plat = pkg_root / "safepath_platform_user.c"
    cmd = [zig, "cc", "-std=c11", "-O1", "-Wall", "-Wextra", "-Werror",
           "-DSTFS_SP_TEST_HOOKS", "-I", str(pkg_root), "-I", str(api),
           str(src), str(plat), "-o", str(exe)]
    print("=== [7/7] 写落介质判据（同一写块：单笔 / 批量 / 开关回退） ===")
    proc = subprocess.run(cmd, capture_output=True, text=True, timeout=180)
    if proc.returncode != 0:
        print("  FAIL  夹具编译失败：" + (proc.stderr or proc.stdout)[-400:])
        return 1
    image = build_dir / "write_durability.img"
    bad = 0
    for mode in ("on", "off"):
        env = os.environ.copy()
        env.pop("STFS_SP_DURABILITY", None)
        env["STFS_SP_DURABILITY"] = "1" if mode == "on" else "0"
        run = subprocess.run([str(exe), "assert", str(image)], capture_output=True,
                             text=True, timeout=120, env=env)
        line = (run.stdout or "").strip().splitlines()[-1] if run.stdout else ""
        if run.returncode == 0 and line.startswith("ASSERT") and "fails=0" in line:
            print("  OK    " + line)
        else:
            bad += 1
            print("  FAIL  mode=%s rc=%d %s" % (mode, run.returncode, line))
            if run.stdout:
                print("        " + run.stdout.strip().replace("\n", " | "))
            if run.stderr:
                print("        " + run.stderr.strip()[:400])
    return 0 if bad == 0 else 1


if __name__ == "__main__":
    sys.exit(_main())
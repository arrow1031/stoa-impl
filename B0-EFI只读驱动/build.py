#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
build.py — 动作 B0（EFI 只读驱动）构建 / 测试 / 静态检查
============================================================================
本文件只是**适配器**：六阶段构建与静态检查的实现在共享库
`verify/stfs_pkg.py`（实现仓基础设施，所有实现包复用）。
B0 独有的**收口批**判据（`AC-B0.12` 的结论行由测试打印；`AC-B0.13` 的代码量预算）
放在本文件末尾，见「本包独有的收口判据」。

用法：
    python build.py                 # 构建 + 跑全部测试与静态检查 + 收口判据
    python build.py --clean         # 先清 build/ 再构建
    python build.py --skip-tests    # 只编译与静态检查

依赖：Python ≥ 3.8；zig（ZIG / PATH / <仓库根>/.tools/ziglang/）；
      stfs.h（fs-api-design 子模块）。

声明要点（第二批更新）
--------------------
includes  —— `20-兼容层与安全路径`（冻结头：`safepath.h` / `stfs_disk_layout.h` /
             `safepath_uefi_types.h`，由本包 `stfs_efi.h` 一次拉入）、
             `70-文件块与分配`（**只给测试**用：`AC-B0.12` 要跑真 `defrag`）、
             `verify/fixtures`（**卷参数唯一来源**，只读引用）。
link_only —— 包 20 的 L4 与 UEFI 平台包装（本包只调用）；
             `70-文件块与分配/defrag.c`（**只被 `test/` 引用**，见下）。
sources   —— 只列本包自有实现源。**驱动实现源不引用任何 30/40/50/60/70 符号**
             （`test/static_checks.py` 的 AC-B0.4 段机器强制）。
             因此 `70` 只出现在 **测试** 的链接闭包里：`AC-B0.12` 的判据是
             "整理后内核文件 LBA 不变"，而整理的**唯一实现点在 70**，本包不得自建第二份
             （10-公共约定 §14.4 / F 段）。
tests     —— `test_main.c`（宿主单测）与 `test_ac12.c`（`AC-B0.12`）；
             `uefi_app.c` / `uefi_link_stubs.c` **刻意不进本清单**（前者只有 UEFI 入口、
             后者只供 UEFI 链接），由 `test/qemu_ovmf.py` 显式编译。

AC 区间声明
-----------
`ac_last = 11`：**区间** `[1, 11]` 逐条 `[x]`（防"挑着标"）。
> 收口批（第三批）把区间从 `[1, 7]` **往前推到** `[1, 11]` —— 这正是本包一贯的纪律：
> **"下一批落地时把 `ac_last` 往前推，不是把没做的标 `[x]`"**（见 FREEZE.md §0）。
> `AC-B0.8`~`B0.11` 的**依赖被高估**（缺口①②③的裁定见 FREEZE.md §9）：只推进 /
> 必填作废位 / 世代只涨一次 / 数据盘不参与，**判据全在 B0 自己手里**；
> 真正需要对手方的是**消费侧接线**，那部分如实登记为"未具备"，不混进这四条判据。
>
> `AC-B0.12`（第二批落地）与 `AC-B0.13`（收口批裁定 1）编号在区间之外，**单列** ——
> 它们的证据同样被机器核验（矩阵扫描覆盖**所有** `[x]` 行，与区间无关）。
"""

import argparse
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "verify"))
import stfs_pkg as pkg  # noqa: E402

PKG_ROOT = Path(__file__).resolve().parent

_SAFEPATH_DIR = "20-兼容层与安全路径"
_BLOCK_DIR = "70-文件块与分配"
_FIXTURES_DIR = "verify/fixtures"

#: `AC-B0.13` 的**代码量预算**（**统筹裁定 1 · 2026-09-26**：双度量 + 上限，都打印、都判）。
#: 口径与依据（详见 FREEZE.md §8.2）：
#:   · **主判据** = `SPEC.sources`（自有实现源 .c）的非空非注释行 `L_impl` ≤ `CODE_BUDGET`。
#:     依据：开发包 §7「代码量基线」的 1300 行**就是包 20**（总账读取/引导表解析/扇区读写/
#:     内核读取/错误处理/平台包装——六项**全是实现逻辑**，不含"按 UEFI 规范抄的声明面"）；
#:     规格原文："本包的实际新增代码量应**远小于** 1300 行——如果明显超出，说明职责没划清"。
#:     "显著小于" 取 **至少砍掉 1/3** ⇒ `<= 866`（= 1300 × 2/3）。
#:   · **防作弊上限** = `L_total`（实现源 + 本包自有头）≤ `TOTAL_CAP`。
#:     依据：主判据只数 .c，若不封顶就能"把函数体挪进头里"让 `L_impl` 变小、而固件真正
#:     编进去的代码一行没少（`test/static_checks.py` 的"头内无实现"是**定性**面，
#:     这里补**定量**上限）。
#:   · **首批登记口径**（实现源 + 自有头 < 1300）**继续保留并判定**（沿用首批判据，未改）。
CODE_BUDGET = 866
TOTAL_CAP = 1200
BASELINE = 1300

SPEC = pkg.PackageSpec(
    name="B0-EFI只读驱动",
    sources=[
        "stfs_efi.c",         # EFI_SIMPLE_FILE_SYSTEM_PROTOCOL 只读实现
        "stfs_efi_driver.c",  # 驱动入口 + EFI_DRIVER_BINDING_PROTOCOL + 协议安装
        "stfs_efi_boot.c",    # 引导阶段状态机（阶段一）+ 阶段二三交接接口占位
    ],
    headers=[
        "stfs_efi.h",            # 对外：UEFI 协议面 + 厂商协议类型 + GUID 宏
        "stfs_efi_internal.h",   # 包内：驱动内部 helper（2026-11-13 表面收窄，不进固件协议面）
    ],
    tests=[
        "test/test_main.c",   # 宿主单测：路径/深度/不截断/角色/阶段一/降级字段
        "test/test_ac12.c",   # AC-B0.12：内核文件 LBA 稳定性（用具 = 70 的真 defrag）
    ],
    # 三个实现源都保持 freestanding 可编译（零 libc 依赖）⇒ 阶段 4 真编译 UEFI 目标
    uefi_sources=[
        "stfs_efi.c",
        "stfs_efi_driver.c",
        "stfs_efi_boot.c",
    ],
    # B6（一块对一库、多系统同库）：opt-in 静态库产物 —— 同一份源码出 Windows/Linux/UEFI 三库。
    # 落点与命名见 `verify/stfs_pkg.py` 文件头；本项**只影响构建产物**，功能源码零改动
    # （AC-B0.13 的代码量口径只看 sources/headers，不受本项影响）。
    lib_targets=["windows-x86_64", "linux-x86_64", "uefi-x86_64"],
    includes=[_SAFEPATH_DIR, _BLOCK_DIR, _FIXTURES_DIR],
    link_only=[
        # 包 20 的 L4 与 UEFI 平台包装：本包**只调用**（唯一实现点在 20）
        f"{_SAFEPATH_DIR}/safepath.c",
        f"{_SAFEPATH_DIR}/safepath_crc32c.c",
        f"{_SAFEPATH_DIR}/safepath_platform_uefi.c",
        # ★task-200：卷头 v3（认卷闸门；判定唯一实现在 20）
        f"{_SAFEPATH_DIR}/stfs_volhead.c",
        # 包 70 的块级整理：**只被 `test/test_ac12.c` 引用**（整理的唯一实现点在 70）。
        # 驱动实现源一个 70 符号都不碰 —— 由 test/static_checks.py 机器强制。
        f"{_BLOCK_DIR}/defrag.c",
    ],
    ac_prefix="AC-B0",
    ac_first=1,
    # ⚠️ 收口批把区间从 [1,7] 推到 [1,11]：AC-B0.8~.11 已具备（见 FREEZE.md §9）。
    # AC-B0.12 / AC-B0.13 单列（见文件头）。
    ac_last=11,
    # 本包不定义磁盘格式（格式常量与结构尺寸的唯一来源是包 20 的 stfs_disk_layout.h）
    stale_tokens=(),
    meta_doc="B0-EFI只读驱动/开发包.md",
    extra_notes=[
        "AC-B0.8~B0.11 **已落地**（收口批 · 第三批）：阶段交接的三条判据 + 数据盘不参与，"
        "唯一实现点在 stfs_efi_boot.c 的 stfs_b0_boot_handover()（缺口①②③的裁定见 FREEZE.md §9）。"
        "证据：宿主单测 + 静态判据 + **真固件**（qemu_ovmf.py 经发布的厂商协议在 OVMF 里实例化交接）。",
        "**仍未具备（如实登记，不混进上面四条）**：交接的**消费侧接线** —— 80 侧按发布的卷级世代"
        "作废热缓存、A0 侧按 out->authority 决定谁改写元数据、90+50 在保护性关机时把长期稳定区"
        "写进引导表/父日志。本包只**发布**世代与权威方。",
        "AC-B0.12 已落地（第二批）：test/test_ac12.c 用 70 的真 defrag 在可引导卷上"
        "整理内核文件的每个块，逐项比对 LBA 集合，并以"
        "「关掉闸门 ⇒ 就会迁移」作有牙负对照；结论行由测试打印。",
        "AC-B0.13（代码量）**已达标 [x]**（统筹裁定 1，双度量 + 上限）：主判据 L_impl ≤ 866"
        "（= 1300 × 2/3）、防作弊上限 L_total ≤ 1200、首批口径（含头 < 1300）继续判定；"
        "实测数字由本文件末尾的预算检查打印，依据与度量方式见 FREEZE.md §8.2。",
        "meta 仓 `B0-EFI只读驱动/开发包.md` 的「实现状态」小节已含 AC-B0.1~.7（第一批）、"
        ".12/.13（第二批）与 .8~.11（收口批）；由统筹代改（本包对 meta 只读）。",
        "固件级验收器具：`python B0-EFI只读驱动/test/qemu_ovmf.py`（QEMU+OVMF，"
        "**四轮**：健康卷含阶段交接 / 篡改总账 / 篡改载荷 / 数据盘，"
        "标记式 + 三条有牙负对照），不进 run_all（CI 无 QEMU）。",
    ],
)


def _code_lines(path: Path) -> int:
    """非空、非注释行（口径与首批一致 ⇒ 两批数字可比）。"""
    n = 0
    in_block = False
    for raw in path.read_text(encoding="utf-8", errors="replace").splitlines():
        line = raw.strip()
        if in_block:
            if "*/" in line:
                in_block = False
            continue
        if line.startswith("/*"):
            if "*/" not in line:
                in_block = True
            continue
        if not line or line.startswith("//") or line.startswith("*"):
            continue
        n += 1
    return n


def check_code_budget() -> int:
    """`AC-B0.13`：打印逐文件实测数字，并判**三条**（统筹裁定 1：双度量 + 首批口径）。

    · **① 首批登记口径** = 实现源 + 自有头 < 1300（沿用首批判据，**未改**）。
    · **② 主判据** = `L_impl`（自有实现源 .c）≤ 866（= 1300 × 2/3）。
    · **③ 防作弊上限** = `L_total`（实现源 + 自有头）≤ 1200 —— 防"把函数体挪进头里"
      让 `L_impl` 变小、而固件真正编进去的代码一行没少（`static_checks.py` 的
      "头内无实现"是定性面，这里补定量上限）。
    · 三条全过 ⇒ `AC-B0.13 [x]`（裁定 1）；依据与度量方式见 `FREEZE.md` §8.2。
    """
    print("\n=== AC-B0.13 代码量预算（非空非注释行；统筹裁定 1：双度量 + 上限）===")
    impl = 0
    for name in SPEC.sources:
        n = _code_lines(PKG_ROOT / name)
        impl += n
        print(f"        [实现源] {name}: {n} 行")
    hdr = 0
    for name in SPEC.headers:
        n = _code_lines(PKG_ROOT / name)
        hdr += n
        print(f"        [头文件] {name}: {n} 行")
    test_total = sum(_code_lines(PKG_ROOT / t) for t in SPEC.tests)
    total = impl + hdr
    print(f"        —— ② 主判据 L_impl（自有实现源）         = {impl} 行；预算 {CODE_BUDGET} 行"
          f"（= 1300 × 2/3）")
    print(f"        —— ③ 防作弊上限 L_total（实现源 + 自有头）= {total} 行；上限 {TOTAL_CAP} 行"
          f"（裁定 1；防「把函数体挪进头里」）")
    print(f"        —— ① 首批登记口径 L_total               = {total} 行"
          f"（{100.0 * total / BASELINE:.1f}% × {BASELINE}）；L_header = {hdr} 行")
    print(f"        —— 参考 L_test（验收器具，**不计入**交付面）= {test_total} 行")
    rc = 0
    if total >= BASELINE:
        print(f"  FAIL  ①首批登记口径：L_total {total} ≥ {BASELINE}（首批判据未改）")
        rc = 1
    else:
        print(f"  OK    ①首批登记口径（实现源 + 自有头）L_total = {total} < {BASELINE}"
              f"（沿用首批判据，未改）")
    if impl > CODE_BUDGET:
        print(f"  FAIL  ②主判据：L_impl {impl} > {CODE_BUDGET}"
              f"（需再收敛 {impl - CODE_BUDGET} 行）")
        rc = 1
    else:
        print(f"  OK    ②主判据 L_impl = {impl} ≤ {CODE_BUDGET} 行"
              f"（比 {BASELINE} 的基线少 {BASELINE - impl} 行 = "
              f"{(BASELINE - impl) * 100 // BASELINE}%）")
    if total > TOTAL_CAP:
        print(f"  FAIL  ③防作弊上限：L_total {total} > {TOTAL_CAP}（超 {total - TOTAL_CAP} 行）")
        rc = 1
    else:
        print(f"  OK    ③防作弊上限 L_total = {total} ≤ {TOTAL_CAP} 行"
              f"（余量 {TOTAL_CAP - total} 行）")
    if rc != 0:
        print("  FAIL  AC-B0.13 未达标（见上）")
        return 1
    print("  OK    AC-B0.13 [x] 达标（统筹裁定 1：①首批口径 + ②主判据 + ③防作弊上限 三条全过；"
          "依据与度量方式见 FREEZE.md §8.2）")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description=f"构建与验收：{SPEC.name}")
    ap.add_argument("--clean", action="store_true", help="先清 build/ 再构建")
    ap.add_argument("--skip-tests", action="store_true", help="只编译与静态检查")
    pkg.add_opt_argument(ap)
    a = ap.parse_args()
    rc = pkg.build(SPEC, PKG_ROOT, a.clean, a.skip_tests, a.opt)
    rc_budget = check_code_budget()
    return 0 if (rc == 0 and rc_budget == 0) else 1


if __name__ == "__main__":
    sys.exit(main())
#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""build.py — 动作 E0（API 装配层）构建 / 测试适配器。

归口裁定见 meta 仓 `StFS开发包/交接报告/API缺口审计与裁定.md` §5.3/§5.6：
**API 装配层不属于 `A0`**（A0 的两条硬纪律：文件作用域可变对象 0 个 + `AC-A0.1` 进程边界），
故新建本包。**E0 的纪律**：① 只接线不重写规则；② **零可变全局状态**（唯一全局是 `const` 表）；
③ 每个成员一条正面用例 + 一条有牙负对照；④ 缺口棘轮只减不增。

⏳ **本批（E1 切片 1）只落"装配点"**：`stfs_query_interface` / `stfs_library_info` 两个入口
＋ `const` 表（`info` 已装配，其余成员为 `NULL`＝未装配）。**未装配的成员在
`verify/api-coverage.md` 里逐条登记为「未装配」并由 `test/test_assembly.c` 显式断言**，
不许悄悄变成"可用"。`link_only=[]`/`includes=[]`（本切片不调核心，故不新增跨包边）。
"""

import argparse
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "verify"))
import stfs_pkg as pkg  # noqa: E402

PKG_ROOT = Path(__file__).resolve().parent

# 跨包消费的目标包目录（§14.1/§14.2）：`includes` 让本包 include 所有者的**公开头**。
_SAFEPATH_DIR = "20-兼容层与安全路径"
_META_DIR = "40-元数据引擎"
_STORAGE_DIR = "30-存储抽象层"
_JOURNAL_DIR = "50-日志体系与恢复"
_BLK_DIR = "70-文件块与分配"
_TRANSLATE_DIR = "80-翻译层与热缓存"
_D0_DIR = "D0-卷与分区管理"
# 2026-11-13：B10 的**回读端**用例必须跑在真卷镜像上（写链 → 断开重开 → 按槽回读），
# 故引入共享夹具（`verify/fixtures/`，与包 50 同一份口径：include 目录 + link_only 源）。
_FIXTURES_DIR = "verify/fixtures"


def _d0_sources():
    """照抄包 D0 的 `SPEC.sources`（`volume_format` 的实现归属 D0）。"""
    import importlib.util
    p = Path(__file__).resolve().parent.parent / _D0_DIR / "build.py"
    s = importlib.util.spec_from_file_location("stfs_pkgd0_build", p)
    m = importlib.util.module_from_spec(s)
    s.loader.exec_module(m)
    return [f"{_D0_DIR}/{n}" for n in m.SPEC.sources]



def _blk_sources():
    """照抄包 70 的 `SPEC.sources`（纪律同 E1-2b：照抄已验证完整的清单）。"""
    import importlib.util
    p = Path(__file__).resolve().parent.parent / _BLK_DIR / "build.py"
    s = importlib.util.spec_from_file_location("stfs_pkg70_build", p)
    m = importlib.util.module_from_spec(s)
    s.loader.exec_module(m)
    return [f"{_BLK_DIR}/{n}" for n in m.SPEC.sources]



def _journal_sources():
    """照抄包 50 的 `SPEC.sources`（纪律同 E1-2b：照抄已验证完整的清单，避免自拟漏符号）。"""
    import importlib.util
    p = Path(__file__).resolve().parent.parent / _JOURNAL_DIR / "build.py"
    s = importlib.util.spec_from_file_location("stfs_pkg50_build", p)
    m = importlib.util.module_from_spec(s)
    s.loader.exec_module(m)
    return [f"{_JOURNAL_DIR}/{n}" for n in m.SPEC.sources]


SPEC = pkg.PackageSpec(
    name="05-API装配层",
    # E5 切片 1（审计 C-44）：`assembly_host.c` = **生产取表者 + 使用者**。
    # 它不是第二份实现：表仍只有一张（`assembly.c` 的 `const g_api`），
    # 本文件只调 `stfs_query_interface` 取表、再按信封派发到表成员。
    # B10：`footprint_sink.c` = 脚印的**落地面桥**（70 的 sink 契约 → 50 的载荷链接）。
    # 它必须在本层：70 不 include 50 的头、50 不解释 tag 语义（journal.h §3c），
    # 而"把一批数据翻译成另一批数据的记录"只能由同时认识两边的层承担。
    sources=["assembly.c", "assembly_host.c", "footprint_sink.c"],
    headers=["stfs_api_assembly.h"],
    # v1.19.0：`test_kernel_types.c` 原来**只是文件存在**，没进任何构建的 tests 列表 ——
    # 于是它那些"抄写头过期就红"的静态断言**一次都没被执行过**，文档却一直拿它当防漂移判据。
    # 这是"判据存在但没人跑"的典型（比没有判据更坏：它让人以为有）。已接入。
    tests=["test/test_assembly.c", "test/test_host.c", "test/test_footprint.c",
           "test/test_kernel_types.c",
           # 2026-11-13（E3 第一步）：整理执行面的**阻塞项诊断**用例（只判不搬）。
           "test/test_defrag_stall.c",
           # 2026-11-13：渗透桥的**端到端**判据（真挂载卷；夹具 verify/fixtures/stfs_mountable.c）。
           "test/test_penetrate.c",
           # 2026-11-13（A4/A5）：读回链跑在装好的桥上 —— 断线丢掉内存状态 → 重挂 → 逐字段回读
           # + 恢复清单给**簇区间**（「哪些簇的归还还没落地」）。
           "test/test_recover_chain.c"],
    # 纯逻辑、无宿主头 ⇒ 可 freestanding（`assembly_host.c` 同款：零系统头、零分配）
    uefi_sources=["assembly.c", "assembly_host.c", "footprint_sink.c"],
    # B6（一块对一库、多系统同库）：opt-in 静态库产物 —— 同一份源码出 Windows/Linux/UEFI 三库。
    # 落点与命名见 `verify/stfs_pkg.py` 文件头；本项**只影响构建产物**，功能源码零改动。
    lib_targets=["windows-x86_64", "linux-x86_64", "uefi-x86_64"],
    # 跨包消费（§14.1/§14.2）：`link_only` 只让那些源**参与测试链接**
    # （不进本包 `sources`，故不算第二份实现）。
    # E1-2a：`safepath`（归属包 20）—— `20/safepath.c` 只 include `safepath.h`
    #        + `stfs_disk_layout.h` + `<stddef.h>` ⇒ 闭包自洽。
    # E1-2b：包 40 的 6 条面 —— **闭包口径逐条照抄 40 自己的 SPEC**
    #        （`40-元数据引擎/build.py`）：本包 `includes` 需补 40/30；
    #        `link_only` = 40 的 6 源 + 30 的 4 源 + 20 的 2 源。
    #        为什么照抄而不是自拟：40 的测试能链起来，说明这份清单**已被验证完整**；
    #        自拟会漏符号、反复试错。
    # 2026-11-12：aux 区接 80 的 per-volume 实例（subject_invalidate）⇒ 需要 80 的公开头。
    includes=[_SAFEPATH_DIR, _META_DIR, _STORAGE_DIR, _JOURNAL_DIR, _BLK_DIR, _D0_DIR,
              _TRANSLATE_DIR, _FIXTURES_DIR],
    link_only=[
        # 共享工程设施（无所有者包）：镜像夹具 + **可挂载卷**夹具（回读/渗透端到端用例要真卷）。
        f"{_FIXTURES_DIR}/stfs_fixture.c",
        f"{_FIXTURES_DIR}/stfs_mountable.c",
        # 2026-11-12：aux 区（80 的 per-volume 实例）⇒ 本包必须链 80 的实现源。
        # 这是一条**新的跨包边**（05 -> 80），必须登记在 api-coverage 的 ③。
        f"{_TRANSLATE_DIR}/bind.c",
        f"{_TRANSLATE_DIR}/invalidate.c",
        f"{_TRANSLATE_DIR}/cache.c",
        f"{_TRANSLATE_DIR}/hotpath.c",
        f"{_TRANSLATE_DIR}/ring.c",
        f"{_META_DIR}/ledger.c",
        f"{_META_DIR}/txn.c",
        f"{_META_DIR}/cow.c",
        f"{_META_DIR}/snapshot.c",
        f"{_META_DIR}/subvol.c",
        f"{_META_DIR}/subject.c",
        f"{_META_DIR}/handles.c",
        f"{_META_DIR}/names.c",
        f"{_META_DIR}/attrs.c",
        f"{_META_DIR}/dirhead.c",
        f"{_META_DIR}/dir.c",
        f"{_META_DIR}/file.c",
        f"{_META_DIR}/event.c",
        f"{_STORAGE_DIR}/storage.c",
        f"{_STORAGE_DIR}/storage_crc.c",
        f"{_STORAGE_DIR}/storage_badsector.c",
        f"{_STORAGE_DIR}/storage_smart.c",
        f"{_SAFEPATH_DIR}/safepath.c",
        f"{_SAFEPATH_DIR}/safepath_crc32c.c",
        # E4：`checkpoint`（归属包 50）—— 口径**照抄** 50 的 SPEC.sources。
        *_journal_sources(),
        # E4：`reclaim`/`compact`/`defrag`（归属包 70）—— 口径照抄 70 的 SPEC.sources。
        *_blk_sources(),
        # E4：`volume_format`（归属包 D0）—— 口径照抄 D0 的 SPEC.sources。
        *_d0_sources(),
    ],
    ac_prefix="AC-05",
    # 本包**尚无 AC 编号**（AC 由 meta 侧开发包定义，未写）；区间取空 [1,0] ⇒ 矩阵核验无要求。
    # 这**不是**"藏检查"：E0 的完成度由铁则 §17 的登记表 + 棘轮基线管，见 api-coverage.md。
    ac_first=1,
    ac_last=0,
    extra_notes=[
        "05-API装配层：把「核心实现面」接成`stfs.h`的对外 ABI（`stfs_api_v1_t`）。",
        "✅ E1 切片 1：`stfs_query_interface`（ABI 校验 + 返回 `const` 表）与 "
        "`stfs_library_info`（填 `struct_size/abi/impl_caps/api_version/vendor/build`）。",
        "✅ E1-2a：接 `safepath` → 包 20 的 `stfs_sp_get_safepath_v1`（**签名逐字一致 ⇒ 直接别名**）。",
        "⏳ E1-2b：接 40 的 volume/file/txn/snapshot/subvol/subject 组（链接闭包较重，单独一批）。",
        "⏳ **未装配成员一律为 `NULL`** 且逐条登记为「未装配」：`verify/api-coverage.md` 里 "
        "本包成员的状态列随切片转 `已具备`（棘轮只减不增）。",
    ],
)


def main() -> int:
    ap = argparse.ArgumentParser(description=f"构建与验收：{SPEC.name}")
    ap.add_argument("--clean", action="store_true")
    ap.add_argument("--skip-tests", action="store_true")
    pkg.add_opt_argument(ap)
    a = ap.parse_args()
    rc = pkg.build(SPEC, PKG_ROOT, a.clean, a.skip_tests, a.opt)
    # EA-DEFRAG-BOUNDARY（2026-11-13 裁定）：整理执行面**只判不执行**的边界判据，
    # 唯一执行点在这里。它判的是源码事实（函数体里不许出现 `_footprinted`/`_cooled`），
    # 因为本层没有可挂载的卷 ⇒ 行为级用例造不出"碎片率高"那条分支（诚实边界，写在用例里）。
    _sc = subprocess.run([sys.executable, str(PKG_ROOT / "test" / "static_checks.py")])
    if _sc.returncode != 0:
        print("  FAIL  EA-DEFRAG-BOUNDARY 边界判据未过（test/static_checks.py 退出码 %d）"
              % _sc.returncode)
        rc = 1
    return rc


if __name__ == "__main__":
    sys.exit(main())
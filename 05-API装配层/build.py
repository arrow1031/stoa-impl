#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""build.py — 动作 E0（API 装配层）构建 / 测试适配器。

归口裁定见 meta 仓 `StFS开发包/交接报告/API缺口审计与裁定.md` §5.3/§5.6：
**API 装配层不属于 `A0`**（A0 的两条硬纪律：文件作用域可变对象 0 个 + `AC-A0.1` 进程边界），
故新建本包。**E0 的纪律**：① 只接线不重写规则；② **零可变全局状态**（唯一全局是 `const` 表）；
③ 每个成员一条正面用例 + 一条有牙负对照；④ 缺口棘轮只减不增。

⏳ **E1 切片 1 只落"装配点"**：`stfs_query_interface` / `stfs_library_info` 两个入口
＋ `const` 表（当时只有 `info` 已装配，其余成员为 `NULL`＝未装配）。**未实现的成员**逐条登记
在 `verify/api-coverage.md`，并由 `test/test_assembly.c` 显式取证（不许悄悄变成"可用"）。

2026-12-09（issue #15）起**表内不再留 `NULL`**：未实现成员一律是**如实返回
`STFS_ERR_NOT_SUPPORTED` 的桩**（`NULL` 表位 = 持表调用方 0xC0000005；实测 `quota_get`
进程当场没了）。"表里非 NULL" ≠ "已实现"：状态列与取证仍以 `api-coverage.md` 为准。

2026-12-09（工单 #16 / O1）起还有**第二张 `const` 表**：74 个 `STFS_OP_*` 的 `opcode → 内部函数`
派发表（`assembly.c` 末尾的 O1 段，判据 `test/test_opcode.c`）。它与 O0 归属表
（`docs/OPCODE-OWNERSHIP-2026-12-09.md` 表 C）的逐行对账由 `test/opcode_reconcile.py` 承担，
唯一执行点是本文件的 `main()`——与 `test/static_checks.py` 同口径：判据放 `test/`，不进 `verify/` 的公共门禁。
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


def _meta_sources():
    """照抄包 40 的 `SPEC.sources`（**唯一清单来源**；纪律同 `_blk_sources` / `_journal_sources`）。

    2026-12-16（件187 第二笔的连带）：本文件原来**手抄** 40 的源清单，E0 批次给 40 加了
    `refcount.c` / `refcount_store.c` 却没同步 ⇒ 任何继承本包闭包的包（A0 就是）链接期报
    44 个 `undefined symbol: stfs_meta_refcount_*`。手抄清单是**第四处**同型的洞
    （05 / 50 / D0 / A0，前三次分别栽在 lock.c / quota.c / usn.c 上），一律改成从这里推导：
    40 加一条源 ⇒ 本包自动跟上，不可能再漏。
    """
    import importlib.util

    p = Path(__file__).resolve().parent.parent / _META_DIR / "build.py"
    s = importlib.util.spec_from_file_location("stfs_pkg40_build", p)
    m = importlib.util.module_from_spec(s)
    s.loader.exec_module(m)
    return [f"{_META_DIR}/{n}" for n in m.SPEC.sources]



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
           "test/test_recover_chain.c",
           # 2026-12-14（脚印重新分配危害）：恢复侧**归属校验** —— 真挂载卷上按 40 的
           # alloc-walk owner 判"归我 / 归别人 / 不知道"，清单只发可安全重放的段。
           "test/test_fp_owner.c",
           # O1（工单 #16，2026-12-09）：74 个 opcode 逐个可调 + 桩不判参 + 空位自检的五条负对照。
           # 它是**新判据**而不是新实现：表与桩在 `assembly.c` 的 O1 段，本文件只调用。
           "test/test_opcode.c",
           # task-63 / D4（2026-12-15）：window_* 经公开面（stfs_query_interface + kernel
           # journal_open_ex）调用 + 与 50 直接实现同脚本对拍 + v1.29.0 加性闸门。
           "test/test_window_public.c",
           # task-51 / I5（2026-12-15）：驱动同一条公开表路 `api->snapshot_clone`
           # （05 的 ea_snapshot_clone → 40）——FULL 成功、COW 如实拒 -4。
           "test/test_snapshot_clone_public.c",
           # task-131（2026-12-16）：回收站宽限秒数经 meta_mem 接进 40 的接线判据
           # （2 秒生效 / 0 与旧尺寸照旧走默认 30 天）。
           "test/test_recycle_grace.c",
           # task-208（2026-12-16）：引用计数表缓冲通道（meta_mem 尾追加 → 05 → 40 attach）。
           "test/test_refcount_channel.c",
           # task-232（2026-12-20）：已用簇位图快照写开关通道（驱动 Parameters → 05 → 40 的位）。
           "test/test_used_bitmap_channel.c",
           # v1.33.0（属性并集 v2 ②）：创建模板（umask/uid/gid/special）+ 请求位 + dir_create_ex 公开表判据。
           "test/test_create_profile.c",
           # SELFHEAL 1b（2026-12-16）：内核子表 ⑳ format_resume（半格式化补全）的判据。
           "test/test_selfheal_1b.c",
           # SELFHEAL 2（2026-12-16）：40 脏位自写（stfs_meta_ledger_attr_mark，路 B）的判据。
           "test/test_selfheal_2.c",
            # SELFHEAL 2b（task-212）：② 态无账只读通道（身份明、内容坏；公开位→05 映射→40）的判据。
            "test/test_selfheal_damaged.c"],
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
        # 40 的**整份源清单**：`*_meta_sources()` 从 40 自己的 `SPEC.sources` 推导（不是手抄）。
        # 2026-12-16（件187 第二笔的连带）：这段原来是手抄的 16 行，历史上已经漏登记三次
        # （lock.c 2026-12-14 / quota.c 12-15 / usn.c 12-15），第四次是 E0 的
        # `refcount.c` + `refcount_store.c` —— 这次不再补第 17、18 行，改成推导。
        *_meta_sources(),
        f"{_STORAGE_DIR}/storage.c",
        f"{_STORAGE_DIR}/storage_crc.c",
        f"{_STORAGE_DIR}/storage_badsector.c",
        f"{_STORAGE_DIR}/stfs_geo.c",
        f"{_STORAGE_DIR}/storage_smart.c",
        f"{_SAFEPATH_DIR}/safepath.c",
        f"{_SAFEPATH_DIR}/safepath_crc32c.c",
        # ★task-207 连带（基点 024db5f 的六包门禁红点）：40 的 ledger.c / D0 的 d0_format.c 调
        #   stfs_volhead_*，而 05/50 的 link_only 手抄 20 的源时漏了 task-200 新增的
        #   stfs_volhead.c ⇒ 链接期 undefined symbol。补上这一条（不改产品源码）。
        f"{_SAFEPATH_DIR}/stfs_volhead.c",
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
        "⏳ **未实现成员 = 如实 `STFS_ERR_NOT_SUPPORTED` 的桩**（issue #15 起**表内无 `NULL`**），",
        "逐条登记在 `verify/api-coverage.md`：本包成员的状态列随切片转 `已具备`（棘轮只减不增），",
        "**「表里非 NULL」 不算转绿**。",
        "✅ O1（工单 #16）：`stfs.h` 的 74 个操作码各有**一行** `opcode → 内部函数` 登记",
        "（57 指向真实函数 / 16 如实 `-4` 桩 / 1 第 0 号哨兵 `-20`）；空位自检 + 与 O0 表逐行对账"
        " + task-61 的**推进分组**（57 = 15 O2 + 34 O3-direct + 8 O3-envelope；只读字段，派发体不读）。",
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
    # O1（工单 #16）：**与 O0 归属表逐行对账**。唯一执行点在这里，理由同 static_checks.py：
    # 判据放 `test/` 而不进 `verify/`，是因为它判的是**本包的**表与**本包**的文档；写进
    # `verify/` 的公共门禁就要在别人改 05 时也承担它。
    _rc2 = subprocess.run([sys.executable, str(PKG_ROOT / "test" / "opcode_reconcile.py")])
    if _rc2.returncode != 0:
        print("  FAIL  O1-OPCODE-RECONCILE 与 O0 表对账未过（test/opcode_reconcile.py 退出码 %d）"
              % _rc2.returncode)
        rc = 1
    # task-61：54+3 个 WIRED 行的**推进分组**机械复核（规则从代码导出，不是手挑 54 次）。
    # 为什么也放 build.py：它与 reconcile 判的是同一张表的两个面（归属/落点 vs 推进分组），
    # 分居两处就会一方漂了另一方还绿。
    _rc3 = subprocess.run([sys.executable, str(PKG_ROOT / "test" / "opcode_groups.py")])
    if _rc3.returncode != 0:
        print("  FAIL  O1-OPCODE-GROUPS 推进分组机械复核未过（test/opcode_groups.py 退出码 %d）"
              % _rc3.returncode)
        rc = 1
    return rc


if __name__ == "__main__":
    sys.exit(main())

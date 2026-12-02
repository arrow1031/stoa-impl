#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
rule_registry.py — 规则重写登记表（F 段）
============================================================================
A/E 段管**文件**重复（源、头文件），本表管**规则**重复：同一个推导公式在两个包里
各写一遍。它比文件重复更阴——**编译器、链接器、扫描都抓不到**，两侧漂移后谁都不报错：
消费者会拿着自己算出的地址去读写**另一个扇区**，而全链路无一处报错。

策略（与"债务登记"一致）：
  · **新出现**的重写（非所有者包，超出登记处数）→ **FAIL**；
  · 已登记的债务 → 每轮打印出来，让债务可见，不拦 CI；
  · 债务还清后登记数变多出来（实际 < 登记）→ 打印提醒"请删登记行"，不拦 CI
    （"因为还清了债而 CI 变红"是荒谬的）；
  · **测试侧故意独立复算**→ 永久允许（这正是测试该做的事：抓住实现与常量的漂移）。

登记按**文件 + 处数**，不按行号——行号会随邻居改动漂移，处数才是稳定的债务度量。

规则出处：`StFS开发包/10-公共约定.md` §14.4、设计稿 §2.3。
"""

import re

# ------------------------------------------------------------------ 登记表

RULES = [
    {
        "id": "LAYOUT-SECONDARY-LBA",
        "rule": "副总账区起始 LBA = 容量中点向下对齐 STFS_LAYOUT_SECONDARY_ALIGN_SECTORS 扇区",
        "owner": "20-兼容层与安全路径",
        "planned": "stfs_disk_layout.h 的 stfs_layout_secondary_ledger_lba() / "
                   "stfs_layout_secondary_ledger_usable()（纯头文件，不动 ABI）",
        "spec": "10-公共约定 §14.4 / §14.5；协同文件 §4.3",
        # 所有者必须真的提供唯一实现点（否则"没人重写"可能只是"谁都没实现"）
        "owner_headers": ["stfs_disk_layout.h"],
        "owner_symbols": ["stfs_layout_secondary_ledger_lba",
                          "stfs_layout_secondary_ledger_usable"],
        # 实现侧的公式形态：`... & ~((uint64_t)STFS_LAYOUT_SECONDARY_ALIGN_SECTORS - 1u)`
        # 与宏包装形态 `& ~(uint64_t)(STFS_LAYOUT_SECONDARY_ALIGN_SECTORS - 1u)` 都要抓到
        "impl_patterns": [
            r"&\s*~\s*\(*\s*\(?\s*uint64_t\s*\)?\s*\(*\s*STFS_LAYOUT_SECONDARY_ALIGN_SECTORS\s*-\s*1u?\s*\)",
        ],
        # 测试侧的形态：故意用字面量 1023（不引用常量，才能抓住常量漂移）
        "test_patterns": [r"&\s*~\s*1023u?\b"],
        # 非所有者包中已登记的处数（债务）：{包目录/文件: 处数}
        # 2026-09-26 §14.5 对齐批次后**归零**（20/30/40 三处重写全部改为调用所有者实现点）
        "registered": {},
    },
    # ------------------------------------------------------------------
    # 位宽口径（B3）：本表**不判**宽度（宽度的唯一机器实现点是 verify/width_audit.py），
    # 这里只把「地址域 = u64、唯一真源在设计头」这条规则**登记在册**——否则
    # width_audit.py 会变成一条**无主**的判据（零重写 ≠ 已单点化的同一条纪律：
    # 判据也得有一个能指认的 owner 与实现点）。宽度判据的登记与 check_deps 的
    # 「规则重写」扫描正交：impl_patterns 为空 ⇒ 不参与重写计数，不产生假红。
    # ------------------------------------------------------------------
    {
        "id": "WIDTH-ADDR-U64",
        "rule": "地址域（绝对簇号）= stfs_cluster_t（u64）；计数域（簇数/字节长度/下标）保持 "
                "uint32_t；宽度口径的唯一真源是 fs-api-design/stfs.h §2「基础类型」",
        "owner": "fs-api-design/stfs.h",
        "planned": "verify/width_audit.py（宽度判据的唯一机器实现点：R1 地址域 / "
                   "R2 同名两宽与收窄写 / R3 地址哨兵；--self-test 双向有牙）",
        "spec": "10-公共约定 §14.4；.tools/B3-位宽统一方案.md ②；"
                "设计裁定 §H.5（512 B 扇区、MBR/GPT 的 32 位 LBA 属硬件给定，不动）",
        # 本规则不判「公式重写」，故不声明 owner_headers/owner_symbols/impl_patterns：
        # 比宽度的是 width_audit.py 的类型解析，不是正则公式匹配（两者混用会让
        # 「登记在册」退化成第二套口径）。
        "owner_headers": [],
        "owner_symbols": [],
        "impl_patterns": [],
        "test_patterns": [],
        "registered": {},
    },
    {
        "id": "LAYOUT-BACKUP-BOOT-TABLE-LBA",
        "rule": "副引导文件表 LBA = 副总账 LBA + STFS_LAYOUT_LEDGER_SECTORS",
        "owner": "20-兼容层与安全路径",
        "planned": "stfs_layout_boot_table_backup_lba()（纯头文件）",
        "spec": "10-公共约定 §14.4 / §14.5；协同文件 §4.3",
        "owner_headers": ["stfs_disk_layout.h"],
        "owner_symbols": ["stfs_layout_boot_table_backup_lba"],
        # 抓"把副引导表地址用常量硬加出来"的写法（不是抓所有加法）
        "impl_patterns": [
            r"boot_table_backup_lba[^;\n]*\+[^;\n]*STFS_LAYOUT_LEDGER_SECTORS",
        ],
        "test_patterns": [],
        "registered": {},
    },
]


# ------------------------------------------------------------------ 扫描与判定

def scan(text: str, patterns):
    """返回 [(行号, 该行内容)]。一行只记一次（多个模式命中同一行不重复计）。"""
    hits = []
    for lineno, line in enumerate(text.splitlines(), 1):
        for pat in patterns:
            if re.search(pat, line):
                hits.append((lineno, line.strip()))
                break
    return hits


def evaluate(rule, impl_texts, test_texts, owner_header_texts=None):
    """纯函数（可自检）：返回 (violations, notices)。

    impl_texts / test_texts: {限定路径 `<包目录>/<文件>`: 文本}——只含各包声明的
    实现源与测试源（不含产物、不含别包文件）。
    owner_header_texts: {限定路径: 文本}——**全部包的头文件**文本（用于确认所有者
    真的提供了唯一实现点：光"没人重写"不等于"规则已单点化"）。
    """
    violations, notices = [], []
    owner = rule["owner"]

    # 0 所有者必须真的提供唯一实现点（否则"零重写"可能只是"谁都没实现"）
    if owner_header_texts is not None and rule.get("owner_symbols"):
        joined = "\n".join(text for path, text in owner_header_texts.items()
                           if path.split("/", 1)[0] == owner)
        for sym in rule["owner_symbols"]:
            if not re.search(rf"\b{re.escape(sym)}\s*\(", joined):
                violations.append(
                    f"规则 {rule['id']}：所有者的唯一实现点 `{sym}()` **不在** {owner} 的头文件里"
                    f"（`{'/'.join(rule.get('owner_headers', []))}`）——零重写不等于已单点化。"
                    f"见 {rule['spec']}；做法：{rule['planned']}")

    # 1 所有者自己的实现点：允许，但提示"目标是 1 处"
    own_hits = []
    for path, text in sorted(impl_texts.items()):
        if path.split("/", 1)[0] != owner:
            continue
        own_hits += [(path, ln, src) for ln, src in scan(text, rule["impl_patterns"])]
    if len(own_hits) > 1:
        notices.append(
            f"[{rule['id']}] 所有者 {owner} 内部有 {len(own_hits)} 处实现点"
            f"（目标是 1 处：{rule['planned']}）：" +
            "、".join(f"{p}:{ln}" for p, ln, _ in own_hits))

    # 2 非所有者包的实现侧重写：超出登记处数即 FAIL
    for path, text in sorted(impl_texts.items()):
        pkg = path.split("/", 1)[0]
        if pkg == owner:
            continue
        hits = scan(text, rule["impl_patterns"])
        if not hits:
            continue
        allowed = rule["registered"].get(path, 0)
        where = "、".join(f":{ln}" for ln, _ in hits)
        if len(hits) > allowed:
            violations.append(
                f"规则重写：`{path}`{where} 重写了 {owner} 的规则「{rule['rule']}」"
                f"（登记 {allowed} 处，实际 {len(hits)} 处）。"
                f"见 {rule['spec']}；做法：{rule['planned']}")
        elif len(hits) == allowed:
            notices.append(
                f"[{rule['id']}] 已登记待消除：`{path}`{where}（{rule['rule']}）")
        else:
            notices.append(
                f"[{rule['id']}] 登记过期：`{path}` 登记 {allowed} 处、实际 {len(hits)} 处"
                f"——债务已还清，请从 verify/rule_registry.py 的 registered 里删掉这行")

    # 3 登记里的文件若一处都不命中：登记过期
    for path, allowed in sorted(rule["registered"].items()):
        if path not in impl_texts:
            notices.append(f"[{rule['id']}] 登记过期：`{path}` 不在任何包的源清单里，请删登记行")
        elif not scan(impl_texts[path], rule["impl_patterns"]):
            notices.append(f"[{rule['id']}] 登记过期：`{path}` 已无重写（登记 {allowed} 处），请删登记行")

    # 4 测试侧故意独立复算：永久允许
    for path, text in sorted(test_texts.items()):
        hits = scan(text, rule["test_patterns"] or rule["impl_patterns"])
        if hits:
            notices.append(
                f"[{rule['id']}] 测试侧独立复算（允许）：`{path}`" +
                "、".join(f":{ln}" for ln, _ in hits))
    return violations, notices


def evaluate_all(impl_texts, test_texts, owner_header_texts=None):
    violations, notices = [], []
    for rule in RULES:
        v, n = evaluate(rule, impl_texts, test_texts, owner_header_texts)
        violations += v
        notices += n
    return violations, notices

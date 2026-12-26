# 证据附录：日志头 `entry_count` 单调性与头记录写者清单

> 归属：`PROPOSAL-日志世代翻新.md` 的静态证据附录。全部结论来自源码静态核对（未上机、未改代码）。
> 仓库：`nxfs-impl-wt-rename`（HEAD 以提案提交 `e78f16e` 为准）。核对时间：2026-12-02 20:34。

## 1. `entry_count` 只有一个推进点、一个初始化点、零个减法

### 1.1 唯一推进点（追加提交时）

`50-日志体系与恢复/journal_layout.c:888-893`
```c
/* 提交点：头记录（含 entry_count 与整体 CRC）落盘——整批一次。 */
p.entry_count = first_slot + count;
jr_prefix_encode(&p, head);
stfs_st_write_u32le(head + stfs_journal_head_crc_bytes(ctx->payload_bytes),
                    stfs_journal_head_crc(head, ctx->payload_bytes));
rc = stfs_journal_head_write(ctx, log_cluster, head, ctx->payload_bytes);
```

### 1.2 唯一初始化点（构造新头时归零）

`50-日志体系与恢复/journal_layout.c:273-278`
```c
p.entry_capacity = jr_derived_capacity(&p); /* p 的边界字段已就位，容量由此推出 */
p.entry_count = 0u;
p.data_cluster = data_cluster;
p.data_clusters = init->data_clusters;
p.layer = init->layer;
p.flags = 0u;
p.generation = (init->generation == 0u) ? 1u : init->generation;
```

### 1.3 50 包内不存在任何减法

```
$ grep -rn "entry_count--\|entry_count -=\|entry_count - 1" 50-*/
(无输出)
```

`checkpoint.c:231` 的 `node->entry_count = p.entry_count;` 是**检查点节点记账**（记录节点从哪一条开始），
不是对头记录 `entry_count` 的修改；`checkpoint.c:525` 的 `out->entry_count += 1u;` 亦然。

### 1.4 结论

```
头记录 entry_count = 单调递增；容量判据是 journal_layout.c:831-839 的两处；
⇒ 到达 entry_capacity 后**没有代码路径能把它降下来** ⇒ -90 一旦出现即为永久（跨重启不恢复，因为计数在盘上）。
```

## 2. 头记录（`log_cluster` 起始簇的头）的全部写者

| # | 位置 | 触发 | 对 entry_count / generation 的影响 |
|---|---|---|---|
| 1 | `journal_layout.c:287`（`stfs_journal_head_init` 内部） | 造盘 / 首次建日志 | `entry_count=0`；`generation = init->generation ?: 1` |
| 2 | `journal_layout.c:452` | 改层（权威性变更） | `layer` 改写、`generation+1`；**`entry_count` 原样保留** |
| 3 | `journal_layout.c:890` | 追加提交 | `entry_count = first_slot + count` |
| 4 | `windows-driver/stfs_win.c:5687` | **读头失败时驱动自行重建** | 见 §2.1（硬编码 `generation = 1u`、`entry_count = 0`） |
| 5 | `tools/*`（d0_mkfs / stfs_image / stfs_use / tools/vm/uefi_journal） | 仅工具/造盘 | 不属于运行时路径 |

### 2.1 驱动的“读失败即重建”路径：**已带开关，但默认仍是「会重建」**

`windows-driver/stfs_win.c:5682-5716`（原文节选，行号已核对）
```c
StfsWinDiagFlushKey(L"JrnHeadReadRc", (ULONG)(int32_t)rc);
if (g_jr_rebuild_on_err == 0u) {
    StfsWinDiagFlushKey(L"JrnRebuildBlocked", 1u);
    return 1;              /* fail-closed：宁可挂不上，也不抹掉别人的日志 */
}
StfsWinDiagFlushKey(L"JrnRebuildTaken", 1u);

RtlZeroMemory(&init, sizeof(init));
init.struct_size = (uint32_t)sizeof(init);
init.layer = d->kc.journal_layer_top;
init.folder_id = 1u;
init.parent_folder_id = 0u;
init.parent_slot = 0u;
init.log_clusters = 2u;          /* 5697 */
init.entry_area_clusters = 1u;   /* 5698 */
init.data_cluster = 0u;
init.data_clusters = 1u;         /* 5700 */
init.generation = 1u;            /* 5701：硬编码 */
RtlZeroMemory(d->journal.scratch + d->kc.journal_scratch_head_off,
              d->journal.payload_bytes);
rc = d->ktbl.journal_head_init(...);
if (rc == STFS_OK) {
    rc = d->ktbl.journal_head_write_ex(d->journal.jctx_mem, d->journal.root_cluster, ...);  /* 5708 */
}
```

**现状（2026-12-02 20:36 按源码复核，必须按实际默认写，不能按理想态写）**：

- 开关 `Parameters\JrnRebuildOnRead` **默认 = 1 ⇒ 旧行为：读失败就重建**，
  重建时 `generation` 硬编码 `1`、`entry_count` 置 `0`。
- 同文件里**已写好** fail-closed 分支（`g_jr_rebuild_on_err == 0` ⇒ 打 `JrnRebuildBlocked` 并 `return 1`
  拒绝挂载，不写盘），**但默认没有开**。
- 为什么不当场翻默认：这是**挂载语义**变更（读失败 ⇒ 拒绝挂载）。须先在健康卷上确认
  `JrnHeadReadRc` **一次都不出现**（说明这段路径在正常卷上根本不触发），再翻默认；
  翻之前还要验证"读失败时挂载被拒"，而不是被"修好"。

**对提议的影响（旧稿这里写反了，已更正）**：
1. **必须新增硬约束**（不是"无需"）：世代翻新落地前，`JrnRebuildOnRead` 要么默认关，
   要么重建路径先区分"头不存在"与"头存在但读失败"——否则一次瞬时读失败就会把世代打回 1、
   把条目抹掉，翻新等于白做且丢数据；
2. `JrnRebuildOnRead=1` 与世代翻新**不兼容**（会写 `generation=1 / entry_count=0`）⇒
   翻新落地后该参数应废弃，或仅保留给复现用途；
3. 观测键已具备：`JrnHeadReadRc` / `JrnRebuildBlocked` / `JrnRebuildTaken` / `JrnRebuildOnReadValue`。

## 3. `defrag` 不碰日志区（“翻新后无人覆盖”的证据）

```
$ grep -n "journal\|log_cluster\|JOURNAL" 70-文件块与分配/defrag.c
(无输出)
```

30（存储）/40（元数据）亦无对头记录前缀的写；不存在“日志区搬家把新世代盖回旧值”的路径。

## 4. 容量推导：`entry_capacity = 264`（与实测 263 互证）

```
常量（50/stfs_journal_layout.h）：
  STFS_JOURNAL_ENTRY_AREA_OFFSET   = 128
  STFS_JOURNAL_PARENT_ENTRY_BYTES  = 15
驱动建的根日志几何（stfs_win.c:5674-5676）：log_clusters = 2、entry_area_clusters = 1、data_clusters = 1
head_bytes = payload_bytes = 4088（实测 JrnPayload = 0xFF8）

inline_cap = (head_bytes - entry_area_off) / entry_stride = (4088 - 128) / 15 = 264
capacity   = inline_cap + (entry_area_clusters - 1) * per_cluster = 264 + 0 = 264
```

**实测互证**：写死卷上 `JrnRootSeen = 0x107 = 263` ⇒ 已写 263 条，离满仅差 1 条；
空目录连续创建 64 B 小文件时，**第 75 个失败**（≈3.5 条/次 × 74 ≈ 259–263）。

⇒ 两条独立结论：
1. 50 的 `entry_count` 单调 ⇒ 264 条用完后永久 -90；
2. 驱动建根日志用的是**最小几何**（2 簇、条目区 1 簇）⇒ 容量本身极小。

**⇒ 只做世代翻新、不放大几何，翻新会极其频繁；只放大几何、不翻新，只是把墙推远。两者需一起定。**

## 5. 复现与验收

```
复现（已实测）：空目录连续创建 64 B 空文件，N≈74 时首次 -90（LibRc=0xFFFFFFA6），此后一切写失败、跨重启不恢复
验收用例（已就绪）：dyn-re/stfs-journal-full-case.ps1 + dyn-re/run-journal-full-case.sh
  输出：RESULT verdict=PASS|FAIL@N first_fail_n=.. JrCpN=.. dir=.. elapsed_ms=..
  判据：PASS = 跑满 120 个无 -90，且 JrCpN>0（只看“没失败”不足以证明回收在跑）
```

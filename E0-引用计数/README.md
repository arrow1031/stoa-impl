# E0 · 引用计数独立原型（extent refcount ledger）

> task-164【F1.1b】的可执行切片。**不接主链**：不改 40/70/05 的任何源码、不改盘上格式、
> 不改公开 ABI；只把提案里推荐的记账模型做成一个能用测试钉住的小库。
>
> 设计文档（配套独立注解）：
> - 提案：`docs/COW-REFCOUNT-PROPOSAL-2026-12-15.md`
> - 本目录：模型、API、构建与读数（本文件）

## 1. 这是什么 / 不是什么

**是**：一个按 **extent（首簇 + 簇数）** 记账、计「入边引用条数」的引用计数表 + 玩具对象图模型，
用判据 ①~④ 和变异自证 ⑤ 验证「COW 克隆共享根对象、写时 CoW 分叉、最后一个引用释放才归还簇」。

**不是**：不是 40/70 的接线，也不是盘上格式。表里没有任何字节落盘——盘上真值仍是 40 的元数据
对象图（活动总账根 / 快照条目根 / 子卷条目根），计数只是从图重建出的**内存派生索引**。

## 2. 模型（为什么是 extent / 入边计数）

StFS 的元数据对象是「连续簇区间 + 不可变版本」：改写走 CoW 落新簇，旧版本对冻结视图继续有效。
共享的单位因此是**整个 extent**（对象/映射块/数据游程），不是单个簇。把每个指针看作一条入边：

```
持有者（活动根 / 快照条目 / 子卷条目） --retain--> ROOT
ROOT(2 簇)  --retain--> SHARD(1)  --retain--> FILE(1)  --retain--> MAP(1)  --retain--> DATA(8)
```

- `refs` = 指向该 extent 的入边条数；同一个 extent 被两个 root 共享 ⇒ refs=2。
- **COW 克隆** = 给快照根 extent 加一条入边（refs +1），**0 簇分配**。
- **写** = 新版本整链新簇（retain 新根，持有者切根，release 旧根）；旧根 refs 仍 >0 ⇒ 不动。
- **销毁最后一个引用** = refs 减到 0 ⇒ 递归销毁该对象（先 release 它持有的子边）并归还它独占的簇。
  共享的子边仍被别人持有（refs>0）⇒ 不归还。
- **安全阀**：双释放/释放不存在项 ⇒ `REFC_ERR_UNDERFLOW`；对归零未 reap 的项再 retain ⇒ `REFC_ERR_ZERO`；
  重叠 extent ⇒ `REFC_ERR_OVERLAP`；提交失败可 `rollback`（undo 日志）。

## 3. API（`refcount.h`）

| 函数 | 语义 |
|---|---|
| `refc_init(t, mem, cap, cluster_capacity)` | 绑定调用方内存（零动态分配），初始化表 |
| `refc_retain(t, first, clusters)` | 加一条入边；不存在则插入 refs=1 |
| `refc_release(t, first, clusters, &refs)` | 减一条入边；`out_refs==0` 表示「提交成功后可由调用方释放簇并 reap」 |
| `refc_reap(t, first, clusters)` | 释放簇后删除 refs==0 的条目 |
| `refc_query(...)` / `refc_check(...)` | 查计数 / 检查不变量（有序、不重叠、不越界） |
| `refc_rebuild(t, edges, n)` | 挂载期从盘上入边列表重建（先 reset 再逐条 retain） |
| `refc_txn_begin/retain/release/commit/rollback` | 一组变更的 undo 事务（提交失败整组回退） |
| `refc_live_count / refc_live_clusters` | 判据读数（活 extent 数 / 覆盖簇数） |

**提交顺序纪律**（与 40 `cow.c` 阶段 E 同形）：release 到 0 只是「可以回收」的判定；
**必须先让元数据提交点（总账）落盘成功，再调用 `refc_reap` 并释放簇**。提交失败要 rollback，
不能在提交前释放（否则回滚后仍有人引用，簇已发给别人）。

## 4. 测试与复跑

```
D:\DSH\dsh-home\dsh-runtimes\dsh-primary-runtime\dependencies\python\python.exe E0-引用计数\build.py
# 受限环境（进程对仓库子目录无写权限）：用 E0_BUILD_DIR 指到可写目录
```

`build.py` 做三件事，任一步不符预期就退非 0：

1. `test/test_refcount.c`：表单测 + 8000 步确定性随机模型与 oracle 对拍；
2. `test/test_clone_model.c`：玩具对象图跑判据 ①~④（外加 3b 反向）；
3. **变异自证**：`-DTOY_MUTANT_RELEASE_FREES` 重编（把「递减」改成「直接释放」），
   只跑 `criterion3`，**必须红**；变异版反而绿 ⇒ 构建失败。

本机实跑读数（2026-12-15，zig cc `-std=c11 -Wall -Wextra -Werror -O2`）：

```
[E0] test_refcount: 35148 checks, 0 failed
-- criterion1: COW clone space delta == 0 --            （根 extent refs 3；克隆 0 簇）
-- criterion2: CoW fork isolation (write source / write clone) --
-- criterion3: destroy clone, source still readable --
-- criterion3b: destroy snapshot, clone/source still readable --
-- criterion4: all references dropped => clusters return to free pool --
    [读数] base=13 freed=39 allocated=39 (run1==run2)
[E0] test_clone_model: 74 checks, 0 failed
[E0] test_clone_model (criterion3): 9 checks, 7 failed   ← 变异版
[E0] MUTATION CAUGHT: criterion3 red under direct-free mutant (rc=1)
[E0] OK: table unit tests + criterion1..4 + mutation self-proof
```

模型体积：ROOT(2)+SHARD(1)+FILE(1)+MAP(1)+DATA(8)=13 簇；每写一次整链 CoW 再 +13 簇；
销毁克隆归还其独占链 -13，销毁快照再 -13，全部引用清空后 live=0、freed=allocated=39。

## 5. 它证明了什么 / 没证明什么

**证明**：extent 入边计数能支撑「COW 克隆共享根、写克隆/写源互不污染、销毁任意一方另一方仍可读、
全部引用清空后簇归零且表无残留」；并且「把递减改成直接释放」这种变异会被判据 ③ 抓住。

**没证明（留给主链接线）**：
- 与 40 的 40+ 个释放点、`stfs_meta_has_snapshots()` 全局门、`edit_commit` 阶段、70 分配器的接线；
- 挂载期从真实 `alloc_walk_used` 重建的重复 extent 去重与真实容量（本原型的 rebuild 是逐边 retain）；
- **可写克隆的挂载路径不存在**（`ledger.c` 对 `opts->subvol` 强制 read_only）——见提案「需要人类拍板」；
- 真实卷上的崩溃一致性（提交前/后断电的重建路径）。

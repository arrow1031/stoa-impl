# 写入/读取吞吐：IO 放大逐条实测（2026-11-11 10:30）

> 工具：`40-元数据引擎/bench/io_trace.c`（宿主 RAM 设备 + 逐条 IO 轨迹，无 QEMU 干扰）
> 构建：`zig cc ... -o bench/io_trace.exe bench/io_trace.c <40 源> <30 源> <20 源>`
> 用法：`io_trace.exe <case> [-S]`（`-S` = 装 128 KiB io_scratch，开批数据写）

## 一、结论先行（三条，都是可复查的计数）

1. **批数据写的分支从来没跑过**：驱动从未给 `mctx.io_scratch` ⇒ `maxb == 0` ⇒
   `file.c:1960` 的 `maxb >= 2u` 永远为假 ⇒ 1 MB 写退化成 **256 次 4 KiB 设备写**。
2. **那条分支即使接上也会崩**：块头数组按 8 写死却允许 `maxb` 到 64 ⇒ 栈越界
   （实测 `w64k` 直接 panic：`index 144 out of bounds for type 'uint8_t[128]'`）。已修。
3. **读路径比写路径烂两个数量级**：对 1 MiB 文件的**一次 4 KiB 读**要 **281 次设备 IO、
   读 2248 扇区（1.15 MiB）**；按 4 KiB 缓冲读完整 1 MiB ⇒ **103 134 次 IO、读 825 072 扇区
   （422 MiB）** = **422 倍读放大**。`Get-FileHash` 默认 4 KiB 缓冲就在这里被拖死
   （客机侧实测 1 MiB 回读 27.4 s = 0.04 MB/s）。

## 二、写路径逐条轨迹（1 KiB 写，一共 16 次设备 IO）

```
R clu=7   x1     文件头对象
R clu=5   x3     同两个簇在**一次写内被重复读 3 遍**（缓存缺失）
R clu=6   x3
W clu=10..14 x5  一次写落 5 个元数据簇（CoW 新版本），**且 10-14 物理连续**
W lba=65536/65538  x2   主账（各 1 扇区）
W lba=99328/99330  x2   次级账（各 1 扇区）
```

即：**1 KiB 数据 ⇒ 54 次设备 IO（客机，含其它活动）、16 次（宿主清洁口径）、20 KiB 元数据写**。

## 三、批数据写开关的效果（同一份源码，只差 `-S`）

| 用例 | 批写关 | 批写开 | 写入扇区数（必须相同） |
| --- | --- | --- | --- |
| 1 KiB | 16 ops | 16 ops | 44 / 44 |
| 4 KiB | 21 | 21 | 76 / 76 |
| 64 KiB | 36 | **21** | 196 / 196 |
| 1 MiB | **277** | **29** | 2124 / 2124 |

64 KiB 的 16 次 4 KiB 写合成 **1 次 128 扇区**写；1 MiB 的 256 次合成 **8 次**。

## 四、读路径逐条实测

| 用例 | 设备 IO | 读扇区 | 读放大 |
| --- | --- | --- | --- |
| 1 MiB 文件里读 4 KiB（一次调用） | **281** | 2248 | 281x |
| 同上，256 次 4 KiB（= 读完 1 MiB） | **103 134** | 825 072 | **422x** |
| 1 MiB 一次大缓冲读完 | **793** | 6344 | 3.2x |

⇒ **每次 `stfs_meta_file_read` 都把该文件的块映射整体重走一遍，成本 O(文件块数)**。
大缓冲读把这次走查摊掉，所以 793 vs 103134 —— 差 130 倍，全在"每次调用重新建映射"。

## 五、已落地的改动（本批）

| 文件 | 行 | 改动 | 验证 |
| --- | --- | --- | --- |
| 40-元数据引擎/file.c | 1249 | 新增 `FILE_IO_BATCH_MAX 32u`（唯一权威：夹取与数组同源） | 40 包测试全绿 |
| 同上 | 1969/1973, 4971/4976 | 两处 `heads[8u*...]` → `heads[FILE_IO_BATCH_MAX*...]`（**修栈越界**） | 同上 + 复现证明 |
| windows-driver/stfs_win.c | 1261-1263, 1787, 2955-2959, 2342 | 128 KiB `io_scratch` staging（分配/释放/接线），开关 `Parameters\\IoBatch` | 驱动编译+签名通过 |
| 同上 | 1782-1786, 2007-2072, 2999-3001 | `WinFlushBarrier`：IRP_MJ_FLUSH_BUFFERS + 有界等待；接进 `storage.host.barrier`（此前从未赋值 ⇒ R-16 的屏障是空操作） | 同上 |

批上限取 32（不是 64）是因为 `[stack]` 判据要求 `file_append_fast_impl` 栈帧 ≤ 2048 B：
64 簇时 2072 B 直接编译失败，32 簇回落到安全区。

## 六、下一批（按收益排序，都已有实测依据）

1. **读：每句柄复用块映射**（最大单点收益，422x）
   现状：每次 `stfs_meta_file_read` 都 `file_reader_init_any()` 重建映射。
   做法：`meta.h` 加性尾字段 `uint8_t *reader_cache; uint32_t reader_cache_bytes;`
   （与 `io_scratch` 同范式，NULL = 行为逐字不变），file.c 用键
   (subject.a/b, gen, size, map_version) 复用上一份 reader；写路径改 gen ⇒ 自然失效。
2. **写：连续元数据簇合并**（1 KiB 写 5 次 → 1 次）
   clu 10..14 物理连续，都是 CoW 新版本，且全在提交点之前 ⇒ 可攒到屏障/提交点时一次 40 扇区写。
3. **写：同事务重复读消掉**（6 次 → 2 次）
   1 KiB 写里 clu 5/6 各读 3 遍；一次 `create` 里各读 6 遍。
4. **账：主/次级账各 2 个 1 扇区写**（4 次 → 2 次）。

目标（宿主清洁口径）：16 → 7（1 KiB），21 → 12（4 KiB）。

## 七、读放大的逐条形态（r4k：1 MiB 文件里读 4 KiB）

```
R clu=269/270 x6 each   ← 元数据对（同一份被读 6 遍）
R clu=268   x3
R clu=271   x1
R clu=10..2xx ×N        ← **把文件的数据块一个个读过去**（4 KiB 的请求读到了全部 256 块）
```

一次 4 KiB 读 = **281 次设备 IO / 2248 扇区（1.15 MiB）**。读的不是"多读了相邻数据"，
而是 **O(文件块数) 的扫描**：4 KiB 请求把整份 1 MiB 数据块按 8 扇区逐个读了一遍。
⇒ 与"缓存不缓存映射"无关，这是**每次读调用都做一次全链走查**。
下一批必须先定位这 256 次读发生在 `file_map_load_all` 还是 `file_reader_advance`
（两者都在 file.c，工具已经能出逐条轨迹，改一行打印即定位）。

## 八、工具怎么复现

```bash
cd 40-元数据引擎
ZIG_GLOBAL_CACHE_DIR=/tmp/zc ZIG_LOCAL_CACHE_DIR=/tmp/zc TMPDIR=/tmp \
  F:/Workspace/.tools/ziglang/zig.exe cc -std=c11 \
  -I . -I ../fs-api-design -I "../30-存储抽象层" -I "../20-兼容层与安全路径" \
  -o bench/io_trace.exe bench/io_trace.c ledger.c txn.c cow.c attrs.c dir.c dirhead.c \
  event.c file.c handles.c names.c snapshot.c subject.c subvol.c \
  "../30-存储抽象层/storage.c" "../30-存储抽象层/storage_crc.c" \
  "../30-存储抽象层/storage_badsector.c" "../30-存储抽象层/storage_smart.c" \
  "../20-兼容层与安全路径/safepath.c" "../20-兼容层与安全路径/safepath_crc32c.c"

./bench/io_trace.exe w1k            # 1 KiB 写，逐条 IO
./bench/io_trace.exe w64k -S        # 64 KiB 写 + 批数据写
./bench/io_trace.exe r4k            # 1 MiB 文件里读 4 KiB（读放大）
```

## 九、读放大的**根因已定位**（file.c:4057 `file_map_validate`）

`file_map_validate()` 从 4086 行起有一段"逐块读块头做校验"的循环（判据 ①②③：
段长之和 == block_count、块头 used 与映射一致、分配位图一致）。它**每次读调用都跑一遍
整个文件的块**——而 `batch` 只在 `ctx->io_scratch != NULL` 时才非 0（4090 行），
驱动又从不给 io_scratch ⇒ **逐块 8 扇区读**：

| 用例 | io_scratch=NULL（今天） | io_scratch=128KiB（本批已接线） | 倍数 |
| --- | --- | --- | --- |
| 1 MiB 文件里**读 4 KiB** | 281 ops / 2248 扇区 | **28 ops** / 2248 扇区 | 10.0x |
| 256 次 4 KiB（读完 1 MiB） | 103 134 ops | **38 366 ops** | 2.7x |
| 1 MiB 一次读完 | 793 ops | **540 ops** | 1.5x |

**⇒ 本批的 io_scratch 接线同时救了两条路**（写路径按批写、读路径按批校验）。

**但读放大本身还在**：读 4 KiB 仍要读 2248 扇区（1.15 MiB）——因为**校验把整份文件读了一遍**。
下一步该动的是"校验结果能否跨调用复用"（键：subject + gen + size + block_count + map_blk），
一次读不该触发全文件扫描。这才是把 422x 降到 1x 的那一刀（预计 38 366 → 约 300）。

## 十、更新后的目标（宿主清洁口径）

- 1 KiB 写：16 → 7（同事务重复读 + 连续元数据簇合并 + 账 2 扇区合并）
- 4 KiB 写：21 → 12
- 4 KiB 读：28 → **约 4**（复用映射校验）

## 十一、重复元数据读的**归因已完成**（临时探针，已撤）

在 `file_attr_load` / `stfs_meta_edit_commit` / `stfs_meta_subject_read` 各插一行标记，
设备侧边跑边打印，得到一次 4 KiB 写的**真实调用序**：

```
[STAGE] edit_commit                    ← 建文件那次提交
[STAGE] subject_read a=0 b=0   x6      ← 同一次建文件里读同一主体 6 遍（每遍 2 次设备读）
[STAGE] edit_commit
[STAGE] subject_read a=1 b=0
  >> R lba=67449            ← 文件头对象
[STAGE] file_attr_load
[STAGE] subject_read a=0 b=0  >> R 67433, R 67441
[STAGE] subject_read a=0 b=0  >> R 67433, R 67441      ← 同一主体，同样的两簇，第 2 遍
[STAGE] subject_read a=0 b=0  >> R 67433, R 67441      ← 第 3 遍
  >> W 67473/67481/67489    ← 3 个元数据簇
  >> R 67489  >> W 67489    ← 同一簇读-改-写
[STAGE] edit_commit
  >> W 67497..67529 (5 簇)  ← 另 5 个元数据簇
  >> W 65538, 65536         ← 主账
  >> W 99330, 99328         ← 次级账
```

**根因**：`file_attr_load`（file.c:2419）里 `stfs_meta_dir_find_chunk_of_entry` +
`stfs_meta_dir_load_chunk` 对**同一个主体 (0,0)** 读了 3 遍，每遍 = 2 次设备读（对象头簇 + 载荷簇）。
一次 `create` 更是读 **6 遍**。这就是"同事务内重复读"的全部来源 —— **不是缓存缺失的随机现象，
是这一条路径把同一份对象反复取**。

**最省的修法**：在 `file_attr_load` 内**只读一次**目录块载荷，把 `ci` 的查找与载荷读取合并
（现在 `dir_find_chunk_of_entry` 与 `dir_load_chunk` 各自走一遍链）。预计 1 KiB 写 16 → 12 ops。

## 十二、本批第二刀已落地：`file_attr_load` 的重复读合并（2026-11-11 11:10）

**做法**：新增 `stfs_meta_dir_find_chunk_loaded()`（dir.c / meta_internal.h），
一次走链同时完成「定位条目所在块」+「带回该块头/主体/长度」。旧路径是
`find_chunk_of_entry`（走链、把命中块读进 buf）→ `load_chunk`（**把同一块再读一遍**）。
判据一字未改：同一个 `dir_chunk_load`、同一个 `dirhead_validate`，只是不再读第二次。
公开入口 `stfs_meta_dir_find_chunk_of_entry` 保留原样（其它调用方零改动）。

| 用例 | 改前 | 改后 | 读次数 |
| --- | --- | --- | --- |
| 1 KiB 写 | 16 ops | **14** | 7 → 5 |
| 4 KiB 写 | 21 | **19** | 8 → 6 |
| 64 KiB 写 | 36 | **34** | 8 → 6 |
| 1 MiB 写 | 277 | **275** | 8 → 6 |
| 1 MiB 文件里读 4 KiB（+io_scratch） | 28 | **26** | — |

测试：40 包**全部通过** + 容量自测 126/0；驱动 `drvbuild.py --all` OK=64 FAIL=0（`[stack]` 门禁通过）。

**剩下两刀**（都在写路径，需评估顺序风险）：
1. `create` 仍读 12 次、写 9 次（21 ops）——建文件走的是另一条路径（`dir_chain_manifest` +
   `file_attr_load` + 提交各一遍），同一主体仍被读 6 遍；
2. 连续元数据簇（clu 10..14）合并成一次 40 扇区写。
这两条都需要「攒到提交点再落」的机制 ⇒ **属于写回范畴，按 R-16 纪律必须在屏障接线 + 崩溃注入
测试全绿之后才动**（lead 已明确此顺序）。

## 十三、R-16 屏障：**提交链确实每次都要求屏障**（宿主计数桩证明，2026-11-11 11:25）

起因：部署后 `FlushCount=0`，需分清「没发」与「没写」。查证结论分两层：

### 13.1 两条路别混（这是 `FlushCount=0` 最容易被误读的地方）

| 路 | 位置 | 触发条件 | sync |
| --- | --- | --- | --- |
| ① **R-16 本体**（提交链 C2） | `cow.c:1198-1213` | `edit->ledger_dirty != 0` 且未设 `STFS_META_OPEN_NO_COMMIT_BARRIER` | **写死传 1** |
| ② 调用方要求的"返回即可持久" | `txn.c:434-458` | 调用方 `sync != 0` | file.c 全部传 0 |

⇒ file.c 六处 `stfs_meta_txn_commit(..., 0u, ...)` **不影响 R-16**：① 无条件发。
`flags_effective = ctx->flags`（ledger.c:1824），驱动从未置 NO_COMMIT_BARRIER ⇒ ① 恒定生效。
`stfs_st_open`（storage.c:610-670）不 memset `ctx->host` ⇒ 驱动在 open 之前接的 barrier 不会被冲掉。

### 13.2 实测（bench 里的屏障计数桩）

```
w1k   BARRIER total=3  this-op=1     ← 夹具建文件 2 次 + 本次写 1 次
w4k   BARRIER total=3  this-op=1
w64k  BARRIER total=3  this-op=1
w1m   BARRIER total=3  this-op=1
```

**⇒ 一次 `stfs_meta_file_write` 恰好请求 1 次 `stfs_st_flush(sync=1)`。**

### 13.3 那 `FlushCount=0` 怎么读（新增归因键 `FlushReq`）

`WinFlushBarrier` 入口即 `InterlockedIncrement(&d->flush_req_n)` 并写 `FlushReq`（在任何闸门之前），
另有 `FlushNoTgt`：

| FlushReq | FlushCount | 结论 |
| --- | --- | --- |
| 0 | 0 | 这一轮没写过（看 `CreWrN` 是否也没涨）或 C2 没要 |
| >0 | 0 | 被入口闸门挡回：`FlushNoTgt=1` ⇒ `d->target` 空；否则 pnp_state≥2 |
| >0 | >0 | 屏障在发，`FlushMsLast/FlushMsTotal` 即真实成本 |

### 13.4 本批第三处改动（`create` 路径同款合并）

`stfs_meta_dir_find_entry_loaded()`（dir.c + meta_internal.h）：按名查重后不再 load 同一块一遍。
实测 `create` 的 IO 数未变（21）⇒ 该路径的 12 次读**不在**这一对调用上，需另查；
改动本身等价（判据不变），保留。40 包测试全绿、驱动 OK=64 FAIL=0。

## 十四、新边界判据：批数据写下的 R-16（`[B4-③戊]`，2026-11-11 11:20）

**这条为什么必要**：批数据写（`io_scratch`）是本批新开的**生产配置**，它改变了"一次写发几次设备写"
这个形状 ⇒ 旧的（未批）顺序用例**不覆盖**新边界。

**观测口径（先写"怎么看到"，再谈注入）**：

| 判据 | 观察面 | 判据形态 |
| --- | --- | --- |
| O1 | 屏障计数桩 `g_bar_calls` | 一次文件写 == 1 次屏障 |
| O2 | 屏障回调里记的 `dev.write_calls` | 屏障前已有写、且不是最后一笔 |
| O3 | `dev.write_calls` | 16 簇 < 16 次设备写（批写生效） |
| O4 | 设备写轨迹 + 账区分类 | 最后一笔非账写 + 1 == 第一笔账写（先数据后提交点） |
| O6 | 易失缓存 + 第 1 笔写后掉电 + 重挂载 | `power_cuts==1`、屏障 0 次、**旧文件 size 仍是 8192**（不是 65536） |

账区分类用包 20 的唯一布局实现（主账 `STFS_LAYOUT_LEDGER_PRIMARY_LBA`、
副账 `stfs_layout_secondary_ledger_lba(partition_sectors)`），不自己编公式。

**有牙自检**：把 `io_scratch` 临时去掉 ⇒ `FAIL 戊 O3：16 簇没有变成 16 次设备写`。
⇒ 该判据能区分"批写生效/没生效"，不是摆设。

**仍未覆盖**：④ 回放幂等（AC-50 日志桥范围；40 的夹具里日志桥为空）⇒ 建议单独立项。

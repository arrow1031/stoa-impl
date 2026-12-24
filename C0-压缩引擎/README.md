# C0 压缩引擎（独立小库）

> 2026-12-20（task-227）：本目录的 6 个源（`chunk_{index,read,write,sched,handoff}`、`lz4_block`）已 mv 进 `40-元数据引擎/`（唯一实现点，并入 40 SPEC.sources）；本目录保留测试/证据/读数脚本，仍是 `verify/stfs_pkg.py` `INDEPENDENT_PROTOTYPE_DIRS` 登记的独立原型（不属实现包集合）。`build.py` 的源码路径已改指 40。

> 状态：**独立小库，尚未接进 40；不动盘上格式、不动 ABI、能力位仍为 0。**
> 依据：`docs/COMPRESSION-DESIGN-2026-12-15.md`（设计单）与任务卡 `task-163`。
> 日期：2026-12-15。

## 这是什么

这是压缩引擎的**第一块可独立交付的切片**（人类 2026-12-15 指示：「大件可以先派个流当模块做，做好了接上（先独立小库，然后抽一个窗口库合并）」）。
它包含三样东西：

1. **LZ4 block 编解码 kernel**（`lz4_block_internal.h` / `lz4_block.c`）
   - freestanding：无 libc、无堆、无全局状态；对象里**没有未定义外部符号**（`build.py` 解析 COFF 符号表自证）。
   - 压缩器工作区 = **16 KiB**（4096 槽 × u32 哈希表），由调用方提供；解码器**零工作区**；
     各函数栈帧受编译期 `-Wframe-larger-than=1024` 约束（每帧 ≤ 1 KiB）。
   - 解码器对截断、零/越界 offset、输出越界、末块规则（末序列≥5 B 字面量、末匹配起点 ≤ 末尾前 12 B）
     **明确拒绝**（`STFS_LZ4_ERR_BAD_STREAM` / `DST_TOO_SMALL`），不静默吞错。
   - 编码格式按标准 LZ4 block（序列 = token / 字面量长度 / 字面量 / 2 B LE offset / 匹配长度）。
     ⚠️ 未用外部 LZ4 实现做交叉验证——只做了本库 roundtrip + 畸形流 + 变异自证；接 40 前若要外部互操作应先补这一项。

2. **可压缩性测量工具**（`measure.c`，宿主 CLI，只读）
   - 读一批真实文件 → 按 K 簇 chunk 实压/实解 → 输出省簇百分比、随机 4 KiB 读放大分布、
     压缩/解压耗时、4 KiB 采样 order-0 熵探测的跳过/漏判。
   - **不**改属性、**不**改格式、与能力位无关。
   - 目的是把 P2/P4 的「值不值得改格式」从推测变成读数。

3. **独立测试 + 变异自证 + 读数脚本**（`test/`、`build.py`）
   - plain 必须全绿；4 个变异变体必须各自红在预期用例上。
   - 真实语料读数落在 `evidence/`，结论写在 `docs/COMPRESSIBILITY-READOUT-2026-12-15.md`。

面向读者的独立说明另见 `docs/COMPRESS-ENGINE-MODULE-2026-12-15.md`。

## 文件清单

```
C0-压缩引擎/
├─ lz4_block_internal.h          LZ4 block kernel 公开接口 + 变异负对照宏（默认 0）
├─ lz4_block.c          kernel 实现（freestanding：无 libc/无堆/无全局状态）
├─ chunk_index_internal.h        v4 页级 chunk 索引编解码 + 随机读 locate（freestanding）
├─ chunk_index.c
├─ chunk_read_internal.h         v4 解压读路径：CKI4 chunk table + 页解码 + 损坏分类码（freestanding）
├─ chunk_read.c
├─ chunk_write_internal.h        v4 压缩写侧：产可移交块 + 读回校验（卷拒读闸门已迁包 20）（freestanding）
├─ chunk_write.c
├─ chunk_sched_internal.h        空闲作业调度：开关默认关 + 机械盘门 + 空闲门 + 预算（纯判定；不建线程）
├─ chunk_sched.c
├─ chunk_handoff_internal.h      移交协议（删原文）：用户批准闸门 + 幂等 + 中断回滚 + 写前日志（经 store 回调）
├─ chunk_handoff.c
├─ measure.c            可压缩性测量 CLI（宿主工具；不属于内核/40 源码）
├─ measure_index.c      v4 页级索引测量 CLI（P4 读数）
├─ build.py             构建 / 测试 / 读数入口（zig cc）
├─ test/
│  ├─ test_lz4.c        独立测试（roundtrip / 压缩比 / 边界 / 畸形拒绝）
│  ├─ test_chunk_index.c 索引 roundtrip / 损坏拒绝 / locate / 读放大（变异自证）
│  ├─ test_chunk_read.c 解压读往返（4 类数据 × 3/4/5/16 chunk）/ 跨 chunk 边界 / 损坏分类拒读 / 读放大（变异自证）
│  ├─ test_chunk_write.c 压缩写往返 / 不可压缩如实 SKIP / 门槛有牙 / 校验有牙 / padding 分支 / 读放大（变异自证）
│  ├─ test_chunk_sched.c 调度：默认关 / 机械盘门 / 空闲门 / 预算与限速（变异自证）
│  ├─ test_chunk_handoff.c 移交：批准闸门 / 簇释放与读回哈希 / 预提交回滚 / 每回调点掉电重跑一致 / SKIP / 参数（变异自证）
│  ├─ handoff_harness.h 移交协议的内存簇存储脚手架（测试与 tools/ch_probe 共用）
│  ├─ run_tests.py      plain 必须绿 + 4+2+3+3+2+2 个变异变体必须红（含 freestanding 符号检查）
│  ├─ make_corpus.py    真实语料 manifest（git 固定 ref 文本 + 本机真实 PE/JPEG）
│  ├─ run_readout.py    编译 measure + 生成语料 + 跑读数并落 build/readout.{json,txt}
│  └─ run_index_readout.py 编译 measure_index + 生成语料 + 跑 v4 索引读数
├─ evidence/
│  ├─ readout-2026-12-15.json    旧（无索引）读数原始 JSON
│  ├─ readout-2026-12-15.txt
│  ├─ corpus-2026-12-15.json
│  ├─ index-readout-2026-12-15.json  v4 页级索引读数（P4）
│  ├─ index-readout-2026-12-15.txt
│  ├─ corpus-index-2026-12-15.json  索引读数语料元数据
│  └─ sched-handoff-readout-2026-12-16.txt  task-201 调度 + 移交读数（测试节选 + 两个探针原始输出）
└─ README.md
```

## 怎么跑

python 用仓库约定的 DSH 运行时：
`D:\DSH\dsh-home\dsh-runtimes\dsh-primary-runtime\dependencies\python\python.exe`。
在本目录下：

```
python build.py build      # 编 kernel 对象（freestanding 符号检查）+ measure.exe + measure_index.exe
python build.py test       # 8 段：plain 必须绿 + 16 个变异变体必须红（LZ4 4 / 索引 2 / 读路径 3 / 写侧 3 / 调度 2 / 移交 2）
python build.py readout    # 无索引真实语料读数（build/readout.json + build/readout.txt）
python build.py readout-index  # v4 页级索引读数（build/index-readout.json + .txt）
```

产物默认落在 `C0-压缩引擎/build/`（`.gitignore` 已忽略，不入仓）。
若运行身份是**低完整性**（例如本机 subagent 的 python/zig 子进程不能写 git 工作树），用环境变量
`STFS_C0_BUILD_DIR` 指向可写的临时构建目录（本次读数即以此方式在 `F:\Workspace\_c0_build` 生成，
再把人读/JSON 证据复制进 `evidence/`；构建目录用完删除）：

```
$env:STFS_C0_BUILD_DIR='F:\Workspace\_c0_build'
python build.py test
python build.py readout
```

## 本次测试结果（复核用）

```
kernel object OK (freestanding, no undefined external symbols): lz4_block.o
SUMMARY checks=953 failed=0
MUTATION OK mut_corrupt:           FAIL test_roundtrip_shapes: roundtrip bytes differ
MUTATION OK mut_literal_only:      FAIL test_ratio_live: compressible 64 KiB did not shrink below 1/4
MUTATION OK mut_accept_bad_offset: FAIL test_reject_malformed: offset=0: rc=0 expected=-2
MUTATION OK mut_skip_end_rules:    FAIL test_reject_malformed: last literals <5: rc=0 expected=-2
INDEX PLAIN OK: SUMMARY checks=119 failed=0
INDEX MUTATION OK mut_whole_chunk: rc=1 -> FAIL test_index_read_amp: aligned 4 KiB read must touch <=2 clusters
INDEX MUTATION OK mut_skip_crc:    rc=1 -> FAIL test_index_reject_corrupt: bad crc accepted
chunk_read object OK (freestanding; only sibling symbols unresolved): chunk_read.o
SUMMARY checks=2788 failed=0
CR PLAIN OK: SUMMARY checks=2788 failed=0
CR MUTATION OK mut_skip_decompress: rc=1 -> FAIL test_cr_roundtrip: short read 312 != 49152
CR MUTATION OK mut_k_one:          rc=1 -> FAIL test_cr_roundtrip: full read failed (4294967294)
CR MUTATION OK mut_missing_as_raw: rc=1 -> FAIL test_cr_reject_corrupt: open null table: rc=0 want=-2
ALL TESTS PASS
```

最后三行是 2026-12-16 加进来的解压读路径变异（`STFS_CR_MUT_*`，同样只在测试构建里开）。

task-201（调度 + 移交）新增 [7/8][8/8] 两段：`chunk_sched` 62 条检查 / 0 失败、`chunk_handoff` 170 条检查 / 0 失败（含 clean_ops=16 个回调点逐个注入掉电后重跑状态哈希一致），4 个新变异各自红在预期用例；判定行见 `evidence/sched-handoff-readout-2026-12-16.txt`。

变异开关是 `lz4_block.c` 里的 `STFS_LZ4_MUT_*`（默认 0；只在 `test/run_tests.py` 的负对照变体里置 1，
不在交付构建里开）：

| 变体 | 宏 | 必红用例 |
|---|---|---|
| `mut_corrupt` | `STFS_LZ4_MUT_CORRUPT=1` | `test_roundtrip_shapes` |
| `mut_literal_only` | `STFS_LZ4_MUT_LITERAL_ONLY=1` | `test_ratio_live` |
| `mut_accept_bad_offset` | `STFS_LZ4_MUT_ACCEPT_BAD_OFFSET=1` | `test_reject_malformed` |
| `mut_skip_end_rules` | `STFS_LZ4_MUT_SKIP_END_RULES=1` | `test_reject_malformed` |

## v4 页级 chunk 索引（P4）

人类 2026-12-15 已定 P1–P5：P2 允许破格式 v4、P4 用 chunk 索引让「≥25% 省簇」和「4 KiB 读放大 ≤2×」同时成立。
实现切片在 `chunk_index_internal.h/.c` + `measure_index.c`，格式提案见 `docs/COMPRESS-FORMAT-V4-PROPOSAL-2026-12-15.md`，
读数见 `docs/COMPRESS-INDEX-READOUT-2026-12-15.md`。

K=4 pages（16 KiB）在本次 834 文件/35.8 MB 真实语料上：**数据省簇 29.30%（含索引 29.17%）**；
**页对齐 4 KiB 读 max=2 簇、100% ≤2×**；压缩/解压约 320/895 MB/s。
非对齐 4 KiB 读跨两页时最多 4 簇（P3 读路径需按页对齐；提案 §4 写明）。

## v4 解压读路径（P3 落点，2026-12-16）

读侧最小切片在 `chunk_read_internal.h/.c`：输入只有「该文件数据区字节 + 文件大小」，不读文件头/映射/属性——
这就是 P3 的落点（解压在存储层之上、文件层之下）。

- `stfs_cr_open()`：校验 CKI4 表（魔数/版本/页大小/K/entry_bytes/保留位/描述符紧排/索引 blob 布局/表 CRC32C）
  并按文件大小推出页数与 chunk 数；`K ∈ {1,2,4,8}`，本次判据用 **K=4**。
- `stfs_cr_page_stored()` / `stfs_cr_page_decode()` / `stfs_cr_read()`：页 → 存储位置 → 解压（raw 原样拷贝；
  压缩页必须解到**恰好**页逻辑长度）；任意 offset 可读，页对齐 4 KiB 读可复算设备簇跨度（≤2 簇）。
- **损坏分类码**（不合并成一个错误）：`CORRUPT`（索引缺失/魔数/CRC/链断/非法 LZ4 流/压缩页 >4088）、
  `NOT_SUPPORTED`（version>1 / page_shift≠12 / 未知 K / 未知 codec 口径）、`OUT_OF_RANGE`、`SHORT`、`BAD_ARG`。
  **索引缺失一律 CORRUPT，绝不静默按 raw 返回原始数据**（有变异负对照钉着）。

读数：19 个夹具（全零 / 随机 / 高压缩比文本 / 混合 × 3/4/5/16 chunk + 3 个末页部分页）逐字节往返一致，
校验 2788 条；混合夹具 16 chunk（64 页 = 32 raw + 32 压缩）**页对齐读 max=2 簇**。
详见 `docs/COMPRESS-READ-PATH-SLICE-2026-12-16.md`。**产品路径消费者仍为 0**（没有接 40/30）。

## v4 压缩写侧（2026-12-16）

写侧最小切片在 `chunk_write_internal.h/.c`：**显式发起 → 读出 → 压缩 → 写新块（不动原文）→ 读回校验 → 标记「可移交」**。
它产出的 data run + chunk table 与读侧是**同一份格式**（索引 blob 直接调 `stfs_ci_encode()`，表 CRC 与读侧同口径），
所以「写进去的块」能被 `chunk_read.c` 解回原文——判据的落点就在这里。

- `stfs_cw_compress()`：逐页 LZ4，`clen ≤ 4088 && clen < 页逻辑长度` 才存压缩页（否则 raw）；
  raw 4096 B 页在数据区绝对偏移 `mod 4088 > 4080` 时补 ≤7 B 零 padding（P4 的读放大 invariant）；
  **省簇不到门槛（默认 25%）⇒ 如实 `STFS_CW_SKIP`，不产块、写过的输出区间清零**（不假装压了）。
- `stfs_cw_verify()`：用**读侧**把产出的表 + 数据区解一遍，逐页逐字节比对源，并复算每页的物理簇跨度。
  `stfs_cw_compress()` 在打 `handoff_ready` 之前必须过这一步；任何不符 ⇒ 清零 + `CORRUPT`，绝不留半块。
- **卷闸门已迁出本包**（★task-200，2026-12-16）：「这卷我读不读」的唯一实现点在包 20 的 `stfs_volhead_gate()` / `stfs_volhead_decide()`（三端与库都要调，而它们不链接 C0）。本包只保留字节布局。
  （原文，作为历史：`stfs_cw_volume_gate()`：v4 压缩卷拒读规则的**唯一实现点**（未来版本 / `incompat` 压缩位 / 未知 incompat 位
  ⇒ 如实拒；干净 v3 ⇒ 放行；魔数不对 ⇒ 「不是我的卷」）。三端**尚未接线**（见下）。

显式入口（判据①的消费者）：`tools/cw_probe.c`（`python tools/build_cw_probe.py` 构建），
`cw_probe --out DIR FILE...` 把普通文件压成 `<name>.ckdata` + `<name>.cktable`，SKIP 时一个字节都不写。

读数：真实文件（本仓源码/文档）**省簇 25.0%–50.0%**（stfs_win.c 1.67 MB 省 37.8%、K=4、页对齐读 max=2 簇）；
随机 256 KiB **如实 SKIP，省 0‰、不产块**；中文密集的 201 KB markdown 只省 20‰级 ⇒ 如实 SKIP（低于门槛就不压）。
详见 `docs/COMPRESS-WRITE-SLICE-2026-12-16.md`。**40/30/05 侧消费者仍为 0**（要等卷头闸门 + 移交卡）。

## 空闲作业调度 + 移交协议（task-201，2026-12-16）

两段都落在 C0，纯 freestanding（`chunk_sched.o` 无未定义外部符号；`chunk_handoff.o` 只用同目录四个兄弟对象的符号）。

- **调度 `chunk_sched_internal.h/.c`**：纯判定、**不建线程**、不读盘、不压缩；tick 由调用方既有 worker 周期调
  （驱动侧调用形态同 `windows-driver/stfs_win.c` 的 `StfsWinRecycleTick`——D39 worker 每轮调一次；
  探针 `tools/ch_probe sched-bench` 用调用方周期驱动）。闸门顺序固定：
  `enabled==0`（**默认关**）⇒ `media_rotational==0`（只针对机械盘）⇒ 没活 ⇒ 距上次前台 I/O < `idle_window_ms`
  ⇒ 总预算用尽 ⇒ 距上次放行 < `tick_interval_ms`；否则 `RUN` 并授权 ≤ `budget_pages_per_tick` 页（4 KiB/页）。
  默认：`enabled=0`、`idle_window_ms=2000`、`tick_interval_ms=100`（同 D39 周期）、`budget_pages_per_tick=16`（64 KiB）。
- **移交 `chunk_handoff_internal.h/.c`**：经调用方给的 `stfs_ch_store_t` 回调碰盘（本模块不碰设备、不分配器）：
  ① **用户批准闸门** `stfs_ch_approval_gate()`（唯一实现点；无批准/无批准人/无时间/记录 CRC 坏/作业或原文哈希不符 ⇒ 拒；
  未批准时 **0 次 store 调用**）→ ② 读 journal 恢复（预提交 ⇒ 回滚、提交点后 ⇒ 续完、DONE ⇒ 幂等零写）→
  ③ 读原文 + `stfs_cw_compress()`（哈希必须与批准记录一致）→ ④ journal `PREPARE` → ⑤ `alloc_run` 新 data/table 簇 →
  `stfs_cw_bind_data_first()` 把首簇绑进 CKI4 表头并重算表 CRC → `write_run` → ⑥ 从 store 读回再 `stfs_cw_verify()` →
  ⑦ journal `STAGED` → `commit_map()`（**提交点**）→ journal `COMMITTED` → ⑧ `free_run` 原文簇（幂等）→ journal `DONE` →
  经读侧解回来整文件哈希 == 原文哈希（`readback_ok`）。写前日志固定 96 B（magic 'CHJ1' + 阶段 + 哈希 + 簇区间 + CRC32C）。
- **显式入口**：`tools/ch_probe.c`（`python tools/build_ch_probe.py`）——
  `ch_probe handoff FILE` 打批准记录 / 簇账 / 读回哈希 / 幂等重放 / 无批准拒写 / 预提交掉电回滚 / 提交点后掉电续完 / 重跑状态哈希；
  `ch_probe sched-bench [--rounds N]` 前台吞吐前后读数（off / on-idle / on-budget / on-ssd；同一核 + HIGH 优先级，各臂按轮交替配对）。
- **`stfs_cw_bind_data_first()`**（写侧新增小函数）：压缩时还不知道新块会被分到哪簇；移交侧先压表、再 alloc 拿首簇、再把首簇写回
  CKI4 表头偏移 16 并重算表 CRC——CRC 口径只在 `chunk_write.c` 一处，调用方不自己改字节。
- **读数**（`evidence/sched-handoff-readout-2026-12-16.txt`）：转移 `chunk_write.c`（20600 B，K=4）：原 6 簇 → 新 4 簇（data 3 + table 1，
  `saved=333‰`），原文簇区间释放后 0 个仍占用，读回 CRC32C/FNV-1a 与移交前逐位相同；16 个回调点逐个注入掉电→重跑与干净跑状态哈希一致、
  无簇泄漏；无批准 `NOT_APPROVED`、store_ops=0。调度：off 6003.8 MBps / on-idle 5959.3（配对 0.45%）/ on-budget 5906.4（1.83%，worker 占空比 0.267%）；
  on-ssd 9 次 tick 全 `SKIP_NOT_ROTATIONAL`、0 页授权、0 次压缩。

**没做的（如实）**：驱动/40 侧消费者仍为 0 —— 驱动不链接 C0（`drvbuild.py` 的 `PKGS` 不含 C0），40 也没有 `map3` 读写路径；
「机械盘」事实源（设备 SeekPenalty 探测）与「前台 I/O 计数」在驱动里也还没有供给点；批准界面（FSCTL/工具）未做。
详见 `docs/COMPRESS-SCHED-HANDOFF-2026-12-16.md`。

## 测量模型（读数怎么算；不是已定格式）

`measure.c` 顶部写死并回显在 JSON `model` 段：

```
cluster_payload   = 4072 B   # 今日 4096 簇 = 8 B 簇头 + 16 B 块头 + 4072 B 载荷
chunk_header      = 16 B/chunk（保守给压缩容器头留位；--chunk-header 可调）
chunk_logical     = K × 4072 B（默认 K ∈ {1,2,4,8,16}）
stored_clusters   = ceil((lz4_len + chunk_header) / 4072)
raw fallback      = stored >= 今日所需簇数 ⇒ 存原样，沿用逐块映射（读放大 1 簇）
压缩 chunk 随机读 = 必须读整个 chunk：放大 = stored_clusters（4 KiB 单位加权）
全零 chunk        = 单列计数/字节/簇，不计入压缩收益（HOLE 是否做是另一件事）
熵探测            = 每 chunk 首 4 KiB 的 order-0 熵 ≥ 7.5 bit/B ⇒ 预测跳过（仅统计，不省真实压缩）
```

限制与诚实边界：

- 只测**数据面**编码压缩；不含元数据、日志、对象头（原设计也明确不压它们）。
- 4096/4072、16 B chunk header 是模型假设；P2 的盘上格式尚未定，不能把读数当成格式设计。
- raw fallback 的 1 簇读放大是保守假设（认为未压缩 chunk 仍走逐块直接映射）；若最终映射粒度变了要重算。
- 语料是混合真实文件（仓库自身源码/文档 + 本机 Windows 真实 PE/JPEG），结论是**该语料**的；
  语料组成与系统文件 sha256 记在 `evidence/corpus-2026-12-15.json`。

## 读数结论（详见 docs/COMPRESSIBILITY-READOUT-2026-12-15.md）

语料：836 文件 / 37,832,977 B（src 519/14.83 MB，docs 311/7.15 MB，bin 4/13.22 MB，media 2/2.64 MB）。

| K 簇 | chunk | 省簇 | 压缩 | 解压 | 随机 4 KiB 读放大 avg/p95/max | ≤2× 读占比 |
|---|---|---|---|---|---|---|
| 1 | 4072 B | **0.00%** | 280.8 MB/s | — | 1 / 1 / 1 | 100% |
| 2 | 8144 B | 9.15% | 292.3 MB/s | 727.0 MB/s | 1 / 1 / 1 | 100% |
| 4 | 16288 B | **25.90%** | 334.9 MB/s | 664.7 MB/s | 2.22 / 3 / 3 | 50.2% |
| 8 | 32576 B | 31.61% | 370.9 MB/s | 675.1 MB/s | 4.22 / 7 / 7 | 22.2% |
| 16 | 65152 B | 34.76% | 405.7 MB/s | 710.0 MB/s | 7.20 / 12 / 15 | 18.5% |

- **K=1 省 0.00%**：与设计单「块 == 1 簇 ⇒ 簇内压缩零收益」实测吻合（9710 个非零簇，压了 0 个省不了 1 簇）。
- **P4 两条判据在无 chunk 索引时打架**：K=4 是达到「≥25% 省簇」的最小 K（25.90%），但随机 4 KiB 读放大
  ≤2× 的读只占 50.2%；K=2 读放大 100% 达标但只省 9.15%。选 K 还是加 chunk 索引属于 P4 人类裁定。
- 分类：src K=8/16 省 42.3%/45.6%；docs 26.2%/29.9%；bin 28.2%/31.6%；media 全 K 省 0%（熵探测 100% 跳过、零漏判）。
- 熵探测（阈值 7.5、4 KiB 采样）：漏掉可压 chunk = **0**；整体只跳过 2.9 MB/3.76%（media + 少量 bin），
  省压缩时间 1.1–1.8%；对「不是 jpg/mp4 但 LZ4 压不动」的文本/二进制 chunk 基本不预测（wasted 仍在）。
  这说明熵探测能挡住 jpg/mp4，但**不能替代试压**作为省 CPU 的唯一依据。

## 边界（明确不做 / 不许碰）

- **没接 40/30/05/windows-driver**，没改现有包源码、没动 ABI、没动盘上格式、没开能力位。
- 不做透明写时压缩、不做格式/映射设计、不做 Cc/mmap 读路径、不做 B0 解码、不做恢复/提交点。
- `measure.c` 只是宿主 CLI（用了 libc 的 stdio/malloc/math），**不**属于内核；能进 40 的只有
  `lz4_block_internal.h/.c` 这一对 freestanding 文件。
- 没有改 VM、没碰宿主机驱动。

## 以后怎么接进 40（P1–P5 全绿之后）

这不是现在就能接的步骤清单——**准入条件 P1–P5 未达成，任何一条都足以让接入停下**：

| 前置 | 卡点 | 本库已提供什么 / 还差什么 |
|---|---|---|
| P1 形状 | 透明属性 vs 空闲作业+用户移交（先答这个） | 本库不预设形状；只提供纯编解码与测量 |
| P2 格式 | chunk=K 簇 + 变长 extent/chunk 表/尾簇打包获批；版本/特性位写死；B0/Linux/Windows 三端拒读规则 | 读数给出 K 与省簇的量化权衡；格式设计单仍缺 |
| P3 解压点 | 明确解压点在 section 之下，重算读放大/EOF；替换 `CC-MMAP-DESIGN:61` 前提 | 解码器零工作区（≤1 KiB 栈帧），适合放数据面；读路径集成未做 |
| P4 消费者+数字 | Windows 属性/FSCTL 或 tools 命令；省簇判据 + 4 KiB 读放大上限 | 测量工具可直接复跑语料；消费者仍为 0 |
| P5 崩溃安全 | staging/提交点/挂载回收；压缩块不可变、重压走新分配/COW | 未涉及；原设计的「按扇区恢复」另立 |

若将来切口成立，接入 40 的形态应是：40 文件数据面 `file_chain_read/write` 之下的一个 freestanding 模块，
压缩由调用方传入 16 KiB 工作区（不能塞栈）；chunk 容器/映射/CRC 口径按 P2 的格式决定，不由本库自行发明。
在此之前，`lz4_block.c/h` 与 `measure` 保持独立，可在任意宿主上复核。
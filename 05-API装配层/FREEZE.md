## §0 冻结次序

本包的冻结顺序（**改上层先于改本层**，违反即判红）：

1. **`stfs.h`（API 设计仓）先冻结**：结构尺寸、`STFS_ABI_MAJOR/MINOR`、错误码集合。
   本包只**消费**它，绝不私改（`stfs.h` 是各部位"该怎么互相调用"的权威标的）。
2. **本包 `stfs_api_assembly.h`**：冻结两支入口（`stfs_query_interface` / `stfs_library_info`）
   与两个标识宏（`STFS_EA_VENDOR` / `STFS_EA_BUILD`），以及宿主测试用的 `stfs_ea_table()`。
3. **装配表成员只增不改**：新成员一律**追加**（= MINOR）；插队或改序 = MAJOR，**禁止**。
   **第二张 `const` 表**（O1 的 opcode 派发表，`assembly.c` 末尾的 O1 段）同样是只读、
   同样零可变全局状态；它的行数与契约的 74 个 `STFS_OP_*` 由编译期闸门钉住
   （`STFS_EA_OPCODE_COUNT`），与 O0 归属表逐行对账由 `test/opcode_reconcile.py` 每次 `build.py` 执行。
4. **本包不定义任何核心语义**：每个成员只转发到"就近所有者"的实现面；
   未实现的成员**一律指向如实返回 `STFS_ERR_NOT_SUPPORTED` 的桩**（issue #15，2026-12-09：
   **表内不留 `NULL`** —— `NULL` 表位对持表调用方就是 `0xC0000005`），并逐条登记在
   `verify/api-coverage.md`（状态列**仍是** `未具备`/`延后`：表里非 NULL ≠ 已实现）。

## §1 完成度怎么算

本包**暂无 AC 编号**（AC 由 meta 侧开发包定义，尚未写；故 `build.py` 里 `ac_first=1, ac_last=0`
区间取空 —— 这**不是**藏检查）。完成度由两条机器判据管：

- 铁则 §17 的登记表 `verify/api-coverage.md`：本包成员的状态列由 `未装配` 起步，
  随 E1b~E4 **逐条**转 `已具备`（每条都必须有"正面用例 + 一条有牙负对照"）；
- 棘轮基线 `verify/api-coverage-baseline.txt`：缺口数**只减不增**。

## §2 切片记录

| 切片 | 内容 | 状态 |
| :--- | :--- | :--- |
| **E1 切片 1** | 装配点：`const` 表 + `stfs_query_interface`（ABI 有牙校验、失败不改写 `*out`）+ `stfs_library_info`（9 字段、能力位如实为 0）+ 3 条有牙负对照 | ✅ 本地 `build.py` 六阶段全绿 |
| E1 切片 2..n | 逐组成员接线（40 卷/文件/事务/快照/子卷/主体 → 50 窗口 → 30 健康/坏道 → 20 L4 → 70/90 整理 → D0 格式化 → 80 数据面） | ⏳ |
| **B10 落地面桥** | `footprint_sink.c`：把 70 的脚印契约（`stfs_defrag_footprint_sink_fn`）翻译成 50 的载荷链接链（`stfs_journal_payload_link_append_chain`）；编码无损、零槽不落、未接线 ⇒ `NOT_WIRED`、50 的码 ⇒ `SINK`＋原码留档 | ✅ 本地 `build.py` 六阶段全绿（桥用例 51 项） |
| **B10 回读端** | `footprint_sink.c` 的 `stfs_ea_footprint_chain_read` / `_pending_scan`（+ `footprint_internal.h`）：读回 50 落地的链（1 次 `head_read` + 逐槽 `payload_link_read`），按**簇状态表 + 归属探针**回答「归还落地了吗」（三态，见下一行） | ✅ 真卷镜像用例 80 项（写链 → 断开重开 → 按槽逐字段回读；三态判定含 `stale` / `unverified` / 探针填错；`BUFFER_TOO_SMALL` 不静默截断） |
| **A4/A5 读回链**（恢复语义） | `stfs_ea_footprint_gaps()`（`footprint_sink.c`，声明在内部头）：把**可安全重放的连续簇段**报出来（`first_cluster`/`clusters`/`pending`/`seq`/`kind`/`new_cluster`），恢复驱动照着它重放；归别人（`stale`）/ 归属未知（`unverified`）/ 判不了（`unjudged`）的簇**一个都不进清单**，只进 `stats` 计数 | ✅ 真挂载卷用例 62 项：落 3 条真脚印 → **断线丢内存状态** → 重挂 → 逐字段回读相同 → 清单给 2 段簇区间（落地那条不出现）；读错槽 ⇒ 返 `complete=0`（不伪造脚印）；桥摘掉 ⇒ `NOT_SUPPORTED` 且不吃计数 |
| **恢复侧归属校验**（2026-12-14，危害 `docs/FOOTPRINT-REALLOC-HAZARD-2026-12-14.md` §6(a)） | 「这段是 USED」**不等于**「这段仍归我」（冷却到期后重新分配是设计允许的）⇒ 加归属探针 `stfs_ea_fp_owner_probe_t`（回调，从 40 的 `alloc_walk` owner 推导，**零新增持久结构**）+ 参考实现 `stfs_ea_fp_owner_probe_init`；判据变三态：归我 ⇒ 可重放 / 归别人 ⇒ `stale` 绝不重放 / 未知（含没给探针）⇒ 保守不重放。**搬动面（kind = 0/1）另判新块**（2026-12-14 第二批）：`new_lba` 归我 ⇒ 已落地 ⇒ 旧块可回收；`old_lba` 仍归我 ⇒ 没落地 ⇒ 什么都不做（`NOT_LANDED`）；两者都不成立 ⇒ `stale` —— 因为 `defrag_impl()` 第 ② 步先要求偏移已指向 `new_lba`、第 ⑤ 步才释放旧块 ⇒ 走到释放时旧块**必然无主**，按旧块判据会拒掉每一次搬动（旧块永远泄漏） | ✅ 真挂载卷用例 142 项（其中搬动面三态 36 项）：两个真目录的对象簇按**真 owner** 判「归我 / 归别人 / 不知道」；同一张状态表只换归属 ⇒ 判词翻；清单里每个簇都确认归该脚印身份；不给探针 / 永远"不知道" ⇒ 清单为空；假探针换答案 ⇒ 判词对调（有牙） |
| **O1 opcode 派发表**（工单 #16，2026-12-09） | `assembly.c` 的 O1 段：74 行 `opcode → 内部函数` 表（54 行指向真实函数、19 行如实 `-4` 的桩、1 行第 0 号哨兵 `-20`）+ `stfs_ea_opcode_holes()` 空位自检；判据 `test/test_opcode.c`（74 行探针 + 五条负对照）与 `test/opcode_reconcile.py`（与 O0 表逐行对账 + 七条负对照） | ✅ 本地 `build.py` 六阶段全绿（O1 328 项；对账 PASS）。**边界**：只登记不调用（实参编组属 O3）、不接驱动 FSCTL（O2）、不改契约/磁盘格式 |
| **空闲向下渗透桥** | `assembly.c` 的 `ea_pen_read` / `ea_pen_note` / `stfs_ea_penetrate_step`：40 不 include 50 ⇒ 回读/留痕以**回调**交进 `stfs_meta_tree_penetrate_schedule`，错误码原样上浮 | ⚠️ 入口判据 ✅（无效卷 ⇒ `INVALID_HANDLE` 不吞；填错 ⇒ `INVALID_ARG`）；**待补**：`pending_before/after` + `batch_id` 前进（需可挂载卷夹具，见 §4） |

| **窗口三行接线**（task-63，2026-12-14） | `window_begin/commit/status` 从"恒 -4 的桩"换成 05→50 的薄适配器（`ea_window_begin/commit/status`，`g_api` 那三个成员就是它们）。API 面**今天只能表达空窗口**（`stfs_window_options_t` 没有主体集合，40 也没有「本窗口该含哪些主体」的入口；拿 `subject_gen_map` 的可转换映射当窗口主体集 = 替 40 定语义）⇒ 适配器只开/提交/查询空窗口，并在**动作内**拒绝它表达不了的输入：`wait=1` ⇒ 🟦 `-4`（50 没有等待点）、未绑日志 ⇒ 🟦 `-4`（卷上没有日志引擎）、要填 mutated 列表而结果结构没有容量字段 ⇒ 🟥 `-4`（今天不可达）。`empty_window / crossed_half_count` 不外传（API 结果没有字段，`journal.h:960-963` 记的 A-5）。**边界**：这是「装配完成」层级 —— 产品路径消费者**仍为 0**（驱动 `->window_` = 0；D4 公开面未拍板）；非空窗口要等 40 先给主体集入口 | ✅ `build.py` 六阶段全绿（窗口段 32 项：真挂载卷 + 真打开的 50 上下文，走通 OK/BUSY/INVALID_ARG/NOT_FOUND/(-4) 六种回答）；opcode 表 **57 WIRED / 16 STUB / 1 SENTINEL**，`opcode_reconcile.py` PASS（3 行进 `WIRED_AFTER_ADAPTER`；O0 文档那列仍写"只差接线" = 已记台账漂移，不改别人的表）。**注**：本文件 O1 行写的"54/19"因此过期，本条取代它 |
| **推进分组**（task-61 第一步，2026-12-14） | 57 个 WIRED 行各带一个 `group` 字段（`STFS_EA_OP_GROUP_{NONE,O2,O3_DIRECT,O3_ENVELOPE}`），**按机械规则从代码导出**：O2 = 驱动经函数表已在调同一内部函数（15 行）；O3_DIRECT = 落点签名能由 `stfs_ea_op_request_t` 的 in/out 承载（指针 ≤2 / 无回调 / 无二级指针 / 返回 `stfs_status_t`，34 行）；O3_ENVELOPE = 反例（8 行）；非 WIRED 行一律 NONE。⚠ **该字段现在是死字段**（生产代码里只有 `test/test_opcode.c` 读它；派发体 `ea_op_wired` / 桩族一个字节都不读）⇒ 编组前后 74 行返回码逐字不变；将来按「动作式派发」原则做派发点决策输入时要单独立项（会改变返回码）。新增 `test/opcode_groups.py`（5 条变异自检）接进 `build.py` | ✅ `build.py` 六阶段全绿；`O1-OPCODE-GROUPS PASS`；74 行探针：编组前（`dc1c51a` 树）vs 编组后**同一测试 exe** diff **为空**（原文见 `docs/CONNECT-2026-12-14.md` §3.1）；变异 A（VOLUME_OPEN 分错组）⇒ 分组判据红 2 条 + C 用例红 2 条；变异 B（`ea_op_wired` 返回码 -1→-4）⇒ 探针 diff **114 行**（57 行 ×2）|
| **操作码生产入口 + 三值码表退役 + O3 首批 20 行编组**（task-61 第二步，2026-12-15） | `stfs_ea_op_t`（3 值）+ `assembly_host.c` 3 分支 switch 已删；信封 `opcode` = 契约 `stfs_opcode_t`（74 值）；`stfs_ea_host_serve()` 是 `stfs_ea_dispatch()` 的第一**生产调用者**（`assembly_host.c:103`）；`ea_op_wired` 按 `req->opcode` 编组 20 个 O3_DIRECT 行（清单见函数上方），其余 WIRED 行仍 -1；NULL/坏 `struct_size` 请求全部仍 -1（老 74 行探针读数逐字不变）。`opcode_reconcile.py` 接进 `verify/gate_all.py:1311-1314`（先 `--selftest`；修好了一条写死 0x060C 而恒绿的自检负对照）。**边界**：`stfs_ea_host_serve` 的调用者仍只有 `test/test_host.c`（A0 真 IPC 服务端仍 0）；驱动按码入口（O2）仍 0；信封仍是进程内 C 结构（非 §6 序列化线格式）；契约 `stfs.h` 0 变更。详见 `docs/OPCODE-ENTRY-2026-12-15.md` | ✅ `build.py` 六阶段全绿（opcode 356 项 / E5 60 项 / reconcile PASS / groups PASS）；变异 A（删 QUOTA_GET 编组 case）⇒ `serve(0x060C)=-1` 红 3 条；变异 B（serve 恒 -4）⇒ test_host 红 13 条；`--selftest` 7 条负对照全红、exit 0 |
| **窗口公开面（D4 落地）**（task-63，2026-12-15；契约 v1.29.0） | 契约 `stfs_window_result_t` 尾追加 `mutated_capacity`（入）/ `empty_window` / `crossed_half_count`（出）（+`reserved3`），56 → **72 B**（ABI 1.28→1.29）。05 `ea_window_commit/status` 改用**加性** `struct_size` 闸门（旧 56 B 调用方照收：新字段不读不写）＋共用 `ea_window_project_result`：A-5 两事实外传、`mutated_count != 0` 且容量不足/没给缓冲 ⇒ `STFS_ERR_BUFFER_TOO_SMALL`（不截断、失败不写输出）。公开消费路径：`stfs_query_interface` 取表 → `kernel().journal_open_ex(meta_handle=卷)` 绑定（50 的原子绑定）→ `api->window_*`。**边界**：仍只开空窗口（options 无主体集 / 40 无「本窗口该含哪些主体」入口 ⇒ 🟥）；`mutated_count != 0` 分支今天不可达（未假装测过）；驱动 `->window_` 消费者仍 0（本层只把公开面做通） | ✅ `fs-api-design`：`verify_layout` 断言 `sizeof==72` 与偏移 56/60/64；C11 布局/对齐/C++17 全绿。05 `build.py` 六阶段全绿；新用例 `test/test_window_public.c` 42 项：公开表三接口调用 + 与 50 直接实现**同脚本 10 步对拍** rc 逐项一致 `[-40,0,0,0,-2,-20,0,-40,0,0]`、三观测点逐字段一致 + 旧 56 B 加性闸门。变异：M1（删空窗口投影）⇒ 红 3 条；M2（闸门改精确等长）⇒ 红 2 条 |
| **窗口主体集（task-165）**（2026-12-15） | 非空主体集窗口：集合由 **40 圈定**（`stfs_meta_subject_window_set` 选待移交 = `FROZEN`/`CONVERTING` 且未移交过的主体 + 目标 `next`），`ea_window_begin` 把这对数组原样喂给 50 的 `stfs_journal_window_begin`（执行输入），`window_commit` 在窗口边界执行移交。`stfs_window_options_t` **不加**主体集合字段（集合是 40 的判定义务，journal.h H.0 裁定 1）；集合为空仍走空窗口（现状不变）。`crossed_half` 是资格计数、**不是入选闸门**（40 今天没有对外的增量转换入口，若拿进度当闸门窗口永远空）。**边界**：`converted_entries`/`deferred_entries` 仍恒 0；`mutated_count != 0` 分支首次可达；驱动 `->window_` 消费者仍 0 | ✅ 40 `build.py` 全绿（4303 项 / 0 失败，新用例 `test_window_subject_set`）；50 全绿（新用例 `test_window_nonempty_set`：40 圈定 → begin → status → commit → 目标 `handed_over=1`/世代 1→2、源 DEAD、再开窗回空窗口）；05 全绿（`test_assembly` 窗口段追加非空路径）；`wired_consumer` / `header_surface` OK。变异：M1（拿进度当闸门）⇒ 40 红 1、50 红 13；M2（去掉 cap 闸门）⇒ 40 红 2 |


## §3 B10 脚印落地面桥为什么在本层（归口，不可搬走）

70 拥有**脚印契约**但**不 include 50 的头**（零依赖孤岛）；50 拥有**载荷链接格式**但
`journal.h` §3c 明写「`tag` 的取值域与 `value` 的含义**归归属层**，本包只按结构落位/回读」。
⇒ 「谁把 70 的脚印翻译成 50 的链」只能由**同时认识两边的那一层**承担，05 正是那一层。

三条冻结口径：

1. **标签词汇归本层**（tag 1 OLD_LBA / 2 NEW_LBA / 3 SEQ / 4 KIND / 5 FILE_ID / 6 CLUSTERS）；
   50 侧一个都不认识，也不许认识。
2. **零槽不落**不是省事：50 的两个槽都不得为 0，而在这条记录里 0 恰好就是
   「没有新块」（归还 / 抢占）与「没有身份」这两件事本身。
3. **码不冒充**：50 的返回码一律折算成 `STFS_BLK_ERR_SINK`，原始码留在
   `ctx->last_journal_status`（两侧码表值域不同，直传会被误读）。

## §4 判据纪律（从踩过的坑里长出来的，逐条对应一次真红）

0. **先读被调方契约，再谈归因**（2026-11-13，三个人先后判错的那次）：
   我当时的推理是「零 05 代码也能复现 ⇒ 不是 05」，但**我的 probe 同样误用了契约**
   （`payload_link_append_chain` 的 `out_slot` 是数组，见 `journal.h` §3c 原文）。
   ⇒ 判定归因前，**先翻到被调方头文件的那句话**；"我这边的复现不经过 X"只证明 X 不在环上，
   **不证明我的调用方式是对的**。契约原文是唯一能定案的东西。
1. **失败路径上的出参要单独断言「没留半份」**（2026-11-13，我自己写出来的 bug）：
   `stfs_ea_penetrate_step` 曾经把**未初始化**的局部 `sr` 整份 `*out = sr` 交给调用方 ——
   而 40 在**卷句柄无效**时**返回前根本不写出参**（`40/dir.c:3305-3307`）⇒ 栈垃圾被当成结论。
   抓它的判据不是"返回值对不对"（那个一直是对的），而是：
   `CHECK(sr.struct_size == sizeof(sr))` ＋ `CHECK(sr.pending_before == 0u && sr.batch_id == 0u)`
   —— 即**「失败时出参要么不动、要么是干净的初值」必须显式断言**。
   只在成功路径上验出参 ⇒ 等于没验；而"写半份"最坏（调用方会把垃圾当结论）。
   **通用口径**：凡本层 `*out = 内部结构` 之前，必须先把内部结构清成初值（本层用 `memset`），
   再逐字段填；断言里同时钉"成功路径的字段"与"失败路径的干净度"。
2. **判据要能在"崩溃"与"失败"之间分辨**：行为取证**先断言后调用**（否则置 NULL 时崩在 `printf` 之前，
   `exit 139` 读不出原因）；同理，"找不到依赖工具"的红要能与"判据真的失败"分开。
3. **非平凡性先钉住**：例如回读端先断言 `head.entry_count == 6`（1 树边 + 5 条链接）再回读，
   否则"回读到 0 条"也能过。
4. **包内 SPI 不进公开头**（2026-11-13 Lead 背书）：今天只有本包用例调用的入口（回读端、渗透桥）
   放 `footprint_internal.h`（照 30 的 `storage_internal.h`，**不列** `SPEC.headers`）。
   摆进公开头 = 「公开了但只有自己调」的 C 债务 = 账面污染；等宿主恢复路径 / 第 39 个内核表成员
   真用上，再**上移**进公开头并登记跨包接线。**这不是"为了变绿藏起来"**：判定依据是"有没有包外调用者"。
5. **未测出来的判据不许写成"已具备"**：渗透桥的 `pending_before/after`、`batch_id` 前进、
   「有活却没注册回调 ⇒ `NOT_SUPPORTED`」都要求**已挂载且有待渗透子树**的卷；
   本包今天没有可挂载卷夹具 ⇒ §2 表里如实写"待补"，**不谎报**。
6. **调别人的"出参数组"契约时，长度按公式给，并用哨兵判据钉住**（2026-11-13，被骗了一整天的那条）：
   `stfs_journal_payload_link_append_chain` 的 `out_slot` 是**数组**（`journal.h` 原文：
   `out_slot[i] == out_slot[0] + i`、"必须能放 `count` 个 `uint32_t`"，= `sizeof(uint32_t) * count`）。
   05 的 sink 曾传**单个 `uint32_t`** ⇒ count=5 时写穿调用方帧 **16 B**，砸掉返回地址。
   现场特征是**三件套**：只在 `-O1`/`-O2` 崩、只在**非 main 帧**调用时崩、`-O0` 与"从 main 调"都侥幸通过
   —— 而且**加两个全局哨兵就能让它翻面通过**（布局摇奖）。
   ⇒ 判据**不是**"不崩了"：`test/test_recover_chain.c` 里用「数组后贴 4 个哨兵，越界 1 字节即红」
   ＋一条**故意单值**的负对照（后面用 8 个 u32 兜住，证明哨兵会红）。修完 **`-O0`/`-O1`/`-O2` 三档全跑**。
   口径：**"`-O0` 绿 + 不崩"是这次被骗的原因**，不是证据。
   这条判据已**机械化**：`verify/array_out_contract.py`（三档 + 哨兵 + 负对照 + `--self-test`），
   进 `gate_all` 的 mandatory 回归（`GATE-ROSTER.md` 24 号）。
   **新增「数组出参」API 时必须同批把它纳入那条回归** —— 它**不会**自动覆盖新接口。
7. **别为清债造壳**：不接受"调了不管返回值"、"只为了让它有消费者而调一次"。
   判据的分界是：把被调方的返回码**原样上浮**，并且有一条负对照能证明"没吞"。
---

## §5 2026-12-31 追加：W1B Step D1b（ktbl ㉛ 6 成员，568 → 616 B）

契约 `fs-api-design/stfs.h` 尾追加 6 个可选成员与两个镜像类型（`stfs_write_prepare_result_t` 32 B /
`stfs_write_prep_info_t` 24 B；静态断言钉住）；`STFS_ABI_MINOR` 不变。本包 `assembly.c` 只做薄适配
（结果/能力逐字段搬，签名零语义改写），不改任何既有成员行为；`windows-driver/ktbl_handshake.h` 可选单
同步 6 个成员（`STFS_WIN_KTBL_OPTIONAL_MEMBERS`），`verify/selftest_driver_group.py` 616 锚点更新。
判据：`test/test_assembly.c` D1b 段（表尺寸/六成员/旧 568 B 容量哨兵/caps/prep_bytes/prep_info/
真挂载卷 begin→data→commit append 与 abort/overwrite 读回/struct_size 与 token_bytes 闸门）。

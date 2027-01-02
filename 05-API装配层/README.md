# 05-API装配层

把各核心包的「本包实现面」接成 `stfs.h` 的对外 ABI（`stfs_api_v1_t` + `stfs_query_interface`
+ `stfs_library_info`）。**只接线与转译，不重写任何规则。**

## 归属裁定（为什么不是 `A0`）

`StFS开发包/交接报告/API缺口审计与裁定.md` §5.3 原判装配层归 `A0-Windows集成层`（理由：
包名就叫"集成层"、`40`/`50` 文档点名 `A0`）。§5.6 **改正**为新建本包，因为放 `A0` 会**同时**
打破它的两条硬纪律：

| `A0` 的硬纪律 | 装配层为什么会打破 |
| :--- | :--- |
| `A0/build.py` 阶段 0：**文件作用域可变对象 0 个** | 真实部署里操作表由 IPC 客户端注入 ⇒ 需要可变全局指针 |
| `AC-A0.1`：**进程边界**、不得静态链接核心 | 装配层要调 40/20/50/… ⇒ 会把核心拉进 A0 进程 |

而装配层**必须与核心同进程**（`stfs.h` §7 的 L2/L3 契约要求热路径零拷贝共享内存），
故它不是 OS 适配层的一部分。`A0` 地位不变：继续做 OS 映射，**通过 IPC 客户端消费 API**。

> 命名说明：目录名用 `05-` 是**框架要求**（`verify/api_coverage.py` 的包发现正则是
> `^(\d\d-|[ABD]0-)`，`E0-` 匹配不上 ⇒ 新包不会被门禁与铁则判据看到）。

## 三条纪律

1. **只接线不重写规则**：每个成员只调"就近所有者"的实现面（就近原则）；
2. **零可变全局状态**：唯一全局是 `const` 装配表（沿用 `A0` 的 `const` 表纪律）；
3. **不做句柄表**：`stfs_handle_t` 与核心上下文**同一化/透传**，故无需映射表。

## 未实现成员怎么表示（2026-12-09 起：**表内不留 `NULL`**）

未实现的成员一律指向**如实返回 `STFS_ERR_NOT_SUPPORTED`(-4) 的桩**，并且：

- 逐条登记在 `verify/api-coverage.md`：状态**仍是** `未具备`/`延后` —— **表里非 NULL ≠ 已实现**，
  棘轮基线只减不增；
- `test/test_assembly.c` 逐条**真的调一次**并逐行打印 rc（20 行，必须全是 `-4`；参数故意给坏值，
  桩若先判参就会回 `-20`，那条用例立刻红 —— "未实现" 与 "参数错" 不许混为一谈）；
- 装配后自检 `stfs_ea_table_gaps()`：表里只要有一个 `NULL`，`stfs_ea_table()` 返回 `NULL`、
  `stfs_query_interface()` 返回 `STFS_ERR_NOT_READY`（fail-closed，绝不交出会崩的表）；
- `stfs_query_interface` 对**高于/低于本库 minor 的请求**一律拒发（v1.8.0 起精确匹配）。

为什么不再用 `NULL`（issue #15）：`NULL` 表位对持表调用方就是 `0xC0000005` —— 实测调未装配的
`quota_get` **进程当场没了**（退出码 `-1073741819`），而调已装配的 `volume_query` 返回 0。
崩溃无法从现象反推（用户只看到"程序闪退"），且契约里最该出现的那个错误码根本走不到；
`-4` 是契约里的一等公民，调用方据此走降级路径。桩**不看任何参数**、**不做任何存储行为**。

## 当前状态

| 项 | 值 |
| :--- | :--- |
| 切片 | **E1 切片 1**：装配点 + 两支入口（`info` 为唯一已装配成员） |
| `build.py` | 六阶段全绿（C11 `-Werror` / 测试 / UEFI freestanding + 对侧平台 / 无分配无断言 / C11+C++17 双编译头） |
| 依赖 | `includes=[]`、`link_only=[]` ⇒ **不新增跨包边**（登记表 B 段与棘轮基线不动） |

### 配额（W3-7，2026-12-15）：两行由桩改为 40 的直接别名

`quota_get` / `quota_set` 的签名与 40 `stfs_meta_quota_get` / `stfs_meta_quota_set` 逐字一致，
故本层**零适配**（`assembly.c:2629-2630`），派发表 `STFS_OP_QUOTA_GET/SET` 两行 `STUB→WIRED`
（`assembly.c:3043-3044`）。实现与全部语义缺口在 `40-元数据引擎/quota.c` 头注释：
上限表在卷上下文**不落盘**、用量按主体表 `obj_clusters` 现场派生、`flags` bit0 = 硬限制
（越界 ⇒ `STFS_ERR_QUOTA_EXCEEDED`(-71)，缺省只记账不拦）。
判据：本包 `test/test_assembly.c` 的配额段（真挂载卷 `quota_set(limit=1024)` ⇒ 0、读回
`limit_bytes=1024`/`limit_inodes=7`；改前是 `-4`）+ `40-元数据引擎/test/test_main.c::test_quota_get_set`。
**产品路径消费者仍为 0**：驱动侧没有配额 FSCTL 分支（`windows-driver/` 0 命中）。

## B10 落地面桥（`footprint_sink.c`）

包 70 的脚印契约只规定「调用方注入一个 sink」，**不规定 sink 怎么写**；而包 50 的载荷链接
只认结构、不解释标签。把两者接起来的那一层必须是**同时认识两边**的层 —— 就是本包。

- `stfs_ea_footprint_wiring_init()`：把本包的 sink 装进调用方的
  `stfs_defrag_footprint_wiring_t`（尺寸不符 / `reserved0 != 0` ⇒ `INVALID_ARG` 且一字不写）；
- `stfs_ea_footprint_encode()` / `_decode()`：一条脚印 ↔ 一条载荷链接链（最多 6 个槽对），
  无损、可逆、零槽不落；
- 落地面本体：`journal == NULL` ⇒ `STFS_BLK_ERR_NOT_WIRED`；50 拒绝 ⇒ `STFS_BLK_ERR_SINK`
  ＋ 原始码留档。**这两种都不是"静默成功"**。

复跑：`python 05-API装配层/build.py` ⇒ 六阶段全绿，含
`OK  B10 脚印落地面桥（05）：编码/解码无损 + 零槽不落 + 调用真的穿到 50，用例 51 项全过`。

---

## W1B Step D1b（2026-12-31）：内核子表 ㉛ 两段式 file_write 六成员（568 → 616 B）

在 `ea_kernel_table_fill` 尾追加（`fs-api-design/stfs.h` 表尾、`windows-driver/ktbl_handshake.h` 可选单同步）：

- `file_write_prep_bytes(max_write_len)` → 40 `stfs_meta_file_write_prep_bytes`（token 字节数，0=不支持）；
- `file_write_prepare_begin(volume, opts, token, token_bytes, out)` → 40 begin（结果镜像逐字段搬成 `stfs_write_prepare_result_t`；
  `out->struct_size` 闸门 `< sizeof` ⇒ `STRUCT_SIZE_INVALID`）；
- `file_write_prepare_data(volume, token, opts)` / `file_write_commit(volume, token, out)` / `file_write_abort(volume, token)`
  → 40 同名 SPI 的薄包装（签名逐字一致）；
- `file_write_prep_info(out)` → 40 `stfs_meta_file_write_prep_info`（caps bits：1 overwrite / 2 append / 4 partial-tail /
  8 sparse(D1=0)；max_write_len=1 MiB、max_runs=64、token_bytes_hint）。H-262：`token_bytes_hint` 含 40 的 128KiB
  批量 staging（约 140KiB，≤ 驱动 262144 上限）；05 测试 token 缓冲/上限断言同步调到 256KiB；ktbl 成员/ABI 不变。

六个成员均为**可选**：老库任缺一个 ⇒ 驱动保持旧同步 `file_write`（`WritePrep=0` 等价），不拒绝。
旧 568 B 调用方容量只写前缀，568..615 不碰（`test_assembly.c` 用 0xAA 哨兵钉住）。

判据（`test/test_assembly.c` 新增 D1b 段，真挂载卷）：`sizeof(stfs_kernel_v1_t)==616`、六成员非 NULL、旧容量前缀不越界、
`prep_bytes`/`prep_info` 边界与 caps、`begin→data→commit` append（尾块 CoW）与 `begin→data→abort`/覆盖写逐字节读回、
`struct_size`/`token_bytes`/状态闸门错误码原样上浮。验证：`python 05-API装配层/build.py` 六阶段全绿；
`verify/ktbl_members.py` OK；`windows-driver/test/run_ktbl_handshake.py` OK；`verify/selftest_driver_group.py` 616 静态锚点 OK。

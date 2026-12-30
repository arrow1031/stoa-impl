# VERIFY-20-ZERO · 20 层「五零」核对

> 2026-11-11 | 核对人：agent `unit-zero` | 对象：`nxfs-impl-wt-rename/20-兼容层与安全路径/`
> 依据：`原始设计语言.txt:68`（定调）+ `设计意图抢救.txt:190-200`（五零条目）+ `StFS开发包/20-兼容层与安全路径/开发包.md:38-46`（落地规范）
> 本文件只报事实与 file:line；不改代码。所有"实测"均给命令与原始输出片段。

---

## 0. 结论摘要

| 零 | 定调口径是否成立 | 判据是否有牙 | 判定 |
| :--- | :--- | :--- | :--- |
| 零动态内存分配 | **核心 + UEFI 成立**；用户态包装**无法用现有判据证明**（间接分配不可见） | 有牙（对直接符号） | ⚠️ 核心 ✅ / 用户态包装 ⚠️ |
| 零阻塞（I/O 硬超时 100ms） | **逐 I/O 成立**；**单入口 wall-clock 不成立**（内核读最坏 ≈27 min）；Windows 取消路径**显式等待 5 s** | 无牙（无任何门禁覆盖 wall-clock） | ⚠️ **有违规点** |
| 零递归（迭代 + 深度上限 16） | 结构上成立（无自调用、全迭代）；但**深度闸门在生产路径不可达** | **无牙**（拆掉 4 处闸门，352/352 仍全绿，实测） | ⚠️ 成立但判据假绿 |
| 零断言 | **成立**（全层 0 处 assert/abort/trap/KeBugCheck/无限循环） | 有牙（字面 assert），但**覆盖面窄** | ✅ 成立 / 判据面窄 |
| 零复杂状态机 | 核心成立；平台层有**两处未登记的"状态"**（io_stuck 三态、static cached） | 无判据 | ⚠️ 登记缺陷 |

**一句话**：20 层没有"彻底崩溃"的路径（无断言、无分配器符号、无递归、无停机循环）——**定调「不许蓝屏」在这一层守住了**；但「五零」里的**零阻塞与零递归**只守住了"逐调用/逐 I/O"的字面，**没有一个判据能证明单入口不会长时间阻塞或深下探**；零动态分配在**用户态包装**上从"机器证明"退化成"人的断言"。共 **10 条违规/缺口**（§4），其中 **2 条功能面违规（V2/V4）**、**1 条假绿判据（V5）**。

---

## 1. 先找定义：「五零」的准确原文

**「五零」这个字面词在设计文档里没有定义段**——它只在两处作为**术语**被引用：

- `C:/Users/Arrow.SPUTNIK_ZAYCHIK/Desktop/设计意图抢救.txt:205`：「⚠️ M5：成品兼容层是否遵守"五零"原则？Windows 适配层后期补文件名/回收站/目录结构，可能引入了动态分配或复杂状态机，需核对是否破坏"绝不蓝屏"承诺。」
- `handoff-2026-11-11/DESIGN-VS-IMPL.md:43` / `:333`：把「20 层"五零"是铁律」列为 U11 未核项。

**其定义实体是「绝对安全路径（早期铁律）」五条** —— `设计意图抢救.txt:190-200`（§十四、兼容层（绝不蓝屏）／14.1）：

```
190 十四、兼容层（绝不蓝屏）
191 14.1 绝对安全路径（早期铁律）
192 零动态内存分配
194 零阻塞（I/O带硬超时100ms）
196 零递归（迭代+深度上限16层）
198 零断言
200 零复杂状态机
202 14.2 代码量估算
203 早期估算约 1300行，限制2000行内，可形式化验证。
```

定调原文（效力最高）`原始设计语言.txt:68`：

> 「兼容层不能彻底崩溃（不允许蓝屏警告），必须'无论在什么情况下它都能坚实的执行基础的操作'。」

**落地规范**（五条 → 具体做法）在 `StFS开发包/20-兼容层与安全路径/开发包.md:38-46`：

| 禁令 | 落地方式（原文摘） | 行号 |
| :--- | :--- | ---: |
| 零动态分配 | 所有缓冲区由调用方提供；**不链接分配器**（用 `-nostdlib` 类约束或静态检查保证） | :42 |
| 零阻塞 | 每次 I/O 带 `STFS_SAFEPATH_IO_TIMEOUT_MS`；超时即返回错误，**不等待** | :43 |
| 零递归 | 迭代实现 + 下探前校验深度 ≤ `STFS_SAFEPATH_MAX_DEPTH` | :44 |
| 零断言 | 无 `assert`；所有分支都有错误返回路径 | :45 |
| 零复杂状态机 | 状态存在调用方；**唯一例外见下节**（= `event_append`） | :46 |

另有 `StFS开发包/交接报告/20-兼容层与安全路径.md:100` 同口径复述。常量：`STFS_SAFEPATH_IO_TIMEOUT_MS = 100`、`STFS_SAFEPATH_MAX_DEPTH = 16`（`fs-api-design/stfs.h:208`、`:210`）。

> 结论：**定义找到了**，不必写"未找到"。「五零」= 上表五条；但在仓库文档里它的规范名是「五条禁令」，检索 `五零` 会漏。

---

## 2. 核对范围与方法

### 2.1 范围

`20-兼容层与安全路径/` 全部实现面，共 **3475 行**（`wc -l`）：

| 文件 | 行数 | 属五零哪一面 |
| :--- | ---: | :--- |
| `safepath.c` | 1223 | 七个入口 + 深度闸门 + 事件追加 |
| `safepath_crc32c.c` | 405 | 硬件/软件 CRC32C |
| `safepath_platform_user.c` | 711 | Windows/POSIX 包装（**静态分配、阻塞、状态机全在这**） |
| `safepath_platform_uefi.c` | 337 | 固件包装（**超时语义在这**） |
| `safepath.h` / `stfs_disk_layout.h` / `safepath_uefi_types.h` | 425 / 289 / 85 | 契约与编译期布局锁定 |

### 2.2 门禁实跑（本机，2026-11-11）

```
$ cd /f/Workspace/nxfs-impl-wt-rename && python 20-兼容层与安全路径/build.py --clean
...
==== 检查通过 352 项，失败 0 项 ====
  OK    全部测试通过
=== [4/6] UEFI freestanding + 对侧平台编译核验 ===   OK × 7
=== [5/6] 无动态分配 + 无断言 ===
  OK    4 个实现目标文件均未出现分配器符号
  OK    实现源码扫描为空（大小写敏感 assert）
=== [6/6] 头文件 C11 与 C++17 双编译 ===          OK × 2
================ 构建与验收结果 ================
  全部通过
$ echo $?   # 0
```

### 2.3 反向自检（红线 4）：在**副本**上拆实现，仓库未动

仓库 `20-兼容层与安全路径/` 全程 `git status` 干净（`git status --porcelain -- 20-兼容层与安全路径` 为空）。探针在 `%TEMP%\p20probe` 的整树副本上做，跑完删除。

| 探针 | 做法 | 期望 | 实测 |
| :--- | :--- | :--- | :--- |
| **A** 分配器门禁 | 副本 `safepath.c` 加 `extern void *malloc(size_t); void *stfs_sp_zero_probe_alloc(size_t n){return malloc(n);}` | 阶段 5 FAIL | **FAIL** `含分配器符号 malloc：safepath.c`（**有牙**） |
| **B** 断言门禁 | 副本 `safepath.c` 加可编译的 `assert(0)` | 阶段 5 FAIL | **FAIL** `源码含 assert: safepath.c:1057; safepath.c:1058`（**有牙**） |
| **C** 零递归/深度判据 | 副本 `safepath.c` 把 **4 处** `stfs_sp_check_depth(...)` 全改成 `rc = STFS_OK;` | 应有用例红 | **352 项检查 / 0 失败，全部通过**（**无牙** — AC-20.6 不覆盖任何下探点） |

---

## 3. 逐条核对

### 3.1 零动态内存分配 —— 核心 ✅ / 用户态 ⚠️

**核心（`safepath.c`、`safepath_crc32c.c`、`safepath_platform_uefi.c`）：成立。**

- 全部缓冲是**定长局部数组**，无一处 VLA、无 `alloca`：
  `safepath.c:398`（`sec[512]`，事件追加）、`:736`（`sec[512]`，总账）、`:851`（`sec[512]`，引导表）；
  `safepath_platform_uefi.c:140`（`blk[4096]`，4Kn 跨块中转）；
  `safepath_platform_user.c:269`（`probe[512]`）、`:375`（`wpath[1024]`）、`:332`（`final[1024]`）。
- `.c/.h` 全文 `malloc|calloc|realloc|free|strdup|alloca|HeapAlloc|VirtualAlloc|ExAllocatePool*` **0 处**（测试文件除外：`test/test_main.c:845`、`test/test_device.c:161`，测试可分配，不属交付面）。
- 阶段 5 符号扫描实测 OK（§2.2）；探针 A 证明该门禁**对直接符号有牙**。
- 固件侧**结构上**可成立：`build.py:62` 的 `uefi_sources` 只含核心 + CRC + UEFI 包装，不含 `platform_user.c`；该三源通过「未包含系统头」前置检查（阶段 4）。

**用户态包装（`safepath_platform_user.c`）：判据不能证明，属 V1。**

- `:39` `#include <stdio.h>`；`:195` 在"传输大小自适应"错误路径上 `fprintf(stderr, ...)`。
  C 库流在首次实际输出时通常要为该流建立缓冲区（UCRT/glibc 均如此，属实现定义）——**这一步的分配在 CRT 内部，不经本文件的符号**。
  故 `README.md:285`「整包不出现堆分配入口」与 `safepath_platform_user.c:21-23` 的自述，严格说只证明了"**本文件不直接引用分配器符号**"。
- 门禁（`verify/stfs_pkg.py:818`）只扫 4 个名字：`malloc/calloc/realloc/operator new`；`free`、`strdup`、`HeapAlloc`、`VirtualAlloc`、`ExAllocatePool*`、`LocalAlloc` **不在名单**。
- 代码自己知道这件事：`safepath_platform_user.c:37-39` 注明「R3: ... stdio is legal」——但**既没进「待授权降级面」台账，也没在白名单里写清为什么 stdio 可接受**（见 V1）。

### 3.2 零阻塞（I/O 带硬超时 100ms）—— ⚠️ 有违规点（V2/V3/V4）

**逐 I/O 成立**：核心每一次介质访问都带 `timeout_ms`（`safepath.c:359`、`:493`、`:569/585`、`:653`、`:965`），`timeout_ms == 0` 解析为 `ctx->io_timeout_ms`（`:293-301`，不是"不超时"）。

**三种宿主的真实语义**（`README.md:255-261`，与代码一致）：

| 宿主 | 硬性超时 | 证据 |
| :--- | :--- | :--- |
| Windows | ✅ 真到点必返 | `safepath_platform_user.c:203` `GetOverlappedResultEx(..., timeout_ms, FALSE)` + `:211` `CancelIoEx` |
| POSIX | ⚠ 尽力而为 | `:528-553` `poll` 期限 + `pread`；常规文件无法抢占 |
| UEFI | ⚠ 事后检测 | `safepath_platform_uefi.c:163-175` SetTimer → `:223-227` CheckEvent 判 `timed_out` |

留痕情况：UEFI 一条**已登记**（`StFS开发包/交接报告/20清单.txt:39` D8 + `20-兼容层与安全路径.md:104`）；POSIX 一条只在 `README.md:260` 表里，**未进「待授权降级面」表**（该表 `交接报告/待授权降级面-扫描.md:150` 的 H2 只登记了 discard 空操作）。

但「超时即返回错误，**不等待**」（`开发包.md:43`）与"单入口不超 100ms"两处**不成立**，见 V2/V4。

### 3.3 零递归（迭代 + 深度上限 16）—— ⚠️ 成立但判据假绿（V5）

**结构上成立**：`safepath.c` 全部下探是 `while/for` 迭代（事件区扫描 `:450-475`、内核分块读 `:957-976`、总账降级 `:779`、引导表副本 `:881`），**无任何函数自调用/互调用环**；`platform_uefi/platform_user` 同理。全层 `while(1)` / `for(;;)` **0 处**。

**但**：

1. **闸门不可达**：`stfs_sp_validate_ctx` 强制 `ctx->max_depth != 16 ⇒ INVALID_ARG`（`safepath.c:86-89`），而四处置信闸门只传 **1 或 2**（`:430`、`:779`、`:881`、`:944`）⇒ `SAFEPATH_DEPTH_EXCEEDED` **在生产路径永不可能触发**，是形式化留白。
2. **判据只测函数本身**：`test/test_main.c:362-368` 直接调 `stfs_sp_check_depth(&ctx, 17)`，没有任何用例经 vtable 入口触发深度拒绝；**探针 C 实测把 4 处闸门全拆掉，352/352 仍全绿**。
3. `README.md:241-246` 对此是**诚实的**（「包内不存在能构造 17 层的结构，本包也不发明这种结构」）——诚实，但意味着「深度上限」在这一层是**无对象的判据**。
4. **物理调用链不受闸门约束**：`stfs_sp_offset_attach`（`:1147`）可以包在另一个包装上（`inner` 只过 `stfs_sp_device_validate`，不排除包装），`stfs_sp_offset_io`（`:1065`）**没有 ctx、不调 check_depth**。叠 N 层包装 ⇒ 一次读 = N 层函数帧，**深度上限对它不生效**。现状无生产叠套（三个调用点各包一次：`tools/d0_mkfs.c:339`、`tools/stfs_use.c:1753`、`tools/vm/uefi_probe.c:592`）⇒ 潜在风险，非现网缺陷。

### 3.4 零断言 —— ✅ 成立（判据面窄，V6）

**事实成立**：`20-兼容层与安全路径/{*.c,*.h}` 全文
`abort|__builtin_trap|__debugbreak|KeBugCheck*|RtlAssert|panic|exit|_Exit` —— **0 处**；
`assert(` 小写形态 **0 处**；无限循环 **0 处**。

编译期 `STFS_STATIC_ASSERT`（`stfs_disk_layout.h:80,250-282`、`safepath_platform_uefi.c:48-109`，宏定义在 `fs-api-design/stfs.h:79-88`）**不产生运行期停机**，不属于「零断言」所指（后者是"不许崩"），不判违规。

判据（`verify/stfs_pkg.py:842-857`）在**剥离 C 注释后**做**大小写敏感**的 `"assert" in line` 字面扫描 ⇒ 能抓到 `assert(`，**抓不到** `abort()`/`__builtin_trap()`/`__builtin_unreachable()`/`KeBugCheckEx`；头文件里的宏体也不在符号扫描面内。当前事实干净，但**下一次有人加 `abort()` 不会被拦**（V6）。

### 3.5 零复杂状态机 —— 核心 ✅ / 平台层 ⚠️（V7）

- 核心：七个入口每次调用独立，状态全在 `ctx`（调用方内存）；唯一例外 `event_append` 与 `开发包.md:82-98` 登记一致（"状态"在盘上事件区，内存侧仍无状态）。
- 平台层有**两处**"跨调用行为随历史改变"，均**未登记**（`开发包.md:46` 只登记了 event_append）：
  1. `safepath_platform_user.c:263-290` `io_stuck` 三态机：取消失败 ⇒ `io_stuck=1`（`:216`）⇒ 此后每次 I/O 先做 1 扇区探测（`:278-289`）⇒ 探测成功才清 0（`:289`）。
  2. `safepath_crc32c.c:155` `static int cached = -1;` 模块级可变缓存（幂等探测，注释已说明"竞态最坏重复探测一次"）。
- 二者都**在调用方上下文里**（合规字面），但它们是"**唯一例外之外的例外**"。要不要算违规，属**语义裁定**，不是我能定的——本报告只指出：**规范文本与代码事实不一致**。

---

## 4. 违规点清单

> 定级：**A=功能面违规（会实际破坏承诺）**；**B=判据假绿/无牙**；**C=文档与实现不一致**；**D=登记/归属缺口**。

| ID | 违反哪一零 | file:line | 事实 | 影响 | 级别 |
| :--- | :--- | :--- | :--- | :--- | :---: |
| **V1** | 零动态分配 | `safepath_platform_user.c:39`（`#include <stdio.h>`）、`:195`（错误路径 `fprintf`）；门禁 `verify/stfs_pkg.py:818` | 安全路径的 Windows 后端在 I/O 错误自适应路径上调用 stdio；门禁只扫 4 个符号名，**间接分配不可见** | 「零动态分配」在用户态从"机器证明"退化为"人的断言"；`README.md:285` 的"整包不出现堆分配入口"表述过强 | C/D |
| **V2** | 零阻塞（"超时即返回，**不等待**"） | `safepath_platform_user.c:211-219`：`CancelIoEx` 后 `WaitForSingleObject(ov_event, 5000)` | 单次扇区 I/O 最坏 **100 ms + 5000 ms**；`开发包.md:43` 明文"不等待" | 挂死设备上一次调用最长 5.1 s；堆叠到 `kernel_read`（V4）会相乘 | **A** |
| **V3** | 零阻塞（无上界分支） | `safepath_platform_user.c:222` `GetOverlappedResult(h, ov, &got2, TRUE)` | `bWait=TRUE` = INFINITE；仅当 `uc->ov_event == NULL` 可达。`stfs_sp_user_open` 在 `CreateEventA` 失败时返回错误（`:426-430`）⇒ 正常路径不可达，但 `stfs_sp_user_ctx_t` 是公开结构（`safepath.h:207`），宿主自建 ctx 可绕过 | 存在一条**无超时上界**的返回路径；与"零阻塞"直接冲突 | B（潜） |
| **V4** | 零阻塞（"不阻塞超过 100ms + 一次重试"，`开发包.md:155` AC-20.2） | `safepath.c:957-976`（内核读按 64 KiB 循环 × ≤1 GiB，`stfs_disk_layout.h:164`）；`safepath.c:450-475`（事件扫描 ≤ 256+64 次单扇区读）；`safepath_platform_user.c:165-237`（再按 max_xfer ≤64 KiB 分块、每块一次 timeout） | **单入口 wall clock 无 100ms 上界**：`kernel_read` 最坏 ⌈1 GiB / 64 KiB⌉ = **16384 次**后端读 × 100 ms ≈ **27.3 min**；`event_append` 最坏 320 × 100 ms = **32 s**，且它在 `sector_write` 的快速重试补充登记里（`:611`）⇒ 一次写最坏 ≈ 2×100 ms + 32 s | 定调口径（逐 I/O）守住了，**AC-20.2 的口径没守住**；此差无任何门禁、无用例覆盖 | **A** |
| **V5** | 零递归（深度上限 16） | 闸门调用点 `safepath.c:430/779/881/944`；判据 `test/test_main.c:362-368`；不可达证明 `safepath.c:86-89` | 4 处闸门可全拆而 **352/352 全绿**（探针 C 实测）；闸门只传 1/2 而 `max_depth` 被强制 =16 ⇒ `DEPTH_EXCEEDED` 生产不可达；`offset` 包装链不受任何深度闸门约束（`safepath.c:1065`） | 「深度上限」在 20 层**没有对象**，判据无法失败 ⇒ 属"判据过去但没证明什么"（红线 4 形状） | **B** |
| **V6** | 零断言（判据面） | `verify/stfs_pkg.py:842-857` | 只认字面 `assert`（大小写敏感、剥注释）；`abort`/`__builtin_trap`/`__builtin_unreachable`/`KeBugCheckEx` 不被覆盖 | 当前事实干净；**下一次新增崩溃原语不会被拦** | B |
| **V7** | 零复杂状态机（登记） | `safepath_platform_user.c:216/263-290`（`io_stuck` 三态 + 恢复探针）、`safepath_crc32c.c:155`（`static cached`） | 两处运行期状态，均不在 `开发包.md:46/§2` 登记的"唯一例外"里 | 规范与实现不一致；第三方按文档审计会得出"无状态"的错误结论 | C/D |
| **V8** | （红线段：代码与文档同提交） | 文档 `README.md:285`、`safepath_platform_user.c:21-23` **vs** 实现 `safepath_platform_user.c:426`（`CreateEventA`）、`:175`（`ov->hEvent`）、`:274`（`ResetEvent`）、`:213`（`WaitForSingleObject`） | 文档说"超时不用内核事件对象（GetOverlappedResultEx 直接等文件句柄）"，实现**建了内核事件对象并拿它做等待/复位** | 文案在骗人；恰好骗的是"零依赖/零分配"这条判据的读者 | C |
| **V9** | （门禁归属文案） | `StFS开发包/交接报告/20-兼容层与安全路径.md:101`：「前两条由 CI 阶段 5 机械强制」（前两条 = 零动态分配 / 零阻塞） | 阶段 5 实际是「无动态分配 + **无断言**」（`verify/stfs_pkg.py:817`）；**零阻塞无任何门禁** | 读者会以为 100ms 超时有机器约束——没有 | C |
| **V10** | （M5 落点） | `windows-driver/stfs_win.c`（10151 行，**30 处** `ExAllocatePoolWithTag`：`:917,:1382,:1385,:1461,:1634,:2048,:2109,:2420,:2540,:2958,:2996-3010,:3515,:3517,:3730,:4266,:4728,:5256,:6376,:6623,:6745,:7900,:9056,:9417,:9418`） | M5 所指「Windows 适配层后期补文件名/回收站/目录结构」的**代码在这个驱动里，不在 20 层**（`开发包.md:179`：安全路径不做路径解析） | M5 的担忧在 20 层**不成立**；在该驱动面**有实物**。是否算"破坏五零"须按归属裁定（驱动 ≠ 兼容层/安全路径） | D |

---

## 5. 反向自检台账（红线 4）

| 判据 | 实现处 | 反向自检 | 结论 |
| :--- | :--- | :--- | :--- |
| AC-20.10 零分配 | `verify/stfs_pkg.py:817-832` | 无自动化；**本报告探针 A** | ✅ 对直接符号有牙 |
| AC-20.11 零断言 | `verify/stfs_pkg.py:834-857` | 无自动化；**本报告探针 B** | ✅ 对 `assert` 有牙（面窄，V6） |
| AC-20.6 零递归/深度 | `test/test_main.c:354-368` | 无自动化；**本报告探针 C** | ❌ **无牙**（拆 4 处闸门仍全绿） |
| 零阻塞 | 无门禁；`mutate.py` 有 1 条「读超时不再报错」（`mutate.py:56-59`） | 该变异只能证"超时→报错"有牙 | ❌ **单入口 wall-clock 无任何判据** |
| 零复杂状态机 | 无 | 无 | ❌ 无判据 |

补充事实：`mutate.py` 共 **4 条**变异（`:47-59`：越界检查、扇区上限、CRC 异或、读超时），**没有一条覆盖五零中的任何一条**；阶段 0 的 `--self-test`（`build.py:169-212`）只自证"规范常量锁定"检测器有牙，不涉及分配/断言门禁。

---

## 6. 边界与未核（不假装已核）

1. **M5 的真正落点不在 20 层**：20 层只到"扇区/总账/引导表/内核文件"，文件名、回收站、目录结构属 `windows-driver/`（A0）与 40/80。本报告只在 `windows-driver/` 上做了**关键词普查**（见 V10 的 30 处），**没有**做完整五零核对（递归深度、状态机、断言面都未审）。
2. **`verify/run_all.py` 全仓验收未跑**（只跑了包内 `build.py` 六阶段）——全仓门禁结论以 Lead 的为准。
3. **Windows 后端未在真盘上复测**：V2/V4 的 wall-clock 数字是**按代码路径与常量推算的上界**，不是实测耗时。
4. **`fprintf` 是否真的分配**：属 CRT 实现细节，本报告**没有**做 malloc 计数插桩（副本里可以挂钩，但那是另一个判据，不在本次范围）。结论只到"现判据无法证明它不分配"。
5. `windows-driver/stfs_win.c` 当前工作树**被别的流修改中**（`git status` 显示 `M`），V10 的行号取自**当前工作树**，随该流提交可能移位。

---

## 7. 复现命令

```bash
cd /f/Workspace/nxfs-impl-wt-rename

# ① 全量门禁（352 项，含五零中的分配/断言两条）
python 20-兼容层与安全路径/build.py --clean

# ② 规范常量锁定自检（阶段 0）
python 20-兼容层与安全路径/build.py --self-test

# ③ 五零关键词普查（零 = 应无输出）
grep -rnE '\b(malloc|calloc|realloc|free|alloca|HeapAlloc|VirtualAlloc|ExAllocatePool[A-Za-z]*)\b' \
     --include='*.c' --include='*.h' 20-兼容层与安全路径 | grep -v '/test/'
grep -rnE '\b(abort|__builtin_trap|__debugbreak|KeBugCheck[A-Za-z]*|RtlAssert|panic)\s*\(' \
     --include='*.c' --include='*.h' 20-兼容层与安全路径
grep -rnE 'while\s*\(\s*1\s*\)|for\s*\(\s*;\s*;\s*\)' --include='*.c' 20-兼容层与安全路径

# ④ 反向自检 C（判据假绿）：副本上拆 4 处深度闸门，测试仍应全绿
#    详见本报告 §2.3；做法：把 safepath.c 里 'rc = stfs_sp_check_depth(ctx, 1);'
#    与 'rc = stfs_sp_check_depth(ctx, 2);' 全替换为 'rc = STFS_OK;' 后重跑 build.py
```

---

## 8. 一句话给下游

**20 层守住的是「不崩」**（零断言成立、零分配在固件面成立、零递归结构成立），
**没守住的是「不卡」和「可证」**：`V2/V4` 是功能面的阻塞上界缺失（Windows 取消路径显式等 5 s；单入口 wall clock 最坏 27 min），
`V5` 是深度上限判据**无对象且无牙**（拆掉实现仍全绿）。
按红线 2，`V2`/`V4` 要么改造、要么按「授权降级」正式登记进 `交接报告/待授权降级面-扫描.md`——现在是**只在代码注释里**。

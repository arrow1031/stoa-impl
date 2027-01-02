# A0-Windows集成层 · README

**状态**：批 **A0-A**（Win32 ↔ StFS 纯映射层）、批 **A0-B**（适配层骨架 + WTF-8 编解码 +
大小写能力协商）与批 **A0-C**（`AC-A0.11` 的**机械判据**：适配层无自有缓存）均已落地并通过门禁；
门禁窗口仍为 `AC-A0.2`~`AC-A0.5`（**A0-A 90 项 / 0**），A0-B 的四条与 A0-C 的一条在
**窗口外单独登记**（`AC-A0.9` / `AC-A0.12` / `AC-A0.11` 已具备；`AC-A0.6` / `AC-A0.7`
**各只具备一半**）—— 实测 **85 项 / 0**，合计 **175 项 / 0 失败**（另加阶段 0 的机械判据）；
其余条目见 §4「未具备清单」。

本包是 StFS 的 **Windows 集成层**：把 Windows 的请求（`CreateFile` / `ReadFile` / `FindFirstFile` …）
翻译成 `80` 的统一信封，把结果翻译回 Windows。它是**薄适配层**，**不做任何文件系统逻辑**。

**许可证边界（本包最容易踩的合规坑）**：WinFsp（GPLv3 + FLOSS 例外 / 商业）与 Dokany（LGPL）都
**不得静态链接进闭源核心**——核心与适配层之间必须是**进程边界（IPC）**，不是链接边界。

**本批只做"不需要 Windows SDK、不需要驱动、不需要真实挂载"的那一半**：纯映射函数。
它们全部是**无状态纯函数** ⇒ 可在没有 Windows SDK 的机器上编译与验收（这正是本批可机器验收的前提）。


## 0. 2026-11-11 起：本包成了**内核驱动的 Windows 语义权威实现**

**先说事实**：本包的 12 个公开符号，**在本仓非测试代码里长期零消费者**（`T19-CORRECTION` #42-47 的六条即此）。
原因是架构分叉：本包是**用户态**适配层骨架（`stfs_winmap.h:13` 明写"进程边界"），
而产品走的是**内核 FSD**（`windows-driver/`）——同一个"Windows 集成"职责的两条平行实现。

**2026-11-11 的处置（CEMENT-FLOW 铁律 1/8）**：不把本包当驱动的"上游"焊死，而是
**把本包的纯函数当作 Windows 语义的唯一权威实现，让内核驱动直接调用**：

| 本包符号 | 驱动里的旧重复实现（已删） | 现在 |
| :--- | :--- | :--- |
| `stfs_win_is_reserved_name` | 驱动原来**没有**这道闸（`CON`/`NUL.txt` 可被创建） | **2026-12-16 起判据归库**（40 的 `np_check_policy`，清单只有一份）：本包只做「路径→叶名 + 去尾空格与点」预处理后**问库**（`meta.h` 的 `stfs_meta_check_name_ex`）。驱动 CREATE 侧的自带判据已删（库的建名入口就拒）；RENAME 侧保留一次 fail-fast 调用（同判据、不复制表） |
| `stfs_win_path_to_stfs_inplace`（**本批新增**） | 驱动两处就地循环 `if (p[i]=='\\') p[i]='/'` | `stfs_win.c:8634`、`:9811` 调本包 |
| `stfs_win_map_share_flags` | 驱动自持一份位规则（`StfsWinOpenShareValid` / `StfsWinOpenReqFill`） | 驱动 `:967-1005` 调本包（共享**矩阵**仍留驱动 —— 那是 Windows 语义，本包没有） |

**允许 / 禁止（驱动侧纪律，写进 `windows-driver/README.md §0c`）**
- 允许：本包的**纯函数**（无 OS 头、不分配、无文件作用域可变对象 ⇒ 可编进内核 `.sys`）。
- 禁止：本包的 **IPC 取表面**（`stfs_win_ipc_attach*`）—— 那是进程边界形态，内核里没有对端；
  `adapter.c` 也因此**不进内核构建**（`drvbuild.py` 的 `[1b]` 只编 `path_win.c` + `semantics.c`）。

**仍然是"未接线"的两条**（诚实标注，别当成已具备）：
- `stfs_win_map_open_flags`：**层不匹配，不可直接接**。它吃 **Win32** `dwCreationDisposition`（1..5，
  `stfs_winmap.h:41-45`），而内核驱动看到的是 **NT** `CreateDisposition`（`FILE_OPEN=1`…`FILE_OVERWRITE_IF=5`）
  —— **值域冲突**（`FILE_OPEN=1` 会被当成 `CREATE_NEW=1`）。要接必须先补一个 NT 层入口（已作为 API 需求 R10 上报）。
- `stfs_win_map_ntfs_attrs`：**判定不接**。它是恒等赋值，接过去零行为差；真正的权威在 40 层属性区。

## 1. 文件清单

| 文件 | 职责 |
| :--- | :--- |
| `stfs_winmap.h` | **212 / 183 行**。公开头：Win32 ABI 常量（**镜像自 Windows SDK**）、三个映射入口、保留名判定（A0-A）；**适配层骨架**（`stfs_win_core_ops_t` / `stfs_win_core_t` + 遍历一步 + flush）、**大小写能力协商**、**WTF-8 编解码与路径转换**（A0-B）。 |
| `semantics.c` | **103 / 89 行**。打开语义 / 共享语义 / `ntfs_attrs` 裸透传（`AC-A0.2` / `.3` / `.4`）。 |
| `path_win.c` | **301 / 272 行**。Windows 保留设备名拦截（`AC-A0.5`）＋ **WTF-8 编解码**（`AC-A0.6` 的**编解码半**）＋ **路径分隔符转换**（`\` → `/`，**不做** `..` 解析）。 |
| `adapter.c` | **78 / 68 行**（A0-B 新增）。适配层骨架：核心操作表**由调用方注入**；遍历一步（游标在调用方，`AC-A0.9`）、flush（`AC-A0.12`）、大小写能力协商（`AC-A0.7` 适配层半）。**零自有状态、零缓存**。 |
| `test/test_winmap.c` | **298 / 240 行**。证据用例（全包唯一 `main`）：正例 + 能红的负对照，逐条打印 `AC-A0.x` 标记；`main` 末尾调用 A0-B 入口并并入总汇总。 |
| `test/test_adapter.c` | **440 / 380 行**（A0-B 新增）。A0-B 证据用例（**不带 `main`**，导出 `stfs_run_adapter_tests()`）：核心侧用**记录桩**，每条 AC 一正例 + 一负对照。 |
| `test/static_checks.py` | **139 / 111 行**（A0-C 新增）。**机械判据器具**（`AC-A0.11`）：直接 import `build.py` 阶段 0 的检测器（**规则只有一处实现点**），在**真实交付物的副本**上注入违规来取证"判据能红"，并证明注释里的缓存词与 `const` 常量表**不被误伤**；打印 `[A0-AC-A0.11]` 标记。 |
| `build.py` | **409 / 382 行**。构建适配器（窗口 `[2,5]`；不扩窗的理由见 §2b）＋ **阶段 0**：适配层**无自有缓存**的两条机械规则、`const` 常量表豁免、检测器**坏样本必须红**的自检、`--cache-check` / `--self-test` 两个只读入口（`AC-A0.11`）。 |
| `verify_freeze.py` | 冻结前机械核验（与 `build.py` 共用同一份 `SPEC`）。 |

## 2. AC 覆盖表（门禁窗口 `[2,5]`；批 A0-B 的四条见 §2b 窗口外登记）

| AC | 覆盖 | 关键断言（含"**为什么会红**"） |
| :--- | :--- | :--- |
| `AC-A0.2` | [x] | **六种 `CreateFile` 组合**：`OPEN_EXISTING`→`NONE`、`OPEN_ALWAYS`→`CREATE`、`CREATE_ALWAYS`→`CREATE\|TRUNCATE`、`CREATE_NEW`→`CREATE\|EXCLUSIVE`、`TRUNCATE_EXISTING`→`TRUNCATE`、目录打开→`\|DIRECTORY`；未知 disposition 拒绝。用例 `test_winmap.c::test_ac_a0_2_open_flags()`。**为什么会红**：负对照 `test_ac_a0_2_neg_bit_collision()` 先断言 `STFS_FILE_FLAG_CREATE == STFS_FILE_FLAG_DIRECTORY`（**同一个 bit0**，stfs.h 既有约定），再断言"**创建 + 目录**"（`CREATE_ALWAYS`/`OPEN_ALWAYS`/`CREATE_NEW` + 目录）**必须被拒绝**——朴素实现会把 `DIRECTORY` OR 上去，得到 `CREATE\|TRUNCATE` 而**静默丢掉"目录"语义**（用例同时把那个朴素结果算出来展示它是错的），于是对撞报红。 |
| `AC-A0.3` | [x] | **`FILE_SHARE_*` 四值一一对应**：`0`→`NONE`、`READ`→`STFS_SHARE_READ`、`WRITE`→`STFS_SHARE_WRITE`、`DELETE`→`STFS_SHARE_DELETE`、三者全置→`STFS_SHARE_ALL`（**必须是 7**）。用例 `test_ac_a0_3_share_flags()`。**为什么会红**：负对照 `test_ac_a0_3_neg_unknown_bits()` 断言**未知位 0x08 必须被拒绝**（返回 `STFS_ERR_INVALID_ARG` 且不改动输出），而"透传实现"会原样返回 `0x08`；用例另钉住四个值**两两不同**（否则"一一对应"无从检验）。 |
| `AC-A0.4` | [x] | **`ntfs_attrs` 裸透传**：`0`/`HIDDEN(0x2)`/`ARCHIVE(0x20)`/`DIRECTORY(0x10)`/`0x200`/`0xFFFF`/`0xFFFFFFFF` **往返逐位不变**。用例 `test_ac_a0_4_attrs_passthrough()`。**为什么会红**：负对照 `test_ac_a0_4_neg_translator()` 把"做解释/掩码的实现"结论内联算出来——掩码实现会把 `0xFFFFFFFF` 变成 `0x000000FF`，重解释实现会把 `HIDDEN` 折成别的位；两条断言与实测**不同**即证明它们真的在检验"裸透传"。 |
| `AC-A0.5` | [x] | **保留设备名拦截（含带扩展名形式）**：`CON`/`PRN`/`AUX`/`NUL`/`COM1`~`COM9`/`LPT1`~`LPT9`，**含** `NUL.txt`、`nul.txt.bak`、`com1.dat`、`C:\dir\NUL.txt`、`NUL `、`NUL.`；**不误拦** `NULL`/`COM0`/`COM10`/`CONSOLE`/`PRN1`/`LPT0`/`NULX.txt`。用例 `test_ac_a0_5_reserved_names()`。**为什么会红**：负对照 `test_ac_a0_5_neg_naive_matchers()` 指出两种朴素实现各自会错在哪——**"只看整个名字"会漏掉 `NUL.txt`**（Windows 取**第一个点之前**的主名判设备），**"前缀匹配"会误拦 `NULL`/`COM10`/`CONSOLE`**。两条方向相反的断言使朴素实现无法同时通过。 |

## 2b. 窗口外单独登记（批 A0-B 四条 + 批 A0-C 一条，**不进窗口**）

> 为什么不进窗口：区间 `[ac_first, ac_last]` 要求**逐条**打勾（防"挑着标"）。
> `AC-A0.6` 在开发包《完成判据》里被明写『**必须真机验证，不能只靠单元测试**』
> ⇒ 本批只交付**编解码半**，**整条未具备**；`AC-A0.7` 的『卷侧真的两者兼备』半属**核心**
> ⇒ 本批只做**适配层半**。而 `.6` 正好夹在 `.5` 与 `.7` 之间 ⇒ 把 `ac_last` 推到 7 就是**假标记**。
> 故四条一律**窗口外单独登记**（与包 `80` 批 80-B、包 `90` 批 90-B 同一处理方式）。

| AC | 状态 | 关键断言 / 为什么未进窗口 |
| :--- | :--- | :--- |
| `AC-A0.9` | [x]（窗口外） | **目录遍历不在适配层保存隐式状态**：`stfs_win_enum_step()` 把**调用方持有**的游标**原样透传**给核心，适配层既不解释也不保存。用例 `test_adapter.c::test_ac_a0_9_cursor_in_caller()` 用**记录桩**证明：(a) 游标**同一地址**透传、未被复制或推进；(b) 中断后按已保存游标续作，序列与不中断**逐步一致**；(c) 卷句柄 / `filter` / `max_entries` / 条目缓冲全部正确转译。**负对照**：『有隐式状态』的实现（把已走到的位置记在自己身上）在收到**陈旧**游标时会从内部计数继续（给 3），无状态实现严格按传入游标走（给 1）。 |
| `AC-A0.12` | [x]（窗口外） | **`FlushFileBuffers` → `volume_flush(sync = 1)`**：`stfs_win_flush()` 恒传 `1`。用例 `test_adapter.c::test_ac_a0_12_flush()` 用记录桩断言**恰好调用一次**、`sync == 1`、卷句柄透传；`core = NULL` ⇒ `-20`，`ops` 未注入 ⇒ `STFS_ERR_NOT_READY` 且**不调用核心**。**负对照**：`FlushFileBuffers` 本身没有 `sync` 参数 ⇒ 想当然传 `0` 的实现会退化成"只刷缓存"（用户以为已落盘）。 |
| `AC-A0.6` | **部分**（编解码半已证） | **含未配对代理对的文件名可完整往返**。编解码半：`stfs_win_utf16_to_wtf8()` / `stfs_win_wtf8_to_utf16()` 对『ASCII + 2 字节码位 + **未配对高代理** + 隔断 + **未配对低代理** + 合法代理对』的样本**逐单元往返恒等**；孤立高代理 `0xD83D` 编成 `ED A0 BD`（**不是** `EF BF BD`）。**负对照**：严格 UTF-8 会替换成 U+FFFD ⇒ 断言我们的字节**不是**替换字符。另钉住截断 / 过长编码 / `0xC0` / `0xF5+` / 超 `U+10FFFF` 一律 `-20`，缓冲不足 ⇒ `-24` 且**先算长度、后编码**（不留半截输出）。**真机半未具备**：开发包《完成判据》要求**真机验证**。 |
| `AC-A0.7` | **部分**（适配层半已证） | **不区分大小写查找 + 保留原始大小写同时成立**。适配层半：`stfs_win_case_caps_missing()` / `stfs_win_require_case_caps()` 要求**两个能力位同时具备**（`STFS_CAP_CASE_INSENSITIVE` + `STFS_CAP_CASE_PRESERVING`），**缺一即 `STFS_ERR_NOT_SUPPORTED`**（**不得降级挂载**）。用例 `test_adapter.c::test_ac_a0_7_case_caps()`。**负对照**：『只做不区分大小写』的实现（开发包 §4 明说会丢原名）会放行 ⇒ 规格要求必须拒。**卷侧半**（目录索引真的两者兼备）归**核心**——**D5（2026-12-31）已在核心落地**：Unicode 15.0.0 Simple Case Folding（1454 条 C+S），`STFS_CAP_CASE_INSENSITIVE`=1 且 `CASE_PRESERVING`=1（`verify/capability_bits.py` PASS；旧盘 name_hash 不变），见 docs/CASE_INSENSITIVE-UNICODE-2026-12-31.md。 |
| `AC-A0.11` | [x]（窗口外） | **适配层不新建元数据缓存**（开发包验证方式：代码审查 + 计数 ⇒ 本批把它变成**机器能查的两条规则**）。规则 1（结构）：实现源与公开头在**文件作用域**不得有**可变对象**（`const` 常量表豁免——`path_win.c` 的 `k_reserved[]` 就是）；规则 2（词汇）：**去注释后**的代码里不得出现缓存词（`cache` / `缓存`）。检测器 = `build.py::check_no_own_cache()`（**规则的唯一实现点**），随 `stage 0` 每次构建先跑；带负对照的完整取证器具 = `test/static_checks.py`（**6 项**：S1 真实交付物、S2/S3/S5 三条负对照必须红、S4 防误伤）。**负对照（在真实交付物的副本上跑，两条都真的红了）**：注入 `static uint32_t g_win_meta_hits;` ⇒ `FAIL adapter.c:79 文件作用域可变对象`（rc=1）；注入 `typedef struct { uint32_t n; } stfs_win_cache_t;` ⇒ `FAIL stfs_winmap.h:213 代码中出现缓存词 cache`（rc=1）；还原后复跑 **PASS**。检测器自身另有 **9 例合成违规自检**（含"注释里的 cache 不误伤""字符串字面量里的 `//` 不会吃掉后续代码"两条防假绿/防误伤用例）。 |

## 3. 本批关键口径

1. **不 `#include <windows.h>`**：Win32 常量在 `stfs_winmap.h` 内**镜像自 Windows SDK**（标注了出处），
   理由是①平台中立纯逻辑必须能在没有 SDK 的机器上编译验收；②许可证/边界纪律不把 Windows 头带进核心侧。
2. **"创建 + 目录"必须拒绝**：`STFS_FILE_FLAG_CREATE` 与 `STFS_FILE_FLAG_DIRECTORY` **共用 bit0**，
   `file_open` 表达不了"创建目录"⇒ 本层**明确拒绝**该组合，要求调用方改走 `dir_create`
   （开发包 §关键设计点 2；`stfs.h` 既有约定）。
3. **保留名判定取"第一个点之前"的主名**：因此 `nul.txt.bak` **也是**保留名（它**就是** NUL 设备，
   扩展名是 `txt.bak`）；并且主名**去掉结尾的空格与点**后再比较（Windows 解析时会去掉它们，
   不处理等于留一个绕过口）。两条都是**故意的保守超集**，见 §4。
4. **未知输入一律拒绝、且不改动输出**：disposition 未知、共享位未知、输出指针为 NULL ⇒ 明确错误码。
   "拒绝而不是猜测"是本包的基本纪律。
5. **两处都要拦**：保留名清单在 `10-公共约定` §8 是强制项 ⇒ 适配层拦（给 Windows 用），
   核心侧也拦（防止经 IPC 绕过）。本批只做适配层这一份。
6. **核心操作表由调用方注入**（批 A0-B）：适配层只通过 `stfs_win_core_ops_t` 访问核心，
   **不链接核心** ⇒ 这是「进程边界」（`AC-A0.1`）的**结构前提**；真实实现里这些函数指针由
   **IPC 客户端**填充。适配层**零自有状态、零缓存** —— A0-B 用**记录桩证明行为**，
   A0-C 用**源码扫描证明结构**（同一事实的两个观察面，见 §2b 的 `AC-A0.11`）。
7. **遍历游标属于调用方**（批 A0-B）：`stfs_win_enum_step()` 把游标**原样透传**，
   适配层不解释、不保存、不推进它 ⇒ 遍历可随时中断并按原游标续作。
8. **路径转换只换分隔符**（批 A0-B）：`\` → `/`，`..` 与 `.` **原样保留**——
   路径规范化是**核心**的职责，适配层做一份会与核心的解析结果不一致。

## 4. 未具备清单 + 实现取舍登记

**未具备**（逐条写清依赖谁）：

| AC | 内容 | 为什么本批不做 |
| :--- | :--- | :--- |
| `AC-A0.1` | 核心与适配层之间是**进程边界**（无静态链接到 GPL/LGPL 组件） | 判据取决于**尚未选定**的适配框架（WinFsp / Dokany 二选一）；现在只能做弱判据 ⇒ 待框架选定后按依赖图机械核验 |
| `AC-A0.6` | 含未配对代理对的 NTFS 文件名完整往返（**WTF-8**）—— **真机半** | **必须真机**：开发包《完成判据》明写『不能只靠单元测试』。**编解码半已完成**（批 A0-B，窗口外登记，见 §2b） |
| `AC-A0.7` | 大小写不敏感查找 + 大小写保留**同时成立** —— **卷侧半** | **归属已裁定**：卷/核心侧属性（目录索引两者兼备）归**核心**；适配层侧（挂载前能力协商，缺一拒绝）**已完成**（批 A0-B，见 §2b） |
| `AC-A0.8` | **驱动认领**：卷被系统正确识别为 StFS，可经驱动做原生管理 | **整条留人工**：必须真实挂载/装驱动，而 `10-公共约定` §15 第 3 条**禁止在流内安装驱动或服务**（规格与红线直接冲突，已登记） |
| `AC-A0.9` | ~~目录遍历**不**在适配层保存隐式状态~~ | **已完成**（批 A0-B：`stfs_win_enum_step` 游标透传 + 中断续作等价，见 §2b）。真实 IPC 客户端仍属后续（`AC-A0.1`） |
| `AC-A0.10` | `DeleteFile` 即时返回（5 万文件计时） | 验证载体错位：该计时属**核心**（`70 开发包.md:207` 已有该计时） |
| `AC-A0.11` | ~~适配层不新建元数据缓存（断言无自有缓存结构）~~ | **已完成**（批 A0-C：`build.py` 阶段 0 的两条机械规则 + 9 例自检 + 真实副本负对照，见 §2b）。这是**结构半**；"行为半"由 A0-B 的记录桩承担 |
| `AC-A0.12` | ~~`FlushFileBuffers` → `volume_flush(sync=1)`~~ | **已完成**（批 A0-B：`stfs_win_flush` 恒传 `sync=1`，见 §2b）。真实 IPC 客户端仍属后续（`AC-A0.1`） |

**实现取舍（开发包未写死，如实登记，不是默默发明）**：

1. **保留名判定去掉结尾的空格与点**（`NUL ` / `NUL.` 也拦）：Windows 解析时会去掉它们。
2. **主名按"第一个点"切**（故 `nul.txt.bak` 保留）：这是 Windows 的实际设备名语义。
3. **Win32 常量在包内镜像**：不引 `<windows.h>`（理由见 §3.1）。镜像值本身**不是**本项目的发明词汇，
   而是外部 ABI 的固定值。
4. **本批不装驱动、不真实挂载、不做 IPC**：真实挂载留人工（`AC-A0.8`）。

## 5. 复现命令

```powershell
$env:PYTHONIOENCODING='utf-8'
python A0-Windows集成层/build.py              # 阶段 0（无自有缓存）+ 六阶段
python A0-Windows集成层/build.py --cache-check  # 只跑阶段 0
python A0-Windows集成层/build.py --self-test    # 阶段 0 检测器的坏样本自检（9 例）
python A0-Windows集成层/test/static_checks.py # 机械判据器具（6 项，含真实副本负对照）
python A0-Windows集成层/verify_freeze.py      # 冻结前机械核验
python verify/check_deps.py
python verify/header_coexist.py
python verify/quality_scan.py
python verify/check_batch_files.py --pkg A0-Windows集成层 --files "stfs_winmap.h,semantics.c,path_win.c,adapter.c,test/test_winmap.c,test/test_adapter.c,test/static_checks.py,build.py,verify_freeze.py,README.md,FREEZE.md" --root .
```

## 6. 实机红线

本包全流程**不接触任何物理盘或真实卷、不装驱动、不装服务、不真实挂载**：只有纯内存映射与静态构建，
符合 `10-公共约定.md` §15。真实挂载未验，留人工。

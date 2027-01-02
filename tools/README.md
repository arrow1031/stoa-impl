# `tools/` — 宿主侧工具（共享工程工具）

> **归属**：**共享工程工具**，归**底层/统筹**维护（与 `verify/**` 同类；**不是**任何开发包动作的交付面，
> 没有 `AC-*`、不进 `run_all` 的逐包验收，但它自己的端到端验收在 `verify/image_e2e.py`）。
> 需要改动 → 在 `COORDINATION.md` §7 记一行请统筹落地。

## `stfs_image` —— 把"真实镜像文件"当设备的端到端工具（L1）

```powershell
python tools\build.py                                   # 构建到 tools/build/stfs_image[.exe]
tools\build\stfs_image.exe layout                       # 打印布局常量（供脚本取主总账 LBA 等）
tools\build\stfs_image.exe format vol.img --label X --kernel kern.bin
tools\build\stfs_image.exe info   vol.img [--allow-degrade]
tools\build\stfs_image.exe verify vol.img [--allow-degrade]   # 任一环节失败 → 退出码非 0
python verify\image_e2e.py                              # 它的验收（29 项：正面 + 两条负对照 + 零写证明）
```

**它做什么**：`20 的用户态文件设备 → 30 存储层 → 40 元数据（格式化 / 只读挂载）→ 50 日志层
（从总账取根 + 直寻根日志区 + 总账来源报告）`——**一行库代码都不改**，全部经公开面调用。

**为什么需要它**（就绪判断 L1，见 meta 仓 `StFS开发包/交接报告/虚拟机测试就绪判断.md`）：
合练 `verify/joint/` 跑的是**内存夹具**；本工具把同一条链放到**真实常规文件**上，
于是"格式化 → 只读挂载 → 读总账/表 → 定位日志树"在真实 IO 上成立，
虚拟机测试（L2）的风险面就只剩 EFI 驱动与固件本身。

## `d0_mkfs` —— 整盘 / 单分区：建分区表 + 格式化（走 `D0` 的接口）

```powershell
python tools\build_d0_mkfs.py                      # 构建到 tools/build/d0_mkfs[.exe]
tools\build\d0_mkfs.exe --whole-disk --image out.img --start-lba 2048 --count-sectors 262144 --label VM-D0
tools\build\d0_mkfs.exe --partition  --image out.img --start-lba 2048
```

**它做什么**：用 **`D0` 的公开接口**建 MBR 分区表（类型字节 `0x7F` 取自 `stfs.h` 的单一事实源，
不写字面量），再用 `D0` 的**格式化入口**在分区里产出 StFS 卷——**摆位**只经包 `20` 的布局唯一实现点
（`stfs_layout_*()`），**卷结构产出**委托包 `40` 的 `stfs_meta_ledger_format()`。它是
**`AC-D0.24`（格式化入口）的工具面**与 **`AC-D0.25`** 的"产出一侧"载体（取证侧在 `tools/vm/`
+ `verify/vm_smoke.py`）。

**与 `stfs_image` 的分工**：`stfs_image` 造**裸卷**（偏移 0、不写分区表，供 L1）；
`d0_mkfs` 造**盘**（有 MBR 分区表、卷躺在分区里，供"按分区起始偏移打开"的真机取证）。

### 写判据：**回读自证**（2026-12-14 起，`--image` / `--disk` 一致）

每个落盘写都走同一条原语 `mk_write_exact()`：驱动报的 `rc`/`done` **不算数**，
只有**回读同区间逐字节相等**才放行；不一致则预算加倍重试（至多 3 次），仍不一致才拒。

为什么（实测）：在**新建 1 GiB 稀疏镜像**的未分配区间写 16 KiB，单次 `WriteFile` 要 **5–14 s**
（裸 Win32 复测同读数，F:/C: 两个卷一致）——旧实现拿 5 s 的 wall-clock 预算当完整性判据，
于是 `--whole-disk --image --table gpt` 在镜像路径上**一直失败**（`写备份 GPT 条目数组`，
`done=0/32` 或 `done=32/32` 两种读数都被拒）。背景与判据见
[`docs/MKFS-GPT-FIX-2026-12-14.md`](../docs/MKFS-GPT-FIX-2026-12-14.md)，
其中还有一张 **`--table mbr/gpt × --whole-disk/--partition × --image/--disk` 支持矩阵**（含"未测"格）。

`STFS_MKFS_IO_TIMEOUT_MS` 设的是**每次尝试**的预算（默认 5000 ms），不是总预算。

**已知缺口（不在本工具的可写范围）**：`--whole-disk --image --no-mbr` 在**新建稀疏**镜像上
仍会 `格式化失败：D0 rc=-3（40 层 rc=-3）` —— 预算是包 30 在 `stfs_st_open()` 里硬设的 100 ms
（工具侧传不进去）；同一镜像先写一遍（=已分配）就 `D0_MKFS_OK`。

### `check_gpt_image.py` —— GPT 的**独立**取证（不调 D0/20/40）

```powershell
python tools\check_gpt_image.py IMG [--expect-start 2048 --expect-count 262144]
```

只读盘上字节、按 UEFI 规范自己复算：保护性 MBR（0xEE/起点 1）→ LBA1 签名 + `HeaderSize=92` +
`MyLBA`/`AlternateLBA`/`PartitionEntryLBA` → 表头 CRC32（CRC 字段清零）→ 条目数组 CRC32 →
备份表头同四项 → 备份数组 CRC 且**与主数组逐字节相同** → 分区项落在可用区内。

任一项不成立 ⇒ 非 0 退出并指明**是哪一项**（例：`备份条目数组 CRC32 不符（表头 0x…，复算 0x…）`）。
它是 `d0_mkfs --table gpt` 的取证侧：**判据不能由被测者自己出具**。

## `d0_mkfs --disk N` —— **物理盘**（真盘首次上真设备的安全路径；**盘无关**）

```powershell
# 零写核身：只读打开、只打印身份（Model/Serial/SizeGB/Parts/IsBoot/IsSystem），一个字节都不写
tools\build\d0_mkfs.exe --disk 3 --identify-only
# 只读挂载校验（需提权；按盘上真实 MBR 定位分区，零写）
tools\build\d0_mkfs.exe --partition --verify-only --disk 3 --expect-serial WD-WCASY1234567
# 提权后：核身 + 魔数打点（**会写 1 个扇区**，然后停下）
tools\build\d0_mkfs.exe --whole-disk --disk 3 --expect-serial WD-WCASY1234567 --probe-only
# 提权后：整盘格式化（魔数打点 → MBR 0x7F 分区 → 格式化 → 自验）
tools\build\d0_mkfs.exe --whole-disk --disk 3 --expect-serial WD-WCASY1234567 `
    --start-lba 2048 --count-sectors 0 --label StFS-DISK3
# 无提权时的**等价验证**（介质换成文件镜像，判据与格式化路径完全同一份代码）
tools\build\d0_mkfs.exe --whole-disk --disk 3 --expect-serial WD-WCASY1234567 `
    --selftest-image t.img `
    --selftest-identity "3|WDC WD5000AAKS-00V1A0|WD-WCASY1234567|500107862016|0|0|0"
```

> **盘号与序列号都是操作者给的**：`--disk N` **没有默认值**（缺省即拒），`--expect-serial <SN>`
> 是**硬闸**（不一致 / 读不到 / 没给 ⇒ 拒，退出码 4）。**禁止任何自动挑盘**。
> 上盘后的识别流程（与《上盘前盘位基线》做差 ⇒ 报操作者确认）见 runbook 文件头「机械盘版硬闸」。

**护栏（实现在 [`stfs_physdisk.h`](stfs_physdisk.h) / [`stfs_physdisk.c`](stfs_physdisk.c)）**：

| # | 护栏 | 落点 |
| :-- | :--- | :--- |
| ① | **盘号必须显式声明**：`--disk N` 是**唯一**入口；未声明 / 越界（`>64`）在**打开任何设备之前**拒绝（退出码 3）。**没有自动挑盘、没有默认盘** | `stfs_phys_disk_allowed()` |
| ② | **序列号硬闸**：`--expect-serial <SN>` **必填**（`--identify-only` 除外）；与设备实测 `Serial` 不一致 / 读不到 / 未给 ⇒ 中止（退出码 4） | `stfs_phys_serial_ok()` + `stfs_phys_guard()` |
| ③ | **宿主保护**：`IsBoot==true`（宿主 OS 卷 `%SystemDrive%` 所在盘）或 `IsSystem==true`（ESP / 活动分区所在盘）**一律拒**；两者**读不到也拒** | `stfs_phys_guard()` + Windows 侧派生 |
| ④ | **毒盘黑名单**（按 Model，不依赖盘号）：SAMSUNG / TOSHIBA / faspeed | `stfs_phys_deny_models[]` |
| ⑤ | **分区数 == 0**：两个来源（`IOCTL_DISK_GET_DRIVE_LAYOUT_EX` 与扇区 0 字节级解析）取**更严者**；无法确认 ⇒ 拒。**opt-in 放宽**：`--allow-stfs-partition`（**默认关**）只在"LBA0 的 MBR 里**每一个** present 分区项都是 StFS 类型（`type_byte == STFS_MBR_TYPE_BYTE`）"时放行，并返回**独立结论** `ALLOW_STFS_PART`；混合盘 / 非 StFS 类型 / 非 MBR（GPT）/ 来源①报得比来源②多 ⇒ **仍然拒**（**不**放松成"任何分区都行"） | `stfs_phys_identify()`（`stfs_parts`）+ `stfs_phys_guard()` |
| ⑥ | **容量合理性下限**：容量读不到 / 为 0 / `< 64 MiB` ⇒ 拒（**不再有固定容量窗口**） | `stfs_phys_guard()` |
| ⑦ | **魔数打点 + 读回比对**：写前向 LBA 0 写 `StFS-DISK0-PROBE` 并读回逐字节比对，不 MATCH ⇒ 中止 | `stfs_phys_probe_magic()` |
| ⑧ | **核身/写入分两次打开**：核身用 `GENERIC_READ` 句柄（判据不中时**连可写句柄都不存在**）；包 20 若把句柄降级成只读 ⇒ 直接拒绝 | `stfs_phys_identify()` / `stfs_phys_open()` |
| ⑨ | **零写子命令**：`--identify-only` 与 `--verify-only` **一个字节都不写**（也不打魔数） | `d0_mkfs.c` |

**扇区读写复用包 20**：`stfs_phys_open()` 直接调 `stfs_sp_user_open("\\.\PhysicalDriveN")`
（`CreateFileW` + `FILE_FLAG_OVERLAPPED` 硬性超时 + `IOCTL_DISK_GET_LENGTH_INFO` 探容量）
⇒ **不另造第二份设备实现**、**不装任何宿主驱动**、库侧 20/30/40/50 **零改动**。
完整操作步骤、期望输出与回滚见 `StFS开发包/交接报告/真盘首用-runbook.md`。

## `stfs_use` —— **设备承载模式**：在「介质 + 起始 LBA」上做**文件级**操作

> 补的缺口：`stfs_image` 只能把**整个常规文件**当卷（偏移 0），而真盘上 StFS 卷躺在**分区**里
> （`start_lba=2048`）。本工具让同一条 20/30/40 链路在"介质 + 偏移"上成立
> ⇒ "真盘上真实使用这个文件系统"第一次有了入口。

```powershell
python tools\build_stfs_use.py                          # 构建到 tools/build/stfs_use[.exe]

# —— 等价介质（在文件镜像上跑同一份代码路径；无需提权）——
python tools\use_e2e.py                                 # 端到端验收（当前 **134 项**：实测输出见报告）

# —— 真盘（由编排方提权执行；本工具**从不**自己挑盘）——
tools\build\stfs_use.exe --disk 0 --expect-serial <SN> --start-lba 2048 --count-sectors 1953523120 probe
tools\build\stfs_use.exe --disk 0 --expect-serial <SN> --start-lba 2048 --count-sectors 1953523120 `
    --cluster 4096 mkdir /d
tools\build\stfs_use.exe --disk 0 --expect-serial <SN> --start-lba 2048 --count-sectors 1953523120 `
    putpat /d/f 1992 --seed 7
tools\build\stfs_use.exe --disk 0 --expect-serial <SN> --start-lba 2048 --count-sectors 1953523120 `
    get /d/f --seed 7
tools\build\stfs_use.exe --disk 0 --expect-serial <SN> --start-lba 2048 --count-sectors 1953523120 `
    ls /d ; ... rm /d/f ; ... ledger
```

**子命令**：`probe`（零写核身）/ `ledger`（只读总账核验）/ `mkdir` / `create` / `put <path> <hostfile>` /
`putpat <path> <bytes> [--seed S]`（确定性非零模式）/ `get <path> [--seed S] [--out F]`（读回 + 逐字节 + CRC32C）/
`ls` / `stat` / `rm` / `media-bulk <mib> --at-lba L`（**介质级**多 MiB 写回比对，**仅镜像**）。

**`--sparse`**（task-166）：`put` / `putpat` / `putfile` 把写选项 `sparse` 置 1 —— 40 的判零粒度是块
（4 KiB 簇下 4072 B），整块全零不分配簇、记洞段、读回全 0（`stat` 的 `alloc` 不涨）。
不带 `--sparse` 则逐字旧行为（全零照常占簇）。判据：`python verify\sparse_consumers_e2e.py`
（含负对照：同一份全零数据不带 `--sparse` ⇒ `alloc=12288`）。

**「土办法」可用性回归**（[`verify/tool_usability_sweep.py`](../verify/tool_usability_sweep.py)）：
把本工具的 **36 个操作实际跑一遍**（不看设计，只看能不能用、报什么错），逐条钉 rc 与关键读数/报错字样。
票 #24 的三条参数缺陷就是这张表筛出来的，现在也由它钉住（33 项原本就对的必须一直对，3 项有意改掉的必须保持改后的样子）：

```powershell
python verify\tool_usability_sweep.py               # 一条命令重跑（用 tools/build/ 里现有产物）
python verify\tool_usability_sweep.py --build       # 先重建两个宿主工具再跑
python verify\tool_usability_sweep.py --exe <旧产物>  # 改前/改后对照（同一份清单打两份产物）
```

工作目录 `tools/build/sweep/`（`*/build/` 已被 `.gitignore` 忽略，可整目录删）；逐条**完整输出**落在 `sweep.log`。
**未接入 `verify/gate_all.py`**：接门禁要连带改 [9/10] 的 mandatory 名单与 `GATE-ROSTER.md` 的计数，
不掺进这一单；它现在是"一条命令可重跑"的手动回归。

**介质抽象全部复用现成的**（本工具**不新写**第二套物理访问，也**不新写**偏移算术）：

| 需要 | 复用点 | 说明 |
| :--- | :--- | :--- |
| 常规文件介质 | 包 20 `stfs_sp_user_open()` | 既有 |
| **物理盘介质** | [`stfs_physdisk.h`](stfs_physdisk.h) `stfs_phys_identify()` → `stfs_phys_guard()` → `stfs_phys_open()` | **与 `d0_mkfs` 同一份**护栏（显式盘号 + 序列号硬闸 + boot/system 拒绝 + 两阶段打开）。**格式化后的盘必须加 `--allow-stfs-partition`**（否则判据⑤ 会把文件级操作自锁） |
| **卷在介质内的偏移** | 包 20 `stfs_sp_offset_attach()`（S2 加性扩展） | 它把"LBA 0 = 卷起点"叠在底层设备之上并做对齐/越界拒绝 ⇒ 本工具**零偏移算术** |

**`get` 的两条读回路径（都是真读回，互校）**：`get` **①** 调公开 API `stfs_meta_file_read()`（含独立簇块链
与位置映射）并校验退出码；**②** 另经公开面 `stfs_meta_subject_read()` 把该文件对象的**盘上载荷**读回，按
`[40 B 文件头][16 B 块头][数据…]`（B8 起文件头 40 B；超过内联上限 ⇒ 独立簇块链 + 位置映射 `map_version == 1`）
解出数据并与期望模式**逐字节 + CRC32C** 比对。两条路径的输出**逐行带锚点**，任一路不符即红。
**历史（已关闭的缺口）**：B7 之前 `file_read` 对 `size != 0` 一律 `NOT_SUPPORTED`，当时只能靠 ② 逐字节比对；
数据块链落地后该缺口关闭 —— 本条保留为沿革，**不再是现状**。

**实测边界（2026-10-07 在批 B8 树上重测；数字全部来自 `python tools\use_e2e.py` 的输出行）**：

| 面 | 实测值 | 依据 / 根因 |
| :--- | :--- | :--- |
| 内联（放**对象载荷内**） | **≤ 1992 B**（= 载荷 2048 − 40 文件头 − 16 块头）；**1993 B 起**改走独立簇块链 | `meta.h` `STFS_META_FILE_PAYLOAD_DATA_BYTES`；判点 `file.c:2581`；`use_e2e.py` §5 同时钉 1992 与 1993 |
| 经 API 读回 | **可用**（`file_read` 按链读回；`get` 两条路径互校） | `use_e2e.py` 的 `get` 判据（`rc=0 (OK)` + 逐字节 + CRC32C，双锚点） |
| 单文件数据（块链） | 由**卷剩余空间**决定；实现侧诚实上限 = `block_count ≤ UINT32_MAX` ⇒ 4 KiB 簇（块 4072 B）≈ **16 TiB** | B8 复算；溢出前置判断 `file.c:2310`~`:2311`，超出 ⇒ `NO_SPACE`（**不截断**） |
| 单目录条目数 | **> 200**（`use_e2e.py` 探测 200 条全部成功、未触顶；旧值 4 已被目录链化抬掉） | `use_e2e.py` §5 |
| 卷的对象总数 | **≥ 61**（实测 60 层嵌套目录 + 1 个文件全部成功、未触顶；旧值 30/31 已被主体表扩容抬掉） | `use_e2e.py` §6b |

> ⇒ **结论（B8 后现状）**：文件数据路径（内联 / 独立簇块链 / 按链读回）**已可用**，且被"API 语义读回"与
> "盘上原始读回"两条路径**互校**；大文件只受**卷剩余空间**与计数域（`block_count` u32）限制。
> 上表旧版中"≤ 4 条目录 / 30 个对象 / 读不回内容"的结论**已被推翻**（W2 目录链化 + 主体表扩容 + 数据块链落地）。
> 本工具仍然**只走现成实现面**，不发明第二套格式。

### D7 `stfs_use` 的三个设计裁定（2026-09-29，`dev/onsite-101`）

1. **偏移换算不在工具里**：`--start-lba` 只交给 `stfs_sp_placement_check()` +
   `stfs_sp_offset_attach()`。工具自己一行 LBA 算术都不写（反重复实现；对齐/越界由包 20 明确拒绝）。
2. **`--count-sectors` 是安全必需品**：偏移包装的容量只到**介质末尾**，而卷只占**分区**那么多。
   不夹住的话簇空间会伸到分区之外——真盘上就是**写进别的分区**。故真盘必须显式给分区长度。
   **★票 #24-B1 起**：本参数**不再接受数值 0**（旧版把 0 当"未给"⇒ 静默退化成"整个介质"，
   正是上面警告的后果）；要"用卷视图容量"必须显式写字面量 `auto`。
   `--start-lba` 同理：判"给没给"只看**参数是否出现**，`--start-lba 0` 是合法调用（卷在介质起点），
   不再打印"未给 --start-lba"的假警告。
3. **分配器水印**：40 的簇分配来自宿主回调；`stfs_image` 的 bump 分配器从簇 1 起，
   而总账自述的 `checkpoint(1) / root_log(2) / crossfile(4+8)` 就在那里 ⇒ 读写挂载会**整片覆盖**。
   本工具改为**先只读挂载一次**，从总账 + 主体表算出水印（保留区末端 ∪ 全部在用对象末端）再抬分配器。
   回收是**空操作**（包 70 未接线）⇒ 旧版本簇**不回用**：只泄漏、不误覆盖。

### D7' 文件面 B8 边界：文件头 40 B / 内联 1992 B（2026-10-07，`dev/onsite-112`）

- **口径**：包 40 批 B8 按人类裁定「完整统一放宽，避免多格式混淆」把**地址域**（簇号）放宽为 u64
  ——`first_blk` / `map_blk` / 独立映射块记录 `first`；**计数域**（`block_count`、段 `len`）**保持 u32**。
  后果：文件头 32 B → **40 B**（块头仍 16 B）⇒ 载荷内联可写数据 2000 B → **1992 B**（= 2048 − 40 − 16）。
  **格式版本号未变**（仍是 1）——宽度靠各结构 `struct_size` 自述，不靠版本号表达。
- **实测**（`use_e2e.py` §5，写后 `stat alloc` 钉住）：**1992 B ⇒ `alloc=2048`**（内联单块）；
  **1993 B ⇒ `alloc=4096`**（块链首块）；4096 B ⇒ `alloc=8192`；100000 B ⇒ `alloc=102400`（25 × 4096 B 块）。
- **为什么用 `stat alloc` 而不是 `extents` 钉边界**：`extents` 对**两种布局**都报 `1 段 / 1 块`
  （内联与单块链不可区分）⇒ 只有 `alloc` 能区分"数据放载荷内"与"另占了簇块"。
- **旧值留痕 / 判据只加强**：2000 B 是 B7 之前的内联上限；B8 把断言改成 1992 B **并新增 1993 B 的块链对照**，
  同时把"写在错误布局里仍能过"的覆盖缺口补掉（旧的 2000 B 用例在链化后**恰好落在块链上**，等于没测到内联边界）。

### D8 GPT 分区类型与 StFS 标识（默认 basic data；2026-12-31 R6/F2 定稿）

`d0_mkfs --whole-disk --table gpt` 生产默认把 GPT 分区类型写成 **Microsoft 基本数据**
（`EBD0A0A2-B9E5-4433-87C0-68B6B72699C7`）：Windows 把该分区当普通数据分区读/问；
若读卷首则按它的规矩回合规数据（卷头 v3 `STFSHEAD`，无跳转/无 55AA/无 BPB 族）。
StFS 标识放在 GPT 正常不看的两处：
- **分区名**：`StFS:<label>`（label 为空/缺省 ⇒ `StFS`；label 为 UTF-8，按码点正确解码为 UTF-16（含代理对，非法序列 U+FFFD），放 `p.name[36]`，按 35 码元截断且不拆代理对、末位保 NUL）；
- **分区唯一 GUID**：固定命名空间 `stfs-gpt-partition:<label>:<start>:<count>` 确定性派生
  （`mk_uuid_of(..., 0)`；可复现、不同分区不冲突）。

`--gpt-type stfs` 仅作为 **legacy/显式** 选项保留：把分区类型写成私有 StFS GUID
`13073c46-c0da-4696-817f-6d12902515e3`（`STFS_GPT_TYPE_GUID`，不再默认；卷内 `fs_type_guid`/
格式请求仍用该常量，不随 GPT 分区类型改变）。MBR 侧类型 `0x7F` 保持不动：**0x7F + v3 卷头**可用于
Windows/Linux；旧 v2 卷不得以 `0x7F` 暴露给 Windows（R-05 起驱动只认 v3 卷头 `STFSHEAD`）。
旧口径「刻意避开 basic data」已撤销（R6/F2 裁定：不因 Windows 反应而退，走 basic data GUID +
分区名/唯一 GUID 带 StFS 标识）。

自证：
```
d0_mkfs --whole-disk --image IMG --table gpt --count-sectors N
  ⇒ gpt: part … type_guid=EBD0A0A2-B9E5-4433-87C0-68B6B72699C7
  （--count-sectors 0 = 用满 GPT 可用区 [first_usable,last_usable]，已扣除尾部备份条目/表头；
    不再按盘尾直接相减）
  ⇒ GPT 条目 name=UTF-16 "StFS:<label>"；unique_guid 由 stfs-gpt-partition:<label>:<start>:<count> 派生
d0_mkfs --whole-disk --image IMG --table gpt --gpt-type stfs --count-sectors N
  ⇒ gpt: part … type_guid=13073c46-c0da-4696-817f-6d12902515e3（legacy 私有 GUID）
```
### D9 批写/合并的**两个半工具侧入口**：`--io-batch-kb`、`--reqmerge`、`--scratch-kb`（2026-12-09）

`--io-batch-kb` **默认 128 KiB**（= 驱动 `STFS_WIN_IO_BATCH_BYTES`，不是新口径；常量
`STFS_USE_IO_BATCH_DEFAULT_KB`）；`--reqmerge` 默认关；`--scratch-kb` 默认按 30 的宏给足。
**显式 `--io-batch-kb 0` 时读数与改前逐字不变**（回退口径）。三者回答的是三个**不同层**的问题，别混：

| 入口 | 作用层 | 实际效果（`putpat` 1 MiB / 4 KiB 簇 / 128 MiB 镜像） |
| :--- | :--- | :--- |
| `--io-batch-kb N`（0..256；**默认 128**） | **40 的批写预算**（`mctx.io_batch_bytes`；显式给 N 时才同时钉住 `putfile` 的速率动态调整） | 默认 128 KiB ⇒ 32 簇/次 ⇒ **28** 次设备写、单次最大 **131,072 B**（数据段 33 → **9**）；显式 `0` ⇒ 40 用保守 8 簇（32 KiB/次）⇒ **52** 次、单次最大 32,768 B（= 改前读数） |
| `--wcwin on` | **30 的提交窗口写合并**（`stfs_st_write_window_set`）★task-127：窗口内整簇写按 LBA 升序攒进 staging，关窗前相邻簇拼成一次设备写。驱动侧同开关 = `Parameters\WcWin`（R-21 起驱动默认 1，可设 0 回退；宿主 `--wcwin` 仍默认 off） | 默认关 = 改前读数。开：`putpat` 1 MiB **28 → 15**、4 KiB **19 → 5**，`buffered=18 / flushed=5 / merged_runs=4`，**写字节/读次数/读字节/读回 sha 逐字不变**；`--scratch-kb 132`（0x21000）与默认 139,264 读数相同（见 `docs/STATE-2026-12-16.md`） |
| `--reqmerge on` | **30 的顺序请求合并**（`stfs_st_reqmerge_set`）+ 簇工作区按窗口给足（34 簇 = 139,264 B） | **52 → 52：一次都没变**。原因：40 的顺序数据写走 `stfs_st_write_clusters_headed`（自带 staging），**从不调用 30 的 `stfs_st_write`** ⇒ 合并路径对 `putpat` 无作用；它只对"一次调用跨多簇"的上层有效，今天 tools 里没有这样的生产调用者 |
| `--scratch-kb N` | **调用方内存预算**（`cluster_scratch_bytes`）：合并要 `> cluster_size` 才有 staging；这是合并的**闸门**，不是开关 | 不给 ⇒ 按 30 宏给足（139,264 B，staging 132 KiB）；`0` ⇒ 关回 1 簇（= 改前；staging=0 ⇒ 写合并自动退回逐簇）。**同一份镜像上**：`--reqmerge on` + 预算足 ⇒ `reqmerge_bench` 写 257→9；预算 0 ⇒ 257（读不受影响：8 或 9，暂存借目的缓冲） |

⇒ 想要"`putpat` 少往返"，工具侧有**两个**杠杆，作用在不同的写：`--io-batch-kb` 只管**数据**（一个文件写
里 8 次 128 KiB 的那部分），`--wcwin` 只管**元数据/块头**（与数据量无关的固定小写）。**两者互不替代**
（2026-12-16 前这里写的是"唯一有效的杠杆是 --io-batch-kb"——那句在 `--wcwin` 落地后已过时）。`--reqmerge` 不改 `putpat` 读数，
但它**有消费者**：40 的**整对象范围写**（`cow.c:304`）—— 用 `--pack on` 才看得到，收纳那一次关闭的
设备写 **55 → 24**（Δ=−31，写字节 225,280 不变）。⚠ 它**不是**驱动数据读写的地基：两驱动的数据面走
40 的显式批量入口（`stfs_st_read_clusters` / `stfs_st_write_clusters_headed`），而 pack 在驱动侧恒关
（`pack_scratch` 不在 `fs-api-design` 的 ABI 里）⇒ **生产 0 收益**。详见 `30-存储抽象层/README.md` R-16·a。
三个都给才同时覆盖两条路径：`--reqmerge on --scratch-kb 136 --io-batch-kb 128`（`--scratch-kb` 默认已给足，只有做对照才需要显式给 0）。

**pack 写后批量收纳触发面（D2-(b)/task-33，默认关）**：`--pack on --pack-every N` 时，关闭文件不再逐次收纳；
累计 N 次合格关闭后触发一次全卷 `stfs_meta_pack_absorb_batch`（与显式 `--pack-batch` 互斥）。配置面在 40
（`stfs_meta_pack_batch_config/status`，仅内存、不落盘、不改 pack 语义/布局）；挂载后打印 `pack_batch_auto: every=N`，
命令结束打印 `pack_batch_auto: every= pending= runs= members=`。收益/安全回归见 `docs/D2-B-BATCH-TRIGGER-2026-12-26.md`。
**N 按「合格关闭次数」设，不是文件数**：合格关闭含读句柄/临时句柄的关闭，`batch` 的 `create`+`putfile`
或观察命令都会多次关闭 ⇒ 同一批文件产生的关闭次数可能大于文件数；设错 N 只会改变触发时机，不改 pack 语义。
`--pack-every` 只接受纯十进制 `0..4294967295`（`-1`/`+1`/`1.5`/`0x10`/溢出/空串一律 exit 2 拒）。

**为什么批写预算原来是 8 簇**：40 的 `maxb = min(io_scratch/簇字节, io_batch_bytes/载荷, FILE_IO_BATCH_MAX=32)`，
而 `stfs_use` 原来只在 `putfile` 里设 `io_batch_bytes = 128 KiB`（并按速率动态调），`putpat` 这条一次
`file_write` 的路径**从没设过** ⇒ 落到 `0 ⇒ 8` 的保守值。2026-12-09 晚起默认值直接给到 128 KiB
（与驱动同值），`--io-batch-kb 0` 保留"回到 8 簇"的回退口径。上界由 40 的 `FILE_IO_BATCH_MAX = 32` 簇
夹死（4 KiB 簇 ⇒ 128 KiB 已顶格，给 256 KiB 也是 32 簇）⇒ 更大的预算没有收益。

**实测（2026-12-09，128 MiB 镜像 / cluster 4096；每次从同一份已格式化镜像的副本起步；
`STFS_DEBUG_IO=1` 才有 `io-max` 行）**：

| 命令 | 设备写 | 单次最大 | 写字节 | 设备读 | 读字节 | 读回 sha256 |
| :--- | ---: | ---: | ---: | ---: | ---: | :--- |
| `putpat /big.bin 1048576`（**默认**） | **28** | **131,072** | 1,124,352 | 103 | 117,760 | `a5e7adfd…` |
| `+ --io-batch-kb 0`（回退口径） | **52** | 32,768 | 1,124,352 | 103 | 117,760 | 同上 |
| `+ --io-batch-kb 32` | **52** | 32,768 | 1,124,352 | 103 | 117,760 | 同上 |
| `+ --io-batch-kb 64` | **36** | 65,536 | 1,124,352 | 103 | 117,760 | 同上 |
| `+ --io-batch-kb 128`（= 默认） | **28** | 131,072 | 1,124,352 | 103 | 117,760 | 同上 |
| `+ --reqmerge on`（默认预算） | **28** | 131,072 | 1,124,352 | 103 | 117,760 | 同上 |

拐点在 **64 KiB**：32 KiB 预算 ÷ 4088 B 载荷 = 8 簇，与旧默认同档 ⇒ 52 次一点不降。
1 MiB 的墙钟 39–53 ms（挂载固定 ≈16 ms、操作 ≈22–37 ms，页缓存口径）—— 档位差别在噪声内，
**本表只报次数/粒度/字节**，吞吐不作为这一档的判据。

4 MiB 同型：`149 → 53`；`4096/16384/65536/262144/1048576/4194304` 六档在两种口径下读回 sha256 **全部相等**。
⚠ 28 里的 19 次是**数据之外**的写（对象/映射/提交；4 KiB 的 `putpat` 总数就是 19）⇒ 整条命令再往下
压要靠"元数据写合批"，**不是这两个开关的事**（见 `30-存储抽象层/README.md` R-16）。

## 决策记录（写给后来者：这些是**有意**的选择，不是遗漏）

### D1 镜像是"裸卷"，**不写分区表**（volume-only）

镜像 = 从偏移 0 开始的 StFS 卷（与共用夹具同形）。**本工具不写 MBR/GPT**。
理由：L2 的 UEFI 冒烟用 QEMU 的 **VVFAT**（`-drive format=raw,file=fat:rw:<宿主目录>`）
把宿主目录直接当 FAT 盘给固件，StFS 镜像作为**第二块裸盘**，EFI 应用经 `EFI_BLOCK_IO` 直读——
**不需要分区表**。真正需要整盘分区表（MBR `0x7F` / GPT 随机 GUID）的场合是**实机 / L3**，
而且它还需要 **20 的平台包装支持"按偏移打开"**（`stfs_sp_user_open()` 目前从整文件偏移 0 打开）。
⇒ 到那时再加，**不提前造**（**2026-09-27 起已由 `d0_mkfs` 补上**：整盘 `--whole-disk` / 单分区
建表 + 格式化，见上一节；`stfs_image` 自身仍是裸卷）。

### D2 分区标识 GUID 的转换是**单点**

`stfs_fx_guid_to_bytes()`（`verify/fixtures/stfs_fixture.h` 的 `static inline`）是唯一实现点：
夹具写总账、本工具写总账都用它。写错这个 GUID 的代价是**真机/虚拟机里被误认**
（Windows 提示格式化、Linux 误判类型，见设计稿 §2.4），那是发现时机最晚、代价最高的一类错误。

### D3 内核载荷放在固定原始 LBA `70000`

与共用夹具同址，由**引导文件表自述**（`lba` + `size_bytes` + `crc32c`）。
⚠️ **`INV-6` 要求分配器（包 70）豁免内核文件**：不得迁移、不得把该区域分配给别的对象。
70 落地时必须**读引导文件表**来划出豁免区——这条现在只是"约定"，到 70 时要变成机器约束。

### D4 UEFI `EFI_BLOCK_IO_MEDIA` 布局用"量尺"实测（**记在 [`vm/README.md`](vm/README.md)**）

不靠读规范文本，而是把真固件给的同一个 `media` 指针按规范布局再解释一遍、两读数对照。
这条决策直接抓到过包 20 的真实缺陷（`last_block` 宽度/偏移），是 L2 冒烟存在的主要理由。

### D5 物理盘访问面与真盘护栏放在 `tools/`，**不动包 20 / 包 A0**（2026-09-28，`dev/onsite-93`）

三条依据（逐条可核）：
1. **设备接口已经现成**：包 20 的 `stfs_sp_user_open()` 本来就能打开 `\\.\PhysicalDriveN`
   （CreateFileW + Overlapped 硬超时 + `IOCTL_DISK_GET_LENGTH_INFO`）。要补的是**安全封装**
   （按盘号、身份判据核身、魔数打点、**显式盘号闸**），不是第二个设备实现。
2. **包 20 / A0 都是冻结包**（各自 FREEZE.md + `PackageSpec.sources` 源清单）；
   往清单里加文件 = 动冻结面。而"真盘首次上真设备"是**宿主工具的一次交付作业**，
   没有对应 AC-*，按本文件开头"需改动 → 在 COORDINATION §7 记一行请统筹落地"的约定，
   宿主工具与其护栏归 `tools/`。
3. **库侧零改动**：`stfs_physdisk.*` 只被 `tools/d0_mkfs.c` 链接；20/30/40/50 一行未动
   ⇒ 包级验收与冻结核验的行为面不变。

**`--selftest-image` 为什么存在**：真盘写入需要提权，而**无提权的会话也必须能验证这条路径**。
于是把"介质"和"身份"两件事分别可替换：真实性=设备 IOCTL 探询 / 自测=注入值；
真实性=物理盘 / 自测=文件镜像。**判据、魔数打点、MBR、格式化、自验走的是同一份代码**，
所以自测通过能覆盖除"IOCTL 取实际身份"与"真设备 IO 语义"以外的全部逻辑
（这两项只能在提权后按 runbook 验证，见报告"尚未验证项"）。
注入身份的格式（**7 段**）：`N|MODEL|SERIAL|SIZE_BYTES|PARTITIONS|ISBOOT|ISSYSTEM`；
末两段可省 / 可空 / 可写 `?` ⇒ 记"未知"（**未知会被判据拒**，fail closed）；
也接受 `0/1`、`false/true`、`no/yes`（大小写不敏感）。

### D6 真盘护栏改为**盘无关**（2026-09-28，`dev/onsite-98`）

**触发**：目标盘不再是 Disk 0 的 `INTEL SSDSC2KW128G8`，而是**用户即将插入的一块 15 年老机械硬盘**
（型号/序列号/容量/盘号**上盘后才知道**）。旧口径「只允许盘 0 ∧ `Model` 含 `INTEL` ∧
`Size ≈ 119.24 GiB`」把**介质身份**写死在代码里，换盘即不可用。

**改法（只换"身份判据"，既有优良设计一律保留）**：

| 维度 | 旧（`dev/onsite-93`） | 新（`dev/onsite-98`） |
| :--- | :--- | :--- |
| 盘号 | **硬编码仅 0**（白名单） | **`--disk N` 显式声明**；未声明 / 越界即拒（**仍然禁止自动挑盘**） |
| 身份 | `Model` 含 `INTEL` + `Size ≈ 119.24 GiB(±1%)` | **`--expect-serial <SN>` 硬闸**（原来只 WARN，现改为不一致即 DENY，退出码 4） |
| 宿主保护 | 靠"盘号 0" + 毒盘黑名单 | **`IsBoot==true` 或 `IsSystem==true` 一律拒**（读不到也拒）+ 黑名单保留 |
| 容量 | 固定窗口 ±1% | 只留**合理性下限** `64 MiB`（**不是**身份判据） |
| 零写核身 | 无（`--probe-only` 会写 1 个扇区） | 新增 **`--identify-only`**：只读打开、只打印身份、**一个字节都不写** |

**为什么没有降低安全性**（逐条对照）：
- 旧口径里**真正**钉住身份的其实是「盘号 0 + 固定容量窗口」，而这两者**会漂移、会撞车**
  （本机就有一块同为 `119.24 GB` 的 `faspeed` 伪装盘——旧口径正是靠"盘号"才躲开它；
  盘号一旦换线就变）。`Model 含 INTEL` 更是**只在"目标恰好是那块 Intel SSD"时**成立。
- 新口径把身份钉在**序列号**上（唯一、不随换线漂移），并**新增** `IsBoot` / `IsSystem`
  两条宿主保护，同时把序列号从"只 WARN"升级为"硬闸" ⇒ **判据只增不减**。
- **保留**：毒盘黑名单、分区数双来源取更严者、核身/写入两次打开、扇区 0 魔数读回逐字节比对、
  `--image` 路径逐字节不变。

**代价（如实登记）**：`IsBoot` / `IsSystem` 是**Windows 侧派生**（`%SystemDrive%` → 卷 →
`IOCTL_STORAGE_GET_DEVICE_NUMBER` 得盘号；盘级布局里的 ESP 类型 GUID / MBR 活动分区），
**只能在提权后的真盘上验证**；本批只在**注入身份**上验了判据逻辑（含 `IsBoot/IsSystem` 未知 ⇒ 拒）。

**自测**：[`tools/selftest_physdisk.ps1`](selftest_physdisk.ps1)（**ASCII-only**，无提权，
介质=文件镜像、身份=注入值）覆盖新拒绝路径（错误序列号 / `IsBoot` / `IsSystem` / 两者未知 /
盘号越界 / 非 0 盘号但身份合法 ⇒ **允许** / `--identify-only` 零写 / 魔数读回 / `--verify-only` 零写），
实测 **26/0**（`SUMMARY: pass=26 fail=0`，数字由脚本从产物解析）；`verify/image_e2e.py` **72/0**（`--image` 回归）。

### B5 真机（物理盘 0）增量：三件套护栏 + 坏道区间 + `--scenario realdisk`

**边界**：只允许**破坏性**使用物理盘 0（`<MODEL>` / 序列号 `<SN>` / 931.51 GiB / 512 B）；
**绝不触碰其它 `PhysicalDriveN`**（Disk 1 承载 F: 工作区）。**离线自测不打开任何物理设备**。

`--disk N` 模式现在**强制三件套**（全部在打开任何写句柄之前；判据唯一实现点是
`stfs_physdisk.{h,c}` 的 `stfs_phys_guard_realdisk()` / `stfs_phys_b5_checks()`）：

| 件 | 判据 | 拒绝码 |
| :--- | :--- | :--- |
| ① 双身份 | `--expect-serial` **必填**；与设备自述的序列号**逐字节**比对（只 trim 尾部填充、区分大小写）；`--expect-model` 同口径（`--disk` 模式必填） | `DENY_SERIAL` / `DENY_EXACT`（rc=4） |
| ② 形状 | 容量与逻辑扇区必须等于场景期望（默认 1000204886016 B / 512 B，可用 `--expect-bytes` / `--expect-sector-size` 覆盖）；读不到也拒 | `DENY_SHAPE`（rc=4） |
| ③ 双确认 | 环境变量 `STFS_DESTRUCTIVE_OK=1` **且** `--i-know-this-erases-the-disk`（缺一即拒） | `DENY_CONFIRM`（rc=4） |

**坏道区间**：`--bad-lba <绝对LBA> --bad-count <扇区数>`（物理盘 0 = `180145400 / 32768`）：

- 区间先做**几何**校验（必须完整落在卷内），再按包 30 的**公开映射** `stfs_st_cluster_lba()`
  **二分反查**成簇跨度（簇空间按段铺，线性除法会算错簇）；
- 该跨度在工具侧答「已知坏」⇒ 包 70 的 `seal` 按 R2「坏簇永不可发出」把它从可用簇集**挖掉**；
- 设备级守卫包装介质读写：任何落进区间的 IO **在设备调用之前**被拒（`STFS_ERR_TIMEOUT`）并计数；
  真盘上设备本身也会错，两条路都**如实报错**，绝不返回「看起来对」的数据；收尾总账「命中 > 有意命中」⇒ 判红。
- `badprobe`：设备级负对照（对区间读/写各一次，两次都必须被拒、**零字节落盘**）。
- `maplba <cluster>`：只读打印簇的卷内相对 LBA / 介质绝对 LBA（给操作者反查坏道区用）。

**场景** `--scenario realdisk[-l1|-l2|-l3|-l4]`：
L1 延迟基线（2000 个随机 4 KiB 读，p50/p99/max；**只记录，不改判据**，p99>100 ms 是真实结论）/
L2 坏道负对照（强制写坏道簇 ⇒ 必须如实报错；再经 `stfs_st_bad_sector_report(MARK_ONLY)` 标坏/隔离；
后续分配不得再落进去）/ L3 整卷功能序列（mkdir / 写 3 MiB / 读回逐字节+CRC / truncate / stat / ls / rm）/
L4 掉电式一致性（写 1 MiB → **不主动 flush** → 卸卷 → 重挂（分配器按盘上真相重建）→ 逐字节复读）。

**离线自测**：[`tools/selftest_realdisk.py`](selftest_realdisk.py)（介质=文件镜像、身份=**注入值**
`--selftest-identity`，走与真盘**同一条**判定与装配路径）：**20/0**，覆盖
错序列号 / 大小写不同 / 尾部填充 / 错型号 / 容量差 1 字节 / 扇区 4096 / 缺 env / 缺旗标 /
宿主启动盘 / 盘号越界（每条违规都精确到判据名，且**镜像 SHA-256 不变** = 零字节写入）、
坏道区间越界、坏道守卫零写、L2 负对照、L3 零命中、L1、L4、未知场景名。

**Lead 真跑时的命令**（B6 绿之后；`STFS_DESTRUCTIVE_OK` 只给这一条命令的环境）：

    set STFS_DESTRUCTIVE_OK=1
    python tools\build_d0_mkfs.py
    tools\build\d0_mkfs.exe --whole-disk --disk 0 --expect-serial <SN> ^
        --expect-model <MODEL> --i-know-this-erases-the-disk --allow-stfs-partition ^
        --start-lba 2048 --count-sectors 1953523120 --cluster 4096 --label B5-REALDISK
    python tools\build_stfs_use.py
    tools\build\stfs_use.exe --disk 0 --expect-serial <SN> --expect-model <MODEL> ^
        --i-know-this-erases-the-disk --allow-stfs-partition --start-lba 2048 ^
        --count-sectors 1953523120 --bad-lba 180145400 --bad-count 32768 ^
        --scenario realdisk

## `perf_baseline_host.py` —— 宿主侧性能基线（只测量，不改产品代码；2026-12-09）

```powershell
python tools\build_stfs_use.py
python tools\build_d0_mkfs.py
python tools\perf_baseline_host.py      # 约 2 分钟；造 3 个档位的镜像（最小卷 / 256 MiB / 1 GiB）
```

**它做什么**：把 `stfs_use` 当被测入口，在**文件镜像**上量 8/64/256 MiB 顺序写与读回（含 sha256 互校）、
100×create、100×4 KiB 写/覆写/删/同名重建 ×3 轮、以及「进程启动 + 挂载」地板，并把**每次调用的固定开销**
与**操作本身**分开报。读数与判读见 [`docs/PERF-BASELINE-2026-12-09.md`](../docs/PERF-BASELINE-2026-12-09.md)。

**两条硬口径**（不按它读会得出反向结论）：
1. **每步前后 `fsync` 镜像**：不这么做时前一步的写回会把后一步的小操作从 ~20 ms 拖到 491 ms（实测）；
2. 写有 `cache`（进 NTFS 页缓存）与 `durable`（墙钟 + fsync）两口径，**不可混用**；读只能是页缓存读（本机 RAM 47 GiB，无权限 drop cache），
   故所有读 MB/s 是**上界**。宿主侧数值**不能**直接与客机侧的 `CEILING_CACHED/DURABLE` 比（`docs/RUNBOOK-四条判据.md` 明文禁止）。

输出：`tools/build/perf/results.json` + `raw/NNN_<tag>.log`（每进程完整原文）。产物在 `build/` 下，已被 `.gitignore` 忽略。
## 依赖面与构建

- **只用公开面**：`safepath.h` / `stfs_disk_layout.h`、`storage.h` §1~14 + `stfs_storage_layout.h`、
  `meta.h` + `stfs_meta_layout.h`、`journal.h` + `stfs_journal_layout.h`，
  以及共享夹具头（只用它的常量与 GUID 转换）。
- **源集合走共享库的依赖解析**（`verify/stfs_pkg.py` 的 `resolve_dependencies`）：
  工具链接的是 `20/30/40/50` 的 `sources ∪ link_only` **去重并集**（当前 **17 个源**）——
  与合练基座同一份权威，**每源恰好编译一次**（`10-公共约定` §14.1）。
- **手工源表必须"可判定完整"**（2026-12-14）：`D0_TOOL_SOURCES` 这类手工子集由
  [`_srctable.py`](_srctable.py) 在**编译前**对账 —— 工具点名的每个包里，包的每个
  `SPEC.sources` 源必须**二选一**：进链接表，或进排除表并写理由（`D0_VOLUME_ACTION` /
  `SKIP_UEFI_PLATFORM`）。漏一个源不再等 `lld-link: undefined symbol` —— 那一天的
  **新鲜度门禁还会是绿的**（`--print-sources` 比的就是这份漏了源的子集 `=` 判据没指向被测对象）。
  实测代价：2026-12-14 一天里同一类栽了两次（`build_stfs_use.py` 与
  `build_d0_discard_probe.py` 都漏 `d0_format_marker.c`）。自检：`python tools/_srctable.py --self-test`
  （7 场景：3 正例 + 4 负对照）。
- 宿主程序允许 heap/printf；它调用的库仍受"零分配/零阻塞/零断言"约束，**本工具不替它们开口子**。

## 已知边界（当前版本）

| 边界 | 说明 |
| :--- | :--- |
| **不创建镜像文件** | 由宿主脚本创建/截断（建文件属平台层职责；也避免与"按偏移打开"一起变成半成品） |
| **只做只读挂载 + 格式化** | `stfs_image` 如此（`info`/`verify` 只读）；**读写挂载与文件级写路径已由 `stfs_use` 提供**（见上节，含实测硬上限） |
| UUID 为简易派生 | 由时间/容量派生；真随机与规范 UUID 生成留待 `A0`/实机阶段 |
| 无 offset / 整盘分区表 | `stfs_image` 本身仍是"裸卷、不写分区表"（见 **D1**）；**整盘分区表与格式化由 `d0_mkfs` 提供**（走 `D0` 的接口，2026-09-27 起） |
| 物理盘仅 Windows 有实现 | `stfs_physdisk.c` 的非 Windows 分支只编出 `STFS_ERR_NOT_SUPPORTED` 桩（如实不可用，不假装）；物理盘**盘号必须由 `--disk N` 显式声明**（没有自动挑盘，见 **D5**/**D6**） |
| 未接 VM | **已接**：QEMU+OVMF 的 L2 前置冒烟在 [`vm/README.md`](vm/README.md)（`verify/vm_smoke.py`），已跑通并揪出包 20 的 UEFI media 布局缺陷 |


- **`api_write_probe` 的 RW 挂载走公开 `opts.flags`（与驱动同路）**：不要再用
  `ctx->flags = STFS_META_OPEN_INIT_TABLES` 直接写 40 的内部位 —— 1.25 上它**不生效**
  （实测 `tables_present` 仍为 0），而驱动走的是 05 的公开映射 `STFS_MOUNT_INIT_TABLES`。
  负对照用环境变量 `PW_NO_INIT=1`。

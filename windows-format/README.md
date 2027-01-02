# windows-format/ — StFS 的 Windows 格式化入口（uStfs.dll）

本目录只做一件事：让 **Windows 自己的格式化入口**（`format.com` / `Format-Volume`）能格式化
StFS 卷。驱动与共享核心**不在**这里，也不改它们。

```
windows-format/
  uStfs.c                薄 provider：按 FMIFS ABI 导出 Format/FormatEx/Chkdsk/ChkdskEx/Extend，格式化转调共享 mkfs
  build_uStfs.py         构建 x64 DLL（源闭包复用 tools/build_d0_mkfs.py，不自己拼清单）
  stfs.inf               非 PnP 的 FS 服务安装描述（AddService + ServiceType=2/StartType=1）
  test/test_exports.py   本机单元测试：载入 DLL、查导出、验入参拒绝（**不碰任何介质**）
  build/uStfs.dll        构建产物（git 忽略）
```

## 1. 取证：Windows 的格式化链路与引擎接口（本机实测）

| 事实 | 证据 |
|---|---|
| 格式化入口 → `fmifs.dll!FormatEx` | `format.com` 与 `fmifs.dll` 均导出/引用 `FormatEx`（字符串探测） |
| 引擎是 `u<FS>.dll`，由 `ulib.dll` 载入 | `fmifs.dll`、`ifsutil.dll` 都引用 **`ulib.dll`**；系统自带同类格式化提供程序（`u<FS>` 引擎）均遵循同一载入约定 |
| 引擎的**平坦 C 导出**（按接口公开行为约定观测） | 同类提供程序：`Format, FormatEx, Chkdsk, ChkdskEx, Recover, GetFilesystemInformation, GetFsFormatOptions`（不同引擎另有少量扩展导出，本实现只提供基础集合） |
| 第三方 FS 走同一机制的先例 | WinBtrfs 以 `uBtrfs.dll` 让 `format /FS:BTRFS` 可用（社区公知；本条仅作**机制对照**，未取其实现） |
| `fmifs.dll` 里还有硬编码 FS 名表 | 字符串含 `NTFS/EXFAT/FAT/FAT32/REFS` ⇒ **磁盘管理的「文件系统」下拉**是固定列表，第三方 FS 进不去（Windows 限制，不是我们的缺口） |

因此本 DLL 只提供**同名导出**；`uStfs.dll` 放进 `%SystemRoot%\System32\` 后，
`format X: /FS:StFS` 与 `Format-Volume -FileSystem StFS` 才会找到它。

## 2. ★ 不确定性清单（必须如实读，不许当成已确证）

本机 **没有** `fmifs.h`/`ifsutil.h`（SDK 10.0.26100 只装了 wdf 头），因此以下三处**按公开记载实现**，
并在代码里集中标注；每一条都给了 VM 上一次运行就能判定的办法：

| # | 不确定项 | 当前取值 | 判定办法（VM） |
|---|---|---|---|
| U1 | 引擎导出函数的**返回类型** | `Format/FormatEx/Chkdsk/ChkdskEx/Extend` 均为 `VOID`；结果由回调 `FmIfsFinished` 携带 | 若系统入口仍把返回寄存器当结果，先抓 `FmIfsFinished.Success` 与 `UStfsLastError`；不得把未声明的返回值当成功 |
| U2 | 回调**数据包** | `BOOLEAN(PacketType, PacketLength, PacketData)`；`FmIfsPercentCompleted=0`，`FmIfsFinished=11`，只报真实 0/100 与完成包 | 若 `format.com` 无进度/报未知命令，先核对包长与完成包；本 DLL 不编造中间百分比 |
| U3 | `Chkdsk`/`ChkdskEx` 的参数个数 | 按公开形状 7 参、`exit_status` 出参 | 本版**不做** chkdsk，直接返回失败并置 `UStfsLastError()==8`；若加载即崩，说明 arity 不符 ⇒ 先只导出 `Format*` |

`UStfsAbiInfo()` 返回当前构建的 ABI 串，`UStfsLastError()`/`UStfsLastErrorText()` 给现场诊断。

**明确不宣称**：磁盘管理下拉、`chkdsk X:` 可用、`quick_format` 与完整格式化行为不同
（v1 两者走同一路径，`chkdsk` 如实拒绝）。

## 3. 安装

```powershell
# 1) 驱动（测试期；生产用 INF + WHQL/测试签名）
Copy-Item （镜像名见 windows-driver/stfs_names.h 的 STFS_IMAGE_NAME） $env:SystemRoot\System32\drivers\（镜像名见 windows-driver/stfs_names.h 的 STFS_IMAGE_NAME）
sc.exe create stfs type= filesystem start= system error= normal binPath= "$env:SystemRoot\System32\drivers\（镜像名见 windows-driver/stfs_names.h 的 STFS_IMAGE_NAME）" Group= "File System"
sc.exe start stfs

# 2) 格式化引擎（必须 x64；System32 需要**签名**，否则 Win11 拒绝加载）
Copy-Item uStfs.dll $env:SystemRoot\System32\uStfs.dll

# 3) 验证能被系统找到
format X: /FS:StFS            # 期望：走 fmifs → ulib → uStfs.dll
Format-Volume -DriveLetter X -FileSystem StFS -Confirm:$false
```

`stfs.inf` 同时包含非 PnP 的 FSD 服务（`（镜像名见 windows-driver/stfs_names.h 的 STFS_IMAGE_NAME）`）与 root-enumerated `stfsvol` provider（`stfs.sys`）。两份镜像由相同源码/共享核心构建，但使用不同模块名，避免 Windows 内核把同一映像绑定到两个服务身份。B6 原生卷发布必须走 PDO-backed PnP：先把签名公钥证书导入 LocalMachine `Root` 与 `TrustedPublisher`，再用 `pnputil /add-driver stfs.inf /install`，并在不支持 `/add-device` 的 Win11 镜像上使用官方 WDK `devcon.exe install stfs.inf root\StfsVolume` 创建 devnode；禁止用固定卷 GUID、`DefineDosDevice` 或虚拟盘替代。

## 4. 本机单元测试（零介质、零 VM）

```
python windows-format/build_uStfs.py
python windows-format/test/test_exports.py
```
实测 **15 项全绿**（`RESULT: PASS checks=15 failed=0`，2026-11-08 实测）：导出齐全（`FormatEx/Format/Chkdsk/ChkdskEx/UStfs*`）、
`NULL` 入参拒绝（err=1）、非 StFS 名拒绝（err=2）、不存在的卷干净失败（err∈{3,4}）、
`Chkdsk` 如实拒绝（err=8）、失败路径不报 100%、ABI 串可读。
**所有用例都不打开真实卷，因此不会写任何介质**。

稳定闸门入口：`python verify/selftest_format_provider.py --json-out <tmp>/fp.json`
→ rc 0/1/2，末行 `SUMMARY format_provider verdict=PASS checks=14 failed=0 build=ok`。

### 4.1 真实格式化路径的本机回归（2026-11-08 新增）

`test_exports.py` 只走"必然失败"的入参，**从不进入 `mk_format`**；A4 现场
（`format.com` 在"正在快速格式化"后 0xC0000005）恰好落在这段没有本机回归面的路径上。
`test/test_format_image.py` 用一个 **%TEMP% 下的 256 MiB 普通镜像文件**把整条路跑通
（零介质风险、无需管理员）：

```
python windows-format/test/test_format_image.py
# 判据：两次格式化都成功、回调 0%→100%→FINISHED、首扇区 STFS VBR + 0x55AA、
#       偏移 1024 的 STFSLDG1 超级块、重复格式化幂等、非法路径形状仍拒绝
```

实测 **PASS checks=9 failed=0**（2026-11-08）。**它不能替代 VM 卷句柄路径**：
`\\.\X:` 是卷设备，容量/对齐/缓存语义与普通文件不同；A4 的崩溃仍只在 VM 上可判。

### 4.2 现场追踪（`USTFS_TRACE=1`，默认关）

`ustfs_trace()` 在 `FormatEx` 每个阶段追加一行到 `%TEMP%\uStfs-trace.log`
（`tick/stage/lasterr`；不改变任何返回值或盘上字节；文件打不开就静默跳过）。
A4 复现时在**同一用户**环境里设置 `USTFS_TRACE=1` 再跑 `format.com`，最后一行就是判据：

| 最后一行 | 含义 |
|---|---|
| `FormatEx-return` | 我们的 `FormatEx` 已完整返回；崩溃在 format.com/fmifs 侧（去查卷身份/后续查询） |
| `before-finished-cb` | 崩在 FINISHED 回调里（回调 ABI/包形状问题） |
| `mk_format-enter` 之前某步 | 崩在我们的打开/几何/工作区阶段（按 stage 定位） |

这**不是**修复，只是把"我们崩 / 系统崩"变成一次 VM 跑就能读出的可判事实。

## 5. VM 验证计划（尚未执行；不跑 VM 是本轮约束）

| 步 | 操作 | 期望 |
|---|---|---|
| V1 | 装驱动 + `Copy-Item uStfs.dll` | `sc query stfs` RUNNING；System32 下有 uStfs.dll |
| V2 | 造一个未格式化分区（DiskPart `create partition primary`，**不格式化**） | 卷出现在磁盘管理，状态 RAW |
| V3 | `format X: /FS:StFS` | 成功；事后把盘弄回宿主用 `d0_mkfs --verify-only` 判卷结构 |
| V4 | 失败路径：对**已是 NTFS** 的卷跑同一命令 | 明确失败（不得写坏）；`UStfsLastError` 应停在 3/5/7 |
| V5 | 格式化后挂载 + Explorer 浏览 | 能建目录/文件（受名字 32B 限制，见主审计 P0-1） |
| V6 | `Format-Volume -DriveLetter X -FileSystem StFS` | 与 V3 同等结果 |
| V7 | 磁盘管理「格式化」下拉 | **仍不含 StFS**（记录为 Windows 限制，不是回归） |
| V8 | `chkdsk X:` | 明确不支持（不是"通过"） |

## 6. 设计约束（为什么不复制格式化逻辑）

格式化流程只有一份：`tools/d0_mkfs.c` 的 `mk_open_base`/`mk_attach_offset`/`mk_alloc_scratch`/
`mk_bind_meta`/`mk_format`（内部再调 D0 的 `d0_format_layout`/`d0_format_volume` 与 50 的根日志区首建）。
`uStfs.c` 用 **unity 包含**（`#define main ...` 后 `#include "../tools/d0_mkfs.c"`）复用它们：

- 不复制一行逻辑；工具侧改签名 ⇒ 本 DLL **编译失败**（硬红优于静默漂移）；
- 源闭包复用 `tools/build_d0_mkfs.py::source_closure()` ⇒ 与 `d0_mkfs` 同一份依赖解析、每源编译一次；
  另加工具侧链接单元 `tools/stfs_physdisk.c` 与 3ae6c5e 从 `d0_mkfs.c` 拆出的
  `tools/d0_mkfs_gpt_proof.c` / `tools/d0_mkfs_gpt_locate.c`（unity 只含 `d0_mkfs.c`，不带这两源会 lld undefined）；
- 本目录不碰 `40-/30-/20-/50-/D0-` 任何源，也不改 `windows-driver/`。

## 7. 现状与后续

- 已做：导出壳 / 入参校验 / 共享 mkfs 转调 / 失败如实 / 装机 INF / 本机单元测试 / 闸门入口。
- 未做（明确）：`chkdsk`/`Extend`（拒绝）、`quick_format` 差异化、`GetFsFormatOptions`/`GetFilesystemInformation`
  （不导出 ⇒ 系统探测时按"没有选项"处理，不会给错信息）；进度只报 0/100，完成通过 `FmIfsFinished` 回调确认。
- 待 VM 确证：U1/U2/U3（见 §2），以及 `stfs.inf` 在 Win11 上的实际安装效果。

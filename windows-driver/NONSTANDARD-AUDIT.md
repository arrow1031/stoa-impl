# 非标准机制审计（只读提案，待批准后动）

> 口径：**正规实现优先**。下列判定只用三种结论：**(a) 删除** / **(b) 保留为兼容（注释写明仅兼容、主路径不依赖）** / **(c) 替换为标准做法**。
> 范围：`windows-driver/` 与 `windows-format/`。行号以本次审计时为准。

## 一、驱动（windows-driver/stfs_win.c）

| # | 机制 | 位置 | 是否标准 | 判定 |
|---|---|---|---|---|
| D1 | **分区类型应答改写**（把磁盘/分区查询应答里的类型字节改成“可识别”值） | L232-233、L2491-2505、L4219-4241、L4410 | ❌ 非标准：改系统应答、掩盖真实类型 | **(a) 彻底删除**（含注册表读取、补丁完成例程、分发分支） |
| D2 | **合成 `\Device\StfsVolumeN` 充当卷**（非 PnP 设备对象） | 挂载路径 + `StfsWinMountPtPublish` | ❌ 非标准：MountMgr 打不开非 PDO（现场 `ArriveRc=0xC0000008`） | **(c) 替换**：卷设备改为 PnP child PDO（R1），到达/建点都针对该 PDO；现有合成卷仅作为 child 不可用时的**兼容**并注明 |
| D3 | **动态 provider 过滤设备**（ChildVol=0 时用内存设备提供 MOUNTDEV 应答） | `StfsWinDynamicProvider*` | ⚠️ 非标准（非 PnP 的替代通道） | **(b) 保留为兼容**：仅旧路径/回退用，默认由 ChildVol 控制；注释写明“主路径是 child PDO” |
| D4 | **自报 root 设备的 provider 兜底**（`RootSelfReport=2` 时由 provider 调自报） | L2592、L5349、L9395、L9503 | ⚠️ 双路径兜底 | **(b) 保留为部署兜底**：默认 1（FSD 自报）；=2 仅在 PnP 不认 FSD 时使用；注释写明“非主路径” |
| D5 | **路径判别读硬件 ID 字符串**（决定 AddDevice 胜者路径 1/2） | `StfsWinProvRootPath` | ✅ 诊断用，不改变功能 | **(b) 保留**（纯证据），注释写明“只用于归因” |
| D6 | **D36 缓冲三态兜底**（SystemBuffer → MDL → UserBuffer） | L8026、L8764、L8991 | ✅ 标准内核写法（DO_DIRECT_IO/NEITHER 都要处理） | **保留**（不算非标准；建议注释统一措辞为“按传输方式选择”，而非“兜底”） |
| D7 | **MountMgr 有界调用**（超时 + 取消并等待完成） | `StfsWinMountMgrCallBounded` | ✅ 标准防御（避免 worker 持锁挂死） | **保留** |
| D8 | **自证重试**（QUERY_POINTS 3×200 ms） | `StfsWinMountPtPublish` | ✅ 合理（异步落地），但不得以 rc 代替自证 | **保留**（成功仍以 `MountPtSeen=1` 为准） |
| D9 | **单映像双角色**（按服务名分派 FSD/provider） | `StfsWinIsProviderService` | ✅ 标准做法（同一二进制、两个服务） | **保留** |
| D10 | **自报开关/ChildVol/MountPt 等注册表开关** | 多处 Parameters | ✅ 部署配置（非机制） | **保留**，但每个开关注释默认值与回退行为 |

## 二、格式化提供程序（windows-format/uStfs.c）

| # | 机制 | 位置 | 是否标准 | 判定 |
|---|---|---|---|---|
| F1 | **通知对象校验启发式**（可读性 + 槽位可执行性） | `ustfs_is_message_obj` | ⚠️ 防御启发式；正规调用方永远给合法对象 | **(b) 保留为防御**：主路径按契约假定对象合法；启发式只用于“非法输入不崩”，注释写明非规范、误判后果（跳过通知） |
| F2 | **多种字符串形状解码**（WSTRING → UNICODE_STRING → DSTRING → 裸宽串） | `ustfs_pick_wstr` | ⚠️ 只有 WSTRING 是契约；其余是本地旧测试/兼容 | **(b) 保留为兼容**：注释逐条标明“仅兼容，真实路径只会是 WSTRING” |
| F3 | **逐字符可读性检查**（`ustfs_safe_wcopy`） | 同文件 | ⚠️ 兼容兜底用的启发式 | **(b) 保留**：仅服务 F2 的兼容分支 |
| F4 | **`Format` 兼容薄封装**（组 OPTIONS 调主入口） | `Format` | ✅ 标准导出兼容层 | **(b) 保留**，注释“主入口是 FormatEx” |
| F5 | **旧 fs_name 形状拒绝** | `FormatEx` | ✅ 显式拒绝非契约调用 | **保留** |
| F6 | **编译期返回语义变体**（`USTFS_RET_NTSTATUS`） | 文件头 | ❌ 死开关（从未使用，易误读） | **(a) 删除** |
| F7 | **`GetFilesystemInformation` / `GetFsFormatOptions` FALSE 桩** | 导出段 | ⚠️ 契约未公开；FALSE=不支持是标准返回 | **(b) 保留**：注释“不支持即 FALSE，不写半填结构”；若确认调用方不需要可后续 (a) |
| F8 | **`Recover/Chkdsk` 先发 FINISHED(FALSE) 再返回** | 导出段 | ✅ 标准失败语义 | **保留** |
| F9 | **跟踪日志/ABI 自证串**（trace、MsgVtOk/MsgDispN/MsgSkip） | `ustfs_trace`、`UStfsAbiInfo` | ✅ 诊断，不改变行为 | **保留**（注释“诊断专用”） |
| F10 | **`flags` 参数未使用** | `FormatEx` | ⚠️ 契约字段但当前无语义 | **(b) 保留并注释**“v1 无行为，如实忽略”；不得假装处理 |

## 三、执行顺序建议（批准后）

1. **D1 删除**（最小、最明确，且直接触及“不改根子”的边界）；
2. **F6 删除**（死开关，零行为变化）；
3. **D2 → (c)**：等 provider 部署修好、R1 child PDO 出现后，把到达/建点切到 child PDO；旧的合成卷路径保留 (b) 兼容并注释；
4. **F1/F2/F3 注释升级**（只改注释，不动行为）；
5. 其余 (b) 项统一补“仅兼容/非主路径”注释。

> 本文件只做审计与提案；未改任何行为代码。

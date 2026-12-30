# StFS 实现侧（stoa-impl）

StFS 的**实现侧项目块**——与 [`stoa-api-design`](https://github.com/arrow1031/stoa-api-design)（对外
C ABI 规范）平行：**规范仓回答"对外暴露什么"，本仓回答"对内怎么实现"**。

> ⚠️ **激进开发中，暂不保证兼容。** 本仓的磁盘格式、公开结构与行为仍在演进：
> 未标 `FREEZE` 的包随时可能改动，已冻结的包也可能为修缺陷而追加字段。
> 除 `stfs.h` 的 v1 ABI 外，**不承诺任何跨版本兼容**（既不承诺向后，也不承诺向前）。
> 请勿把**唯一一份**数据放在 StFS 卷上；用于评估、试验、对照实现是合适的用法。
>
> **格式口径**：写入只产生 **v2**（唯一格式）；**已退役的 v1 与旧 minor 卷如实拒收**
> （`NOT_SUPPORTED`，不是 `CORRUPT`）；「不许因不完美而拒挂载」只对**本格式**的卷成立。

> ⚠️ **Under aggressive development — compatibility is not guaranteed.** Disk formats,
> public structures, and behavior in this repository are still evolving: packages not marked
> `FREEZE` may change at any time, and even frozen packages may gain fields as defects are fixed.
> Except for the v1 ABI in `stfs.h`, **no cross-version compatibility is promised** — neither
> forward nor backward. Do not store your only copy of any data on a StFS volume; evaluating,
> experimenting, and comparing implementations is the intended use.

## 当前状态（2026-12-02）

**已可用**

- 盘上格式 **v2**（超级块 128 B、双 CRC、三组特性位、预埋区）
- 库侧：v2 卷可格式化、可 RW 挂载、可建表、可读写（用户态已验证写 1 MiB 并读回块链）
- 读路径：范围校验（成本 ∝ 本次读的范围，含最小比例下限）

**尚未打通**

- **Windows 驱动侧的写入**：v2 卷在驱动里**能挂载、能列目录，但写入被拒**
  （可写打开返回 `NOT_SUPPORTED`，驱动随即回退只读；根因已定位在驱动调用 `volume_open` 的参数，正在修）
- 日志根区头在驱动挂载路径上尚未首建（用户态已可建表）

**形态**：单快照、无历史提交；后续以新快照方式更新。

> 设计稿、开发包规范（含各包验收标准）、执行表在 **meta 仓 [`stfs`](https://github.com/arrow1031/stoa)**；
> 本仓只放**代码**与**实现说明**。三者关系：
>
> | 仓 | 权威物 | 受众 |
> | :--- | :--- | :--- |
> | `stfs`（meta） | 设计稿 · 开发包规范 · `AC-*` 验收标准 | 规划、设计评审 |
> | `stoa-api-design` | `stfs.h`（C ABI 单一事实源，编译期断言锁定） | 调用方、绑定层 |
> | **`stoa-impl`（本仓）** | **各包实现代码 + 构建/验收脚本 + 实现说明** | 实现者、集成方 |
>
> 签名不一致时以 `stfs.h` 为准；行为以设计稿为准；二者冲突则提出裁定，不各自解释。

---

## 包清单与状态

编号与 meta 仓的 `StFS开发包/` 一一对应（同名前缀），本仓目录即"该包的实现"。

| 包 | 职责 | 依赖 | 状态 |
| :--: | :--- | :--- | :--- |
| **20** | [兼容层与安全路径](20-兼容层与安全路径/) | 10 | 已实现，接口趋于稳定（可能为修缺陷追加字段；格式/ABI 不保证兼容）：`AC-20.1`~`AC-20.13` 全通过（**302 项检查**）；含 **S2 加性扩展**（按分区起始偏移打开 + 按设备自述块大小换算，已有真固件取证） |
| **30** | [存储抽象层](30-存储抽象层/) | 10, 20 | 已实现，接口趋于稳定（可能为修缺陷追加字段；格式/ABI 不保证兼容）：`AC-30.1`~`AC-30.10` 全通过（**834 项检查**）；变异测试 11/11；含**尾巴批**加性扩展（盘面区域划分 `stfs_st_zone_plan()` + 簇级坏道查询） |
| **05** | [API装配层](05-API装配层/)（对外面装配点：`stfs_query_interface` / `stfs_library_info` / 成员接线） | 10, 20, 30, 40, 50 | ✅ **本期新建并冻结**：装配点 + 两支入口 + 3 条有牙负对照全过（**42 个成员**；未装配者**显式**为 `NULL` 并逐条登记）；变异 **6/6**；**已上 aarch64 客机**（弱内存序载体，门禁第 35 步） |
| **40** | [元数据引擎](40-元数据引擎/)（CoW、事务、总账、快照、子卷） | 10, 30 | 已实现，接口趋于稳定（可能为修缺陷追加字段；格式/ABI 不保证兼容）：**782 项检查**；变异 14/14；**已上真固件**（总账装载 + 只读挂载 + 降级可见） |
| **50** | [日志体系与恢复](50-日志体系与恢复/)（三层日志、检查点、升降层、重放） | 10, 40 | 已实现，接口趋于稳定（可能为修缺陷追加字段；格式/ABI 不保证兼容）：**584 项检查**；变异 **34/34**；`AC-50.1`~`.11` 全 `[x]`；**已上真固件**（检查点/中断/重放、`AC-50.10` 计时锚点、`AC-50.11` 分片读故障注入 ＋ 收尾批的**片内坏道**粒度与**量尺回绕补偿**）；`AC-50.4` 的"分配序列检查"由 **50×70 集成批**收口 |
| **60** | [跨文件区](60-跨文件区/)（待分发队列、后台分发、移交裁定） | 10, 50 | 已实现，接口趋于稳定（可能为修缺陷追加字段；格式/ABI 不保证兼容）：`AC-60.1`~`AC-60.12` **12/12**；真机接线已证（按文件夹聚合批次 + 写序按 LBA 升序 + 不落盘负对照） |
| **70** | [文件块与分配](70-文件块与分配/)（文件夹块、预留、间隔、增长、回收） | 10, 40 | 已实现，接口趋于稳定（可能为修缺陷追加字段；格式/ABI 不保证兼容）：`AC-70.1`~`AC-70.14` **14/14**；真机接线已证（迁入写回调真搬簇、真卷读回逐字节一致） |
| 80 | 翻译层与热缓存（请求转译、责任主体缓存、读路径分级） | 10, 50 | ⏳ 待开发（**D 面首包**） |
| 90 | 程序文件夹优化（程序标记、块内分区、类型识别） | 10, 70, 80 | ⏳ 待开发 |
| A0 | Windows 集成层（WinFsp/Dokany 挂载、IRP 翻译；**S3 原生验收终点**） | 10, 80 | ⏳ 待开发 |
| **B0** | [EFI 只读驱动](B0-EFI只读驱动/)（UEFI 协议、三阶段引导、交接） | 10, 20 | ✅ 第一批 + 第二批（收口批）已实现：`AC-B0.1`~`.7`、**`.12`、`.13` 达标**（宿主 **155** 项 / 静态 **22** 项 / 真固件 **32** 项，全 0 失败）；`.8`~`.11` 未具备（依赖 `80`/`A0`） |
| **D0** | [卷与分区管理](D0-卷与分区管理/)（分区表读写、建/删/调、格式化入口） | 10, 20, 30 | ✅ **31/31 收口**：S1 **159 项检查**；`AC-D0.24` 格式化入口（**摆位**经包 20 的布局唯一实现点、**卷结构产出**委托包 40）与 `AC-D0.25` 真机字面闭环（**D0 产出的卷** → 20 按偏移打开 → 30/40 读同一份事实）**均已落地**，真固件 `vm_smoke` **290 项 / 0** |
| C0 | NAND 可选缓存 | — | ⏸️ 二期冻结，不实现 |

开发环节（见 meta 仓 `StFS开发包/README.md`）：
**一期·环节1** 只读最小可跑（20 → 30 → 40）→ **环节2** 写入路径（40 → 50 → 70 → 60）
→ **环节3** 集成与优化（80 → A0 → 90 → B0）。

---

## 怎么构建与验收

> 兼容性状态见文首警示：**可构建、可验收、可获得证据，但不保证跨版本兼容**。

```bash
git clone https://github.com/arrow1031/stoa-impl.git
cd stoa-impl
git submodule update --init          # 取 stfs.h（fs-api-design 子模块，指针即 ABI 版本钉）

# 依赖：Python 3.8+ 与 zig（ZIG 环境变量 / PATH / <仓库根>/.tools/ziglang/）

python verify/run_all.py             # 全部实现包：构建 + 验收 + 合练 + L1 真实镜像端到端（**推荐入口**；变异不在此脚本内）
python verify/gate_all.py            # **36 步总门禁**（含 aarch64 弱内存序载体步 `vm_arm.py`）：依赖权属 / 共存矩阵 / 前置自检 / 各包 build / 冻结核验 / 变异 / 质量扫描 …
python verify/check_deps.py          # 跨包依赖方向 A~F
python verify/check_deps.py --link-smoke   # 追加"合并链接冒烟"（各包能否编进同一个二进制）
python verify/header_coexist.py      # 公开头两两共存矩阵 + API 符号遮蔽扫描
python verify/quality_scan.py        # 纸面完成 / 冻结记录形式 / BOM
python verify/vm_smoke.py            # L2 真固件冒烟（QEMU + OVMF + 真镜像，当前 **290 项 / 0 失败**）
# 或单包：
python 20-兼容层与安全路径/build.py --clean
```

> ⚠️ **`vm_smoke.py` 里有计时断言**（"单次簇读 50–2000 µs/次"）⇒ 跑它时**不要并发跑重构建**，
> 否则会因抢 CPU 判**假红**；并且**一次只起一个 guest**（OVMF 输出文件名有竞态，先删再起会丢日志）。

单包 `build.py` 的六个阶段（任一失败即非零退出）：

| 阶段 | 内容 |
| :--- | :--- |
| 1 | 实现文件主机编译（C11 `-Wall -Wextra -Werror`，零告警） |
| 2 | 链接测试可执行文件 |
| 3 | 运行该包 `AC-*` 验收测试 |
| 4 | UEFI freestanding 编译 + **对侧平台交叉链接**（Windows 宿主交叉链 Linux 版，反之亦然） |
| 5 | 无动态分配（目标文件符号串扫描）+ 无断言（实现源码扫描） |
| 6 | 头文件 C11 与 C++17 双编译 |

> 为什么构建脚本用 Python：Windows PowerShell 5.1 会把**无 BOM 的 UTF-8 脚本按 ANSI 解析**
> （中文注释/消息会解析出错），同一份脚本在 CI 的 Linux 上又要能跑；Python 源码默认
> UTF-8，无此陷阱，且与本项目 API 仓的 `verify/*.py` 工具风格一致。

---

## 目录结构

```
stoa-impl/                       # 下例只展开 verify/ 与前两个包示意；其余包同构（说明见各包内 README）
├── verify/
│   ├── stfs_pkg.py              # 共享库：六阶段构建 + 冻结前六类核验（声明式 PackageSpec）
│   ├── run_all.py               # 聚合入口：遍历实现包，逐个跑其 build.py
│   ├── gate_all.py              # 36 步总门禁（共享设施，统筹所有；含 aarch64 步）
│   ├── header_coexist.py        # 公开头共存矩阵 + API 符号遮蔽（防"同名不同类型"的静默错位）
│   ├── check_deps.py            # 跨包依赖方向 A~F（+ --link-smoke）
│   ├── vm_smoke.py              # L2 真固件冒烟（QEMU + OVMF + 真镜像）
│   ├── 反面案例/                 # 已发生的真实错法（如 D-70 重定义冻结 API 类型）
│   └── template/                # 新动作骨架（照抄即可开工，见其 README）
├── tools/                       # 共享工具：tools/stfs_image（建镜像）、tools/vm/（真机取证器具）
├── .github/workflows/verify.yml # CI：ubuntu-latest + zig + Python
├── fs-api-design/               # 子模块 → stoa-api-design（提供 stfs.h，指针即 ABI 版本钉）
└── 20-兼容层与安全路径/          # 动作 20（已冻结）
    ├── FREEZE.md                # 冻结记录：基准 / 证据 / 已知边界 / 变更策略
    ├── README.md                # 实现说明（决策记录、格式 v2、边界与不做的事）
    ├── build.py                 # 适配器（声明 SPEC，逻辑在 verify/stfs_pkg.py）
    ├── verify_freeze.py         # 适配器（同上，与 build.py 共用同一份 SPEC）
    ├── safepath.c               # 七个入口 + 错误处理
    ├── safepath_crc32c.c        # CRC32C（SSE4.2 硬件 + 表驱动回退）
    ├── safepath_platform_user.c # 用户态包装（Windows / POSIX）
    ├── safepath_platform_uefi.c # UEFI 包装（EFI_BLOCK_IO_PROTOCOL）
    ├── safepath.h               # 设备描述符与包内公共接口
    ├── stfs_disk_layout.h       # 磁盘格式 v2（总账/引导表/事件记录布局）
    ├── safepath_uefi_types.h    # 最小 EFI 类型
    └── test/                    # AC 测试 + 错误注入设备 + 卷构建器
└── 30-存储抽象层/                # 动作 30（已冻结；依赖 20 的冻结面）
    ├── FREEZE.md                # 冻结记录
    ├── README.md                # 实现说明（格式追加、几何、决策 R-1~R-7、边界）
    ├── build.py                 # 适配器（includes / link_only 声明跨包依赖）
    ├── verify_freeze.py         # 适配器（同上）
    ├── storage.c                # 设备管理、簇/字节 IO、读错误写修复、保留闸门、批量与 ring
    ├── storage_crc.c            # 簇头 CRC32C 与小端读写（CRC 本体复用包 20）
    ├── storage_badsector.c      # 分片式坏道位图（缓存/世代号/写穿）+ 上报与重扫
    ├── storage_smart.c          # S.M.A.R.T. 归一化、阈值与事件上报、NAND 冻结桩
    ├── storage.h                # 几何/上下文/接口 + 包内共享符号
    ├── stfs_storage_layout.h    # 磁盘格式 v2 追加（簇头 + 坏道位图）
    └── test/                    # AC 测试 + 错误注入设备（坏道列表 / LBA 轨迹 / SMART 桩）
```

**动作 20 的冻结范围**：`safepath*.c/.h`、`stfs_disk_layout.h`、`safepath_uefi_types.h`、
`test/`（行为与磁盘布局，见 `FREEZE.md`）。
**动作 30 的冻结范围**：`storage*.c`、`storage.h`、`stfs_storage_layout.h`、`test/`
（见该包 `FREEZE.md`）。
`verify/stfs_pkg.py`、`verify/run_all.py`、各包的 `build.py`/`verify_freeze.py` 属**共享工程设施**，
可随基础设施演进——但演进后必须继续证明同一批 `AC-*` 全绿。

---

## 新增实现动作（下一个动作怎么开工）

骨架在 [`verify/template/`](verify/template/)（含开工清单与继承纪律）：
建同名包目录 → 复制两个适配器并改写 `SPEC` → 写实现与测试 → `python verify/run_all.py`
→ 在 meta 仓把完成的 `AC-*` 标 `[x]` → 两仓各自提交、父仓 `submodule-bump` 钉指针。

新包**不需要再写构建逻辑**：六阶段与冻结核验都由 `verify/stfs_pkg.py` 提供；
目录名匹配 `^\d{2}-|[A-D]0-` 即被 `run_all.py` 自动纳入（`D0-卷与分区管理` 即按此纳入）。
包发现的唯一权威是 `verify/stfs_pkg.py` 的 `iter_pkg_dirs()` / `is_pkg_dir()`（`run_all` / `gate_all` /
`lib_e2e` / `quality_scan` 共用，不再各抄正则）；唯一的排除口是 `INDEPENDENT_PROTOTYPE_DIRS`
登记表——只罩住**尚未准入、既无 SPEC 又无 verify_freeze.py** 的独立原型（现为 `C0-压缩引擎`）。
`check_deps.py` 每次强制：登记项一旦长出 SPEC 或 verify_freeze.py 就必须撤登记（半准入 = 红），
登记过期也红——所以规则仍是「实现包必须有 SPEC 与冻结核验」。
依赖前序包时，在 `SPEC` 里声明 `includes`（跨包 `-I`）与 `link_only`
（只参与测试链接、不算本包交付面的别包源）即可——两者都是包 30 引入的共享设施字段。

---

## CI 说明（私有子模块的凭据）

`stfs.h` 在**私有**仓 `stoa-api-design` 里，CI 需要一个能读它的凭据。本仓采用
**只读 deploy key**（权限最小，不用 PAT）：

1. 本地跑一次（幂等，可重复执行）：
   ```bash
   # 在 meta 仓根目录
   python gh/ghctl.py ci-deploy-key \
       --from-repo arrow1031/stoa-api-design \
       --to-repo   arrow1031/stoa-impl \
       --secret-name NXFS_API_DEPLOY_KEY
   ```
   它会：生成 ed25519 密钥对 → 给 `stoa-api-design` 加**只读** deploy key →
   把私钥写进本仓 Actions secret `NXFS_API_DEPLOY_KEY`（全程不回显私钥）。
2. 之后 `push` / PR / 手动触发都会跑 `python verify/run_all.py`。

CI 侧实现：主仓用默认 `GITHUB_TOKEN` 检出，ABI 仓用该 deploy key **单独 SSH 克隆**
到 `fs-api-design/`（主机密钥运行期从 GitHub 官方 `meta` 接口取，`StrictHostKeyChecking=yes`，
不做 TOFU）。因此 `.gitmodules` 仍是 HTTPS——**本地开发照旧用你的 git 凭据，
无需配置 SSH**。

未配置该 secret 时，CI 会在第一个步骤以可操作提示失败（不会静默跳过验收）。

---

## 实现侧纪律（所有包共同遵守）

- **`stfs.h` 是唯一 ABI 事实源**：实现只 include，不改写、不复制、不"顺手修正"。
- **安全路径（L4）五条禁令**：零动态分配 / 零阻塞 / 零递归 / 零断言 / 零复杂状态机。
- **规格冲突不自行解释**：接口以 `stfs.h` 为准、行为以设计稿为准，仍冲突则提出裁定并记录
  （示例见 [包 20 README 的 R-1 记录](20-兼容层与安全路径/README.md)）。
- **验收标准只增不改**：完成一项在 meta 仓该包标记 `[x]`，不删除原条目；ID 沿用包号前缀。
- **磁盘格式只在包内定义一次**：格式常量/结构由所属包的头文件给出（如包 20 的
  `stfs_disk_layout.h`），后续包引用，不自建副本。
- **冻结包的任何源/头/测试变动都要按该包 `FREEZE.md` 追加追记**，并重跑全量门禁；
  判据/阈值的**口径变更不靠改判据完成**，走裁定流程，且**只增不减**。
- **证据数字必须抄自该提交内的实测打印**（不许手算、不许抄中间态）；"首批"类历史记录只追加、不覆盖
  ——实测教训：曾把"最后一轮改动**之前**"的中间数字写进冻结节，整批数字与实物不符。
- **块大小一律取设备自述**：真机实测同一台机器 OVMF `vvfat` 报 **2048**、StFS 裸盘报 **512**
  ⇒ 任何地方不许假设 512；换算的唯一所有者是包 20（`10-公共约定.md` §16）。
- **公开头两两必须能共存于同一编译单元**：`verify/header_coexist.py` 是机器判据——
  同名不同类型的分叉，编译器与链接器**都抓不到**（拆成两个 TU 就完全不报错），会静默写错别人的字段。

## 许可证

Apache-2.0（见 [`LICENSE`](LICENSE)），与 API 仓一致。

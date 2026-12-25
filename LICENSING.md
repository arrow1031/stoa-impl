# 许可证（LICENSING）

本仓库整体以 **Apache License 2.0** 发布，全文见根目录 [`LICENSE`](LICENSE)。

## 单文件标注

每个源文件头部以 SPDX 标识符声明其许可：

```
SPDX-License-Identifier: Apache-2.0
```

**未写 SPDX 的文件**视为遵循根 `LICENSE`（Apache-2.0）。

## 第三方组件

本仓库**不内置**第三方源码。构建期依赖各自遵循其原始许可，不以本仓库的许可覆盖：

| 依赖 | 用途 | 许可 |
| --- | --- | --- |
| EDK2 / OVMF | B0-EFI 只读驱动的**头文件与构建期库** | BSD-2-Clause-Patent（EDK2 原始条款） |
| zig | 构建工具链 | MIT |
| Windows WDK / SDK | Windows 驱动与用户态构建 | Microsoft 自有条款 |

若将来引入第三方源码，须在 `THIRD-PARTY.md` 登记来源、版本与许可原文。

## 为什么不在 B0 目录放 BSD-2 标签

`B0-EFI只读驱动` 使用 EDK2 的**头文件与链接期库**，但其中的 `.c/.h` 是本项目自己编写的代码，
因此按本仓库统一许可（Apache-2.0）标注；EDK2 上游代码的许可不受影响（本仓库不内含其源码）。
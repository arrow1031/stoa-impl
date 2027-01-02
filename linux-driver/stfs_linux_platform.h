/* SPDX-License-Identifier: GPL-2.0 */
/*
 * StFS Linux 薄层 —— 路 A 平台面（**债务 D1/D2 的唯一落点**）
 *
 * Lead 裁定（2026-11-11 夜 + 人类补充）：
 *   「设备/IOCTL 管路归水泥，但**仅限 Windows 侧**」；API **不新增**设备通道。
 *   ⇒ Linux 没有水泥，设备绑定只能由薄层自己做（路 A），登记为**已知违规/技术债**，
 *     收口路径 = 将来水泥的 Linux 对等物。
 *
 * 铁律 3 的边界：库是平台无关的；**本文件是全仓唯一允许「薄层 include 库内部头」的地方**，
 * 且只允许进本文件的这几个（20 设备契约 / 30 存储上下文 / 40 元数据上下文 /
 * 50 日志上下文 / 05 渗透桥），每一个都有对应的裁定与债务行（见下）。
 * 判据脚本 C05 会强制：其它 .c 里出现这三个 include 即红。
 *
 * 收口时（D1/D2 还清）本文件整体删除，stfs_linux.h 改回只 include "stfs.h"。
 */
#ifndef STFS_LINUX_PLATFORM_H
#define STFS_LINUX_PLATFORM_H

/* ① 设备契约：stfs_sp_device_t 与 read/write/capacity/discard 签名（safepath.h:70-79,151-165） */
#include "safepath.h"
/* ② 存储上下文：stfs_st_context_t.safe.device（storage.h:334） */
#include "storage.h"
/* ③ 元数据上下文：ctx_storage 的真实类型与尺寸（meta.h:1449-1459） */
#include "meta.h"
/* ④ 日志体系：裁定 4 要求挂载路径调 replay（journal.h 的 ctx_bytes/attach_storage_ex/
 *    open_ex/replay_timed）。**这是 D1 债务从 3 个包扩到 4 个包的落点**——
 *    收口方案见报告 §11.9 的 G11（`volume_recover` 进 API），届时删掉本行。
 *    ★ 仅当 STFS_LINUX_WITH_RULINGS 打开时才需要；关着时不引入，保持 T20 的编译面最小。 */
#ifdef STFS_LINUX_WITH_RULINGS
#include "journal.h"
/* ⑤ 装配层（05）的渗透桥：40 的调度一跳要 read/note 两个回调，而这对回调**只有 05 能实现**
 *    （40 不 include 50，journal.h 在那儿根本编不过）。
 *    ★ **这是 D1 债务从 4 个包扩到 5 个包的落点**（2026-11-13 A3）——收口方向与 G11/G12 同族：
 *    内核表加一个 idle/penetrate 成员，届时删掉本行。 */
/* os-nav: 这一行是**跨包伸手**（形状 S5），按判据不算「互译」也不算「设计」——
 *   它是 D1 债务的落点：40 的调度一跳要 read/note 两个回调，而这对回调只有 05 能实现，
 *   40 不 include 50（journal.h 在那儿编不过），于是 Linux 壳直接把 05 的包内头引了进来。
 *   归属=待定：收口方向已写死（内核表加 idle/penetrate 成员后删掉本行，见 G11/G12 同族），
 *   在那一版契约落地前删了它，这条链就编不过 —— 所以它是「有出路、但出路要人拍」的旁路。
 *   判据：STFS_LINUX_WITH_RULINGS 关着时不引入（本节如此），因此它不在任何默认构建里。 */
#include "footprint_internal.h"
#endif

#endif /* STFS_LINUX_PLATFORM_H */

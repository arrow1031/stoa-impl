/*
 * stfs_progdetect_internal.h —— 包 90 的**包内 SPI**（不进公开面）
 * ============================================================================
 * 为什么有这个头（2026-11-13 表面收窄裁定）：
 *   `stfs_prog_mark_entry_type()` 是「三态标记 → 父日志条目 1 B `type` 字段」的**唯一映射点**，
 *   但它的**唯一合法消费者是写 `type` 字节的那一方 = 包 40**；而包 40 在 90 **下方**
 *   （`COORDINATION.md` §1.1「依赖只允许向上」）⇒ 不得 include 90 的公开头；包 05 也**没有参数通道**
 *   （`stfs_meta_dir_create()` 只收 `program_folder_set` / `program_folder` 两个 0/1，不收三态→字节的结果）。
 *   ⇒ 库内库外**都不存在合法消费者** ⇒ 声明从公开头挪到这里。
 *   正确形态（将来）：40 的写入面接受 `type` 字节、由 05 传值；那时本头可删。
 *
 * 判据：`verify/header_surface.py` 的 `*_internal.h` **不计入公开面**（Lead 2026-11-13 裁定 A）。
 * 使用者：`mark.c`（实现本体 + `mk_mark_valid()` 薄包装）、`test/test_entry_wire.c`（落盘侧用例）。
 *
 * 三态取值域与包 50 的 `type` 同值域这条**契约**仍钉在公开头 `stfs_progdetect.h` 的三条编译期断言里，
 * 本头只承载"映射函数"这一条声明 —— 契约公开、实现内聚。
 */
#ifndef STFS_PROGDETECT_INTERNAL_H_INCLUDED
#define STFS_PROGDETECT_INTERNAL_H_INCLUDED

#include "stfs_progdetect.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 三态标记 → 父日志条目的 `type` 字节（**落盘侧的唯一映射点**；`AC-90.1`~`.5` 落盘侧）。
 *
 * 合法标记（`STFS_PROG_MARK_*`）⇒ `STFS_OK` 且写 `*out_type`；
 * 其余取值 ⇒ `STFS_ERR_INVALID_ARG` 且**不写** `*out_type`（不猜测、不夹取）。
 *
 * 反向（字节 → 标记）**不另立函数**：读回时用本函数比对即可 —— 两个方向的表各自维护
 * 就是漂移的温床（§H.2 单一真源 / §14.4）。 */
stfs_status_t stfs_prog_mark_entry_type(uint32_t mark, uint8_t *out_type);

#ifdef __cplusplus
}
#endif

#endif /* STFS_PROGDETECT_INTERNAL_H_INCLUDED */

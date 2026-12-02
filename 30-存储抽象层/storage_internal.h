/* storage_internal.h — 包 30 的**包内 SPI**（不进公开 ABI）
 * ============================================================================
 * 这个头是本包的**第一个内部头**（2026-11-13「公开面收窄批」建立）。
 *
 * 为什么需要它：本包的公开头 `storage.h` 长期同时承载两类东西 ——
 *   ① **对外面**（40/50/70/80/05 真的要调的入口）；
 *   ② **包内 SPI**（只被本包自己的 `.c` 复用、库外零消费者的原语）。
 * ② 类寄生在公开头里，后果不是"多几个符号"，而是**可见性高于实际需要**：
 * 上层看到 `stfs_st_batch_run` 就会以为自己该"拼批"，从而绕过它自己的提交点
 * （判据与举证见 `STFS-COORD/15-C债务裁定-lib-20-30.md`）。
 *
 * 纪律：
 *   · 本头**不是**公开 ABI：不进 `SPEC.headers`、不进 UAPI、不保证跨包稳定；
 *   · **谁用谁 include**（本包实现文件 + 本包测试）；跨包 include 它就是**越界**，
 *     应改用 `storage.h` 的公开入口（例如批量提交用 `stfs_st_batch_run_and_discard`）；
 *   · 声明搬家**不改实现、不改签名**（FREEZE 有"表面收窄"记录）。
 * ========================================================================== */
#ifndef STFS_STORAGE_INTERNAL_H
#define STFS_STORAGE_INTERNAL_H

#include "storage.h"   /* 参数里的 stfs_st_batch_op_t / stfs_st_batch_result_t /
                        * stfs_ring_* / stfs_st_discard_result_t 都是公开类型 */

#ifdef __cplusplus
extern "C" {
#endif

/* ==========================================================================
 * 11（内部）. 批量提交原语
 * ========================================================================== */

/**
 * 顺序执行一批操作（**严格按数组顺序落盘**，不重排——机械盘寻道抖动的
 * 反面就是对"顺序"的承诺；AC-30.8 用设备侧 LBA 轨迹验证）。
 *
 * **为什么在内部头**：库外三条写路径各自持有提交点（40 用 `stfs_st_write` + flush、
 * 50 用 `stfs_st_cluster_write` + flush、80 数据面走 ring 变体）⇒ 本原语的库外消费者
 * 为 0，它只被本包的 `stfs_st_batch_run_and_discard()`（S2 主入口）与
 * `stfs_st_batch_run_ring()` 复用。**上层要批量提交，请用公开入口
 * `stfs_st_batch_run_and_discard()`**（顺序由函数体钉死，不靠调用方自觉）。
 */
stfs_status_t stfs_st_batch_run(stfs_handle_t handle, const stfs_st_batch_op_t *ops,
                                uint32_t count, uint32_t flags,
                                stfs_st_batch_result_t *out);

/**
 * 把 ring 槽位载荷翻成批量操作的**回调**（opcode 表属 L3/包 80，不在本层）。
 * `payload` 指向已校验过 CRC 的槽位载荷副本，长度 `payload_len`。
 */
typedef stfs_status_t (*stfs_st_slot_decode_fn)(void *cookie,
                                                const stfs_ring_slot_t *slot,
                                                const uint8_t *payload,
                                                uint32_t payload_len,
                                                stfs_st_batch_op_t *out_op);

/**
 * 消费 ring 中已提交的槽位并顺序落盘。
 *
 * 规则（10-公共约定 §7）：
 *   - 只执行 `state == COMMITTED` 的槽位；`WRITING` 表示生产者尚未发布，
 *     扫描遇到它即停止本批（不越界读取未提交内容）；
 *   - 执行前用槽位 `crc32c` 校验载荷完整性，不符者**拒绝执行**并计入
 *     `crc_mismatch`（不得执行未校验的载荷）；
 *   - 执行完置 `ACKED`，`acked_seq` 取本批已确认的最高序号——它**可跳跃**
 *     （被跳过的序号不会被"补齐"）。
 *
 * v1 为单线程（10-公共约定 §10 的安全默认）：本层按普通读写访问状态字段，
 * 不引入原子操作；跨进程 ring 的屏障语义属未定项，本层不发明。
 *
 * **为什么在内部头**：数据面（包 80）的 ring 接线尚未落地，库外消费者为 0；
 * 本包测试用它验 ring 语义（AC-30.8）。
 */
stfs_status_t stfs_st_batch_run_ring(stfs_handle_t handle, stfs_ring_header_t *ring,
                                     uint32_t max_ops, uint32_t flags,
                                     stfs_st_slot_decode_fn decode, void *cookie,
                                     uint8_t *payload_buf, uint32_t payload_buf_len,
                                     stfs_st_batch_result_t *out);

/* ==========================================================================
 * 8b（内部）. 按簇丢弃原语
 * ========================================================================== */

/**
 * 按**簇号**批量下发 discard（**低级入口**，同样要求"已提交"，见 `storage.h` 的
 * `stfs_st_discard_range()` 调用方契约）。
 *
 * 合并规则：只合并**在给出的顺序上相邻且 LBA 连续**的簇（`clusters[i+1]` 紧接
 * `clusters[i]`）——不排序、不改写调用方数组、不分配内存（`INV-2`）。
 * 因此：以**升序**给出 ⇒ 合并最大化（N 个连续簇 = 1 段）；乱序给出 ⇒ 结果**仍然
 * 正确**（每个簇都会被丢），只是段数变多。越界簇计入 `skipped` 并继续（不中断）。
 *
 * **同样适用 `stfs_st_discard_range()` 的调用方契约**：簇必须已由 70/40 归还并提交；
 * 本函数不校验"这簇是否真的空闲"（本层没有空闲位图），也**不改变任何分配状态**。
 *
 * **为什么在内部头**：库外唯一合理的消费者是 70 的回收路径，而它必须走顺序安全的
 * 主入口 `stfs_st_batch_run_and_discard()`（本函数正是其内部实现）；05 的 `ea_discard`
 * 走的是扇区级的 `stfs_st_discard_range()`。公开它等于鼓励"先提交、后手工按簇丢"的
 * 两步分离——那正是 S2 要消灭的形态。
 */
stfs_status_t stfs_st_discard_clusters(stfs_handle_t handle, const stfs_cluster_t *clusters,
                                       uint32_t count, stfs_st_discard_result_t *out);

#ifdef __cplusplus
}
#endif

#endif /* STFS_STORAGE_INTERNAL_H */

/*
 * map3_internal.h — 40 包内共享面：map3（CKI4 压缩映射）在 file.c ↔ ledger.c 之间的
 *   （1）簇段读数点 stfs_meta_file_chunk_runs（快照/COW 克隆 retain/release 与占用集的唯一读点）；
 *   （2）task-245 变异负对照宏（默认 0；仅测试变异自证用，禁止在交付构建里置 1）。
 * 不属对外契约（内部头，登记在 build.py 的 SPEC.internal_headers）。
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef STFS_MAP3_INTERNAL_H
#define STFS_MAP3_INTERNAL_H

#include "meta.h"

/*
 *   STFS_FCM_MUT_WALK_SKIP_CHUNK         ledger walker 不报 map3 的 table/data extent（快照/克隆 pin 必红）
 *   STFS_FCM_MUT_PACK_REFUSE_CHUNK       pack 收纳候选排除 map3（map3 收纳判据必红）
 *   STFS_FCM_MUT_PACK_SKIP_CHUNK_RELEASE 收纳换版提交后不释放旧 map3 段（泄漏判据必红）
 */
#ifndef STFS_FCM_MUT_WALK_SKIP_CHUNK
#define STFS_FCM_MUT_WALK_SKIP_CHUNK 0
#endif
#ifndef STFS_FCM_MUT_PACK_REFUSE_CHUNK
#define STFS_FCM_MUT_PACK_REFUSE_CHUNK 0
#endif
#ifndef STFS_FCM_MUT_PACK_SKIP_CHUNK_RELEASE
#define STFS_FCM_MUT_PACK_SKIP_CHUNK_RELEASE 0
#endif

/* ★task-245：map3 文件头引用的两段簇（CKI4 表段 / 数据段）—— 唯一实现点在 file.c。
 *   给 ledger walker（快照 / COW 克隆的 retain/release + 占用集）用；**不需要文件尺寸**：
 *   表段簇数从 CKI4 头 + 各 chunk 描述符的 index_bytes 直接推出（页数在 blob 长度里）。
 *   头/描述符/区间不自洽 ⇒ CORRUPT；调用方按 strict/冻结视图口径决定上浮或跳过。 */
stfs_status_t stfs_meta_file_chunk_runs(stfs_meta_context_t *ctx, const stfs_meta_file_head_t *fh,
                                        stfs_cluster_t *out_table_first, uint32_t *out_table_clusters,
                                        uint64_t *out_data_first, uint32_t *out_data_clusters);

#endif /* STFS_MAP3_INTERNAL_H */
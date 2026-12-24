/*
 * chunk_write_internal.h — v4 压缩卷的**压缩写侧最小切片**（可移交块的生产者）
 * ============================================================================
 * 形状（Lead 裁定 2026-12-16「task-163 写侧 → 调度 → 移交」三卡顺序的第一卡）：
 *   **显式发起** → 读原文 → 压缩 → **写新块（不动原文）** → 读回校验 → 标记「可移交」。
 *   本模块只做这五步里的「压缩 + 产块 + 自证 + 打标」：
 *     · 不发作业、不看空闲、不决定何时压（调度卡）；
 *     · **不删原文**、不释放旧块、不做提交点（移交卡）；
 *     · 不碰 40/30/05/B0/Linux、不碰卷头、不发明分配器：调用方给原文缓冲与目标缓冲。
 *
 * 产出的三样东西必须与 `chunk_read.c` 的**同一份格式**逐字节对得上（否则解压读读不回来）：
 *   ① data run：全部页紧排（压缩页 ≤4088；raw 页按 P4 invariant 必要时补 ≤7 B 对齐 padding）；
 *   ② chunk table（CKI4）：32 B 头 + 24 B/chunk 描述符 + 每 chunk 一个 CIX4 blob，紧排且 CRC 同口径；
 *   ③ 索引 blob 用 `stfs_ci_encode()` 生成（不自己拼字节：格式只有一处实现）。
 *
 * 判据（本卡）：省簇比例 ≥25%（高压缩比样本）；**不可压缩数据如实报 0 且不产块**（不假装压了）；
 *   页对齐 4 KiB 读放大 ≤2 簇；产块必须过**读回校验**（逐页逐字节比对）才许打 `handoff_ready`。
 *
 * 「可移交」的定义（本卡只打标，不做移交）：`stfs_cw_result_t.handoff_ready == 1` 当且仅当
 *   ① 产块完成、② 读回校验逐页通过、③ 省簇比例达到门槛。移交卡拿这条标 + `source_crc32c`
 *   去绑定「这个新块确实是这份原文的压缩表示」，然后才允许删原文。
 *
 * 变异负对照（默认 0；仅测试变异自证用，禁止在交付构建里置 1）：
 *   STFS_CW_MUT_SKIP_VERIFY        跳过读回校验（直接打 handoff）⇒ 校验判据必红
 *   STFS_CW_MUT_WRITE_INCOMPRESSIBLE 省簇不达标也照样产块 ⇒ 不可压缩判据必红
 *   STFS_CW_MUT_NO_PADDING         省掉 raw 页的 ≤7 B 对齐 padding ⇒ 读放大判据必红
 *   STFS_CW_MUT_GATE_IGNORE_INCOMPAT 卷闸门忽略未知 incompat 位 ⇒ 三端拒读判据必红
 *
 * 边界（本卡明确不做）：自动发起/空闲调度、移交（删原文/释放旧块/提交点）、40 文件头 map3、
 *   卷头 v3/v4 落地、三端接线、盘上格式冻结、ABI/能力位变更。本模块没有任何产品路径消费者。
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef STFS_CHUNK_WRITE_H
#define STFS_CHUNK_WRITE_H

#include <stddef.h>
#include <stdint.h>

#include "chunk_index_internal.h"

/* 返回码：0 = 产块成功；1 = **如实跳过**（不产块，缓冲被清零）；负值 = 失败（不产块）。 */
#define STFS_CW_OK                  0
#define STFS_CW_SKIP                1   /* 省簇不达标：不产块、不留半块（不是错误） */
#define STFS_CW_ERR_BAD_ARG        -1   /* 空指针 / 缓冲太小 / K 非法 / 门槛非法 */
#define STFS_CW_ERR_CORRUPT        -2   /* 读回校验失败：产出与原文不符 ⇒ 丢弃 */
#define STFS_CW_ERR_NOT_SUPPORTED  -3   /* 参数化不支持（例如 K=8 且超过本实现的条目上限） */
#define STFS_CW_ERR_NO_SPACE       -4   /* 调用方给的 data/table 缓冲不够（见 stfs_cw_*_bytes_*） */
#define STFS_CW_ERR_WORKSPACE      -5   /* LZ4 工作区为空/太小/未 4 字节对齐 */

#define STFS_CW_PAGE_BYTES          STFS_CI_PAGE_BYTES   /* 4096 */
#define STFS_CW_PAGE_SHIFT          STFS_CI_PAGE_SHIFT   /* 12 */
#define STFS_CW_CLUSTER_PAYLOAD     4088u   /* 4096 簇 = 8 B 簇头 + 4088 B 载荷（30 的几何） */
#define STFS_CW_COMPRESSED_PAGE_MAX 4088u   /* P4 写侧 invariant：压缩页 ≤ 4088 B */
#define STFS_CW_MAX_PADDING         7u      /* raw 4096 B 页的对齐 padding 上界 */
#define STFS_CW_RAW_ALIGN_LIMIT     4080u   /* 2*4088-4096：超过它就要补 padding */

/* 压缩临时区：LZ4 最坏输出 = src + src/255 + 16 = 4128 B，留到 4224 B。 */
#define STFS_CW_SCRATCH_BYTES       (STFS_CW_PAGE_BYTES + 128u)

#define STFS_CW_DEFAULT_MIN_SAVING_PERMILLE 250u   /* P4 的 25% */
#define STFS_CW_NO_BAD_OFFSET       0xFFFFFFFFu

/* 变异负对照（默认 0）。 */
#ifndef STFS_CW_MUT_SKIP_VERIFY
#define STFS_CW_MUT_SKIP_VERIFY 0
#endif
#ifndef STFS_CW_MUT_WRITE_INCOMPRESSIBLE
#define STFS_CW_MUT_WRITE_INCOMPRESSIBLE 0
#endif
#ifndef STFS_CW_MUT_NO_PADDING
#define STFS_CW_MUT_NO_PADDING 0
#endif
#ifndef STFS_CW_MUT_GATE_IGNORE_INCOMPAT
#define STFS_CW_MUT_GATE_IGNORE_INCOMPAT 0
#endif

/* 写侧参数（显式发起方给；本模块不读任何全局状态）。 */
typedef struct {
    uint32_t struct_size;          /* = sizeof(stfs_cw_options_t)；加性扩展用 */
    uint32_t chunk_pages;          /* K ∈ {1,2,4,8}；P4 推荐 4 */
    uint64_t data_first_cluster;   /* 回填进 CKI4 头（本模块不分配簇；默认 0） */
    uint32_t min_saving_permille;  /* 省簇门槛（‰）；0 = 无条件产块；默认 250 */
    uint32_t flags;                /* 保留，必须 0 */
} stfs_cw_options_t;

/* 调用方提供的缓冲（本模块不分配、不持有）。 */
typedef struct {
    uint8_t  *data_out;       uint32_t data_cap;    /* data run；上界见 stfs_cw_data_bytes_max */
    uint8_t  *table_out;      uint32_t table_cap;   /* chunk table；精确值见 stfs_cw_table_bytes_needed */
    uint8_t  *scratch;        uint32_t scratch_cap; /* ≥ STFS_CW_SCRATCH_BYTES */
    uint8_t  *page_buf;       uint32_t page_buf_cap;/* ≥ STFS_CW_PAGE_BYTES（读回校验用） */
    void     *lz4_workspace;  uint32_t lz4_workspace_bytes; /* ≥ STFS_LZ4_WORKSPACE_BYTES 且 4 对齐 */
} stfs_cw_io_t;

/* 产块结果（含判据读数与「可移交」标记）。 */
typedef struct {
    uint32_t file_size;
    uint32_t chunk_pages;
    uint32_t page_count;
    uint32_t chunk_count;
    uint32_t raw_pages;
    uint32_t comp_pages;
    uint32_t padded_pages;
    uint32_t data_bytes;        /* data run 实际字节（成功时 >0；SKIP/失败时 0） */
    uint32_t table_bytes;       /* chunk table 实际字节（成功时 >0；SKIP/失败时 0） */
    uint32_t data_clusters;     /* ceil(data_bytes/4088) */
    uint32_t orig_clusters;     /* ceil(file_size/4088)：不压时它占的簇 */
    uint32_t index_extra_clusters; /* max(0, ceil(table_bytes/4088)-1)：表超出旧映射簇的部分 */
    uint32_t saved_permille;    /* 省簇比例（‰，向下取整；new ≥ orig 时报 0） */
    uint32_t verify_pages;      /* 读回校验逐页比对过的页数（0 = 没校验） */
    uint32_t max_read_clusters; /* 页对齐 4 KiB 读碰到的最大簇数（应 ≤2） */
    uint32_t bad_offset;        /* 读回校验首个不符的文件偏移；无 = STFS_CW_NO_BAD_OFFSET */
    uint32_t source_crc32c;     /* 源整文件 CRC32C（移交卡据此绑定身份） */
    uint32_t source_fnv1a;      /* 源整文件 FNV-1a（与人读的读数表对账用） */
    uint32_t table_crc32c;      /* CKI4 头里的那枚 CRC */
    uint32_t handoff_ready;     /* 1 = 产块完成 + 读回校验通过 + 省簇达标 ⇒ 可移交 */
} stfs_cw_result_t;

/* 精确需要的 chunk table 字节：32 + 48*chunk_count + 4*page_count（K 非法/大小 0 时回 0）。 */
uint32_t stfs_cw_table_bytes_needed(uint32_t file_size, uint32_t chunk_pages);

/* data run 的最坏字节（= file_size + 7*page_count）：调用方按它备缓冲就永不 NO_SPACE。 */
uint32_t stfs_cw_data_bytes_max(uint32_t file_size);

/* 把 data run 的**实际首簇**绑定进 CKI4 表头（偏移 16 的 u64）并重算表 CRC（同一枚口径）。
 * 为什么要有这一步：`stfs_cw_compress()` 产表时还不知道新块会被分到哪（本模块不分配簇），
 * 移交侧是先压出表、再 `alloc` 拿首簇、再把首簇写回表 —— 格式只有这一处实现（CRC 口径在 .c 里），
 * 调用方不自己改 24 字节以外的任何东西。table 必须是一张已产出的 CKI4（魔数/版本/CRC 位置按表）。
 * 返回 STFS_CW_OK；参数或表头不合法 ⇒ STFS_CW_ERR_BAD_ARG（不写一个字节）。 */
int32_t stfs_cw_bind_data_first(uint8_t *table, uint32_t table_len, uint64_t data_first_cluster);

/* 压缩 + 产块 + 自证 + 打标。`src` 只读（本模块不写原文一个字节）。
 * SKIP / 失败时：已写过的输出区间被清零（不留半块），data_bytes/table_bytes 回 0。 */
int32_t stfs_cw_compress(const uint8_t *src, uint32_t src_len,
                         const stfs_cw_options_t *opts,
                         const stfs_cw_io_t *io,
                         stfs_cw_result_t *out);

/* 读回校验：用**读侧**（chunk_read.c）把产出的表+数据区解回来，逐页与 `src` 比对。
 * 另外复算每页的物理簇跨度（页对齐 4 KiB 读的设备簇数）并回填 max_clusters。
 * 返回 STFS_CW_OK 且 bad_offset == STFS_CW_NO_BAD_OFFSET 才算过。 */
int32_t stfs_cw_verify(const uint8_t *table, uint32_t table_len,
                       const uint8_t *data, uint32_t data_len,
                       const uint8_t *src, uint32_t src_len,
                       uint8_t *page_buf, uint32_t page_buf_cap,
                       uint32_t *pages_checked, uint32_t *bad_offset,
                       uint32_t *max_clusters);

/* ── 卷闸门：**已迁出本包**（★task-200，2026-12-16）────────────────────────────────
 * 「这卷我读不读」的**唯一实现点**现在在包 20：`stfs_volhead_gate()` / `stfs_volhead_decide()`
 * （`20-兼容层与安全路径/stfs_volhead.h`）。压缩位的位值也在那里（`STFS_VOLHEAD_INCOMPAT_CHUNK_COMPRESSION`）。
 * 为什么迁走：判据是**格式语义**，且三端与库都要调；而它们不链接本包（本包带 LZ4/索引）。
 * 本包只保留「字节怎么排」的知识（见上），不保留第二份判定逻辑 —— 两条判据并存就是漂移源。 */

#endif /* STFS_CHUNK_WRITE_H */

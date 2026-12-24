/*
 * stfs_proglayout.h —— 动作 90（程序文件夹优化）公开头 · 批 90-C
 *                          「程序文件区 / 写区 / 内核长期稳定区」的**放置策略**
 * ============================================================================
 * 本批范围（开发包《验收标准》）：
 *   AC-90.6  程序文件区**紧凑排列**（无预留浪费）
 *   AC-90.7  写区按普通块规则（**有预留与间隔**）
 *   AC-90.8  > 64 MB 大文件**独立成块**且**物理连续**
 *   AC-90.12 可引导卷上内核文件分配到**长期稳定的连续区域**（LBA 稳定性断言）
 *
 * 为什么单独立一份公开头（而不是塞进 `stfs_progdetect.h`）：
 *   前者是**识别与标记**（这是什么文件 / 它在哪个程序文件夹下），本头是**放置策略**
 *   （这种文件该放到哪一类区域、要不要独立成块、要不要长期稳定）。两件事的**时间点**也不同：
 *   识别在写入前，放置发生在分配时。分开后 `stfs_progdetect.h` 的既有声明**一字未动**。
 *
 * 与包 `70` 的关系（`10-公共约定` §14.1/§14.2：跨包**只经公开面**）：
 *   · **依赖方向向上**（`COORDINATION.md` §1.1）：本包（90）依赖包 `70`（70 在下方）；
 *     包 `70` **反过来不依赖本包**，也**不需要**知道稳定区的存在。
 *   · 本包**只消费**三样既有词汇，不自造同义词：
 *       `stfs_cluster_state_t` / `stfs_alloc_cluster_usable()`（"只有空闲可被占用"的
 *       **唯一实现点**）、`stfs_volume_kind_t`（数据盘 / 可引导卷）、
 *       `stfs_defrag_request_t` / `stfs_defrag_block()`（`AC-90.12` 的 LBA 稳定性判据，
 *       闸门判据一字不改）。
 *   · **几何不归本包**：簇大小由调用方给出（归包 `30`/`40`），本包只做"需要几个簇"的换算
 *     与"这几位是不是连着的"的判定，**不定义任何几何常量**。
 *
 * 返回码：**一律复用 `stfs.h` 既有错误码**（本包不新增错误码）。
 */

#ifndef STFS_PROGLAYOUT_H_INCLUDED
#define STFS_PROGLAYOUT_H_INCLUDED

#include "stfs.h"
#include "stfs_block_alloc.h"   /* 包 70 的公开头：簇状态、卷属性、整理入口 */
#include "stfs_journal_layout.h" /* 包 50 的公开头：父日志条目布局（长期稳定区的**落盘处**） */

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------ */
/* 1. 区域类别与阈值（开发包《关键设计点 4》与本包自身边界）           */
/* ------------------------------------------------------------------ */

/**
 * @brief 文件的**放置区域**类别。
 *
 * 判定的优先级是**内核 > 程序 > 写区**：内核文件落在最稳定的区域，程序文件次之，
 * 其余（文档、日志、临时）走写区。三类的差别只在**预留与间隔**与**长期稳定性**，
 * 不在"是不是同一套块规则"——块内日志区仍在两端（包 `70` 的规则）。
 */
typedef enum stfs_prog_region {
    STFS_PROG_REGION_WRITE   = 0, /* 写区：按普通块规则（有预留与间隔） */
    STFS_PROG_REGION_PROGRAM = 1, /* 程序文件区：紧凑排列（无预留浪费） */
    STFS_PROG_REGION_KERNEL  = 2  /* 内核文件：长期稳定的连续区域 */
} stfs_prog_region_t;

/* > 64 MB 大文件阈值（开发包《关键设计点 4》：**严格大于**，等于 64 MB 不算大文件）。
 * 本包自身的边界常量，**不是**盘上常量、也不是几何常量。 */
#define STFS_PROG_LARGE_FILE_BYTES ((uint64_t)64u * 1024u * 1024u)

/* ------------------------------------------------------------------ */
/* 2. 放置计划（纯判定：输入"这是什么文件"，输出"该放哪一类区域"）     */
/* ------------------------------------------------------------------ */

typedef struct stfs_prog_place_request {
    uint32_t           struct_size;
    uint32_t           reserved0;
    uint64_t           file_bytes;      /* 文件大小；0 视为空文件（拒绝） */
    uint8_t            is_kernel_file;  /* 0 / 1：是否内核文件（由调用方/引导表给出） */
    uint8_t            is_program_file; /* 0 / 1：是否程序文件（由 `stfs_prog_detect` 或显式标记给出） */
    uint8_t            reserved1[6];
} STFS_ALIGN8 stfs_prog_place_request_t;

typedef struct stfs_prog_place_plan {
    uint32_t           struct_size;
    uint32_t           region;          /* stfs_prog_region_t */
    uint64_t           required_clusters; /* ceil(file_bytes / cluster_bytes)，≥ 1 */
    uint8_t            dedicated_block; /* 1 = 独立成块（> 64 MB 或 内核文件） */
    uint8_t            contiguous;      /* 1 = 要求**物理连续**（一次寻道读完） */
    uint8_t            long_term_stable;/* 1 = 长期稳定（不迁移；`AC-90.12`） */
    uint8_t            no_reserve;      /* 1 = **无预留**（程序文件区紧凑排列） */
    uint8_t            reserved2[4];
} STFS_ALIGN8 stfs_prog_place_plan_t;

/**
 * @brief 由"这是什么文件"得出**放置计划**（`AC-90.6` / `.7` / `.8` / `.12` 的判定面）。
 *
 * `cluster_bytes`（簇大小，归包 `30`/`40`）必须是 2 的幂且非零 ⇒ 否则 `-20`。
 * `file_bytes` 为 0 ⇒ `-20`（空文件没有"连续区"可言）。
 *
 * 计划的三条硬规则：
 *   · `STFS_PROG_REGION_KERNEL` ：`dedicated_block = 1`、`contiguous = 1`、
 *     `long_term_stable = 1`、`no_reserve = 1`（内核文件**一开始**就进长期稳定连续区，
 *     而不是"先分配再指望不迁移"——开发包《关键设计点 4》与 `INV-6` 的交汇点）；
 *   · `STFS_PROG_REGION_PROGRAM`：`no_reserve = 1`（**紧凑排列，无预留浪费**，`AC-90.6`）；
 *   · `STFS_PROG_REGION_WRITE`  ：`no_reserve = 0`（**按普通块规则，有预留与间隔**，`AC-90.7`）。
 * `file_bytes > STFS_PROG_LARGE_FILE_BYTES` ⇒ `dedicated_block = 1` 且 `contiguous = 1`
 * （`AC-90.8`：> 64 MB 独立成块且物理连续；**等于** 64 MB **不**触发）。
 */
stfs_status_t stfs_prog_place_plan(const stfs_prog_place_request_t *req,
                                   uint64_t cluster_bytes,
                                   stfs_prog_place_plan_t *out);

/* ------------------------------------------------------------------ */
/* 3. 连续区选择（消费包 70 的"只有空闲可被占用"）                     */
/* ------------------------------------------------------------------ */

typedef struct stfs_prog_region_pick {
    uint64_t start_cluster;      /* 选中区的起始簇号 */
    uint64_t clusters;           /* 实占簇数（= required_clusters） */
    uint64_t reserved_clusters;  /* 尾部预留簇数（程序区恒 0；写区 > 0） */
    uint64_t scanned;            /* 自 start_hint 起扫过的簇数（含跳过） */
    uint8_t  contiguous;         /* 1 = 选中的 required 个簇**逐个相邻**且全为 FREE */
    uint8_t  reserved3[7];
} STFS_ALIGN8 stfs_prog_region_pick_t;

/**
 * @brief 在簇状态表上选一段**连续**区域（`AC-90.6` / `.7` / `.8` / `.12` 的落地动作）。
 *
 * 语义：
 *   · "可用"的判定**只经** `stfs_alloc_cluster_usable()`（包 `70` 的唯一实现点）；
 *   · 从 `start_hint` 向后找**第一段**长度 ≥ `required_clusters` 的连续空闲区；
 *   · `tight != 0`（程序文件区 / 内核区）：实占**恰好** `required_clusters` 个，尾部预留 0 ⇒
 *     **紧凑排列、无预留浪费**（`AC-90.6`）；
 *   · `tight == 0`（写区）：按普通块规则额外预留 `spare_clusters` 个连续空闲簇
 *     —— 预留**必须是连续的**，否则就退化成"把间隔当预留"（`AC-90.7` 的反面）；
 *   · 表尾之前找不到足够长的连续区 ⇒ `STFS_ERR_NO_SPACE`（`stfs.h` 既有码）。
 */
stfs_status_t stfs_prog_region_select(const stfs_cluster_state_t *states,
                                      uint64_t state_count,
                                      uint64_t start_hint,
                                      uint64_t required_clusters,
                                      uint64_t spare_clusters,
                                      uint8_t  tight,
                                      stfs_prog_region_pick_t *out);

/* ------------------------------------------------------------------ */
/* 4. 长期稳定性的**判据**（跨包：消费包 70 的整理闸门）               */
/* ------------------------------------------------------------------ */

/**
 * @brief `AC-90.12` 的 LBA 稳定性判据：把内核文件交给包 `70` 的整理面，问它会不会动。
 *
 * 为什么这样验（而不是本包自己断言"我不动它"）：`AC-90.12` 要的是"**可引导卷上内核文件
 * 分配到长期稳定的连续区域**"，而"稳定"这件事的**执行点**在包 `70` 的整理闸门
 * （`INV-6`：可引导卷上内核文件豁免物理迁移，`allow_kernel_file_move` 被**强制封口**）。
 * 本包只负责"一开始就把它放到连续区"，**不重写**那条闸门判据 —— 因此这里**只调用**
 * `stfs_defrag_block()` 并把结果如实回报：
 *
 *   可引导卷 + 内核文件 + 调用方传 `allow_kernel_file_move = 1` ⇒ **`migrated == 0`
 *   且 `old_lba == new_lba`**（LBA 稳定，`AC-90.12`）。
 *
 * 这是**跨包消费**，不是二次实现：闸门仍只有包 `70` 一处实现点（`10-公共约定` §14）。
 *
 * **只接受可引导卷**（2026-11-12 收窄）：`volume != STFS_VOLUME_BOOTABLE` ⇒ `STFS_ERR_INVALID_ARG`。
 * 为什么收窄：数据卷上包 `70` 的闸门**不生效**（`defrag.c` 的闸门条件是
 * `req->kind == STFS_VOLUME_BOOTABLE`），于是这个"判断"入口会**真的搬块并释放旧块**，
 * 而它走的是旧整理入口、**不落脚印**（`footprint_seq` 恒 0）。
 * 「闸门是卷条件相关的」这条证据改由用例**直接调包 70** 来钉（同一事实，不借判断入口）。
 */
stfs_status_t stfs_prog_kernel_placement_stable(const stfs_prog_region_pick_t *pick,
                                                uint64_t file_id,
                                                stfs_volume_kind_t volume,
                                                stfs_cluster_state_t *block_states,
                                                uint64_t block_clusters,
                                                stfs_defrag_result_t *out_defrag);

/* ------------------------------------------------------------------ */
/* 5. 落盘侧：长期稳定区能否被**父日志条目**记录（`AC-90.12` 落盘接线） */
/* ------------------------------------------------------------------ */
/*
 * `AC-90.12` 的**字面判据**（LBA 稳定性）在批 90-C 已闭环；本批补的是它登记的
 * **落盘接线** —— `FREEZE.md` §10.6："把这段『长期稳定区』**写进引导表 / 父日志**，
 * 使下次冷启动能按它直读"。
 *
 * 父日志条目里记"这段区在哪"的两个字段是包 `50` 的
 * `child_cluster`（u64，起始簇）与 `length_clusters`（**u32**，簇数）。
 * ⇒ **记不下就谈不上冷启动直读**：本函数是那条"可记录性"判据的**唯一实现点**。
 * 上限引用包 50 的 `STFS_JOURNAL_ENTRY_MAX_LENGTH_CLUSTERS`，**本包不另写上界**。
 *
 * 本批只做**父日志侧**：引导表侧的写入面归 `20`/`D0`，**未做**（如实登记见 `FREEZE.md`）；
 * 真实设备上的写入/读回仍**留人工**（本包全流程为纯逻辑，不接触物理盘）。
 */
stfs_status_t stfs_prog_region_entry_fits(const stfs_prog_region_pick_t *region);

#ifdef __cplusplus
}
#endif

#endif /* STFS_PROGLAYOUT_H_INCLUDED */

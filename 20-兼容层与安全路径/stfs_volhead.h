/*
 * stfs_volhead.h — 卷头 v3（分区偏移 0 的 512 B 卷首）的**构造 / 校验 / 判定**
 * ============================================================================
 * 归属：开发包 `20-兼容层与安全路径`（格式常量的唯一来源是本包 `stfs_disk_layout.h`）；
 *   本文件只放**算法**（纯函数：不分配、不打印、不做 IO、freestanding 可编）。
 *
 * 为什么要有这一层（task-200 的五处「留好位置」）：
 *   ① `version` / `incompat_bits` 的**偏移与语义写死**在 20 的布局头，读方**先判后读**：
 *      `stfs_volhead_decide()` 是「这卷我读不读」的**唯一实现点**，它的判定点在任何
 *      字段解析（CRC / 几何 / 区指针）之前（顺序见下文「校验顺序」）；
 *   ② 显式 reserved（296 B + reserved0 4 B）**必须为零且被 tail CRC 覆盖**；
 *   ③ 拒绝码表：每个 incompat 位 → 一个结论类（三端各自翻成自己的错误码，见 landing 文档）；
 *   ④ 判定唯一实现点就是本文件的两个函数（三端/库都调它，不许各写一份）；
 *   ⑤ 迁移入口占位：`stfs_volhead_migrate_legacy()` 命名与错误码已定、实现写「本版未实现」。
 *
 * 校验顺序（fail-closed，任一步失败立即返回，不再往下读；VOLHEAD §3.4）：
 *   magic → struct_size → version → head_crc32c → 特性位可接受性(incompat) →
 *   tail_crc32c → tail_tag → flags/reserved 为零 → self_lba → 几何不变量 → 主副比较
 *
 * 兼容政策（Lead 2026-12-16 08:34/08:37，`docs/POLICY-RULINGS-2026-12-16-B.md`）：
 *   **旧卷（无卷头 / v1、v2 布局）如实拒挂**（分类码 + 提示需重格式化），
 *   **不许**静默降级成只读 —— 那会让用户以为数据还在，比拒绝更坏。
 *   故本文件对旧卷只给 `STFS_VH_CLASS_LEGACY` 这一个结论，**不提供任何只读兼容分支**。
 *
 * 变异负对照（默认 0；仅测试自证用，禁止在交付构建里置 1）：
 *   STFS_VH_MUT_SKIP_INCOMPAT    闸门忽略 incompat 位（v3+压缩位会被放行）⇒ 7 格用例必红
 *   STFS_VH_MUT_ACCEPT_LEGACY    旧卷当 v3 放行（模拟静默降级）⇒ 旧卷负判据必红
 *   STFS_VH_MUT_RESERVED_NOCHECK 不校验 reserved 为零 ⇒ 预留位判据必红
 *   STFS_VH_MUT_SKIP_VERSION     不判 version>3（当 3 处理）⇒ 未来版本必红
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef STFS_VOLHEAD_H
#define STFS_VOLHEAD_H

#include "safepath.h"          /* stfs_safe_context_t / stfs_safepath_v1_t（设备面入口的入参） */
#include "stfs_disk_layout.h"   /* 偏移/宽度的唯一来源 */

#ifdef __cplusplus
extern "C" {
#endif

/* ==========================================================================
 * 1. 结论类（`stfs_volhead_decide()` 的输出；**三端只翻译，不再判**）
 * ========================================================================== */
#define STFS_VH_CLASS_FOREIGN         0u  /* 不是 StFS 的卷（含全零/随机/别人的 BPB）⇒ 未识别 */
#define STFS_VH_CLASS_V3              1u  /* 干净 v3：放行 */
#define STFS_VH_CLASS_LEGACY          2u  /* 旧卷（无卷头：v1/v2）⇒ 如实拒：需重格式化 */
#define STFS_VH_CLASS_REFUSED_VERSION 3u  /* version > 3（未来版本）⇒ 如实拒：需更新本端 */
#define STFS_VH_CLASS_REFUSED_FEATURE 4u  /* incompat 位不认（已知压缩位 / 未知位）⇒ 如实拒 */
#define STFS_VH_CLASS_CORRUPT         5u  /* 是我的卷头但坏了（magic 对、校验不过）⇒ CORRUPT */

/* 细节位（说明「为什么是这个结论」；读数与提示都用它，不另造字符串表） */
#define STFS_VH_DETAIL_FUTURE_VERSION        0x0001u /* version > 3 */
#define STFS_VH_DETAIL_INCOMPAT_COMPRESSION  0x0002u /* 压缩位（bit0） */
#define STFS_VH_DETAIL_INCOMPAT_UNKNOWN      0x0004u /* 未知 incompat 位 */
#define STFS_VH_DETAIL_LEGACY_V1             0x0008u /* 旧卷：v1（struct_size 36） */
#define STFS_VH_DETAIL_LEGACY_V2             0x0010u /* 旧卷：v2（struct_size 128） */
#define STFS_VH_DETAIL_LEGACY_HEAD           0x0020u /* 旧卷：首扇区还是 BPB 形状（OEM STFS） */
#define STFS_VH_DETAIL_CRC_HEAD              0x0040u
#define STFS_VH_DETAIL_CRC_TAIL              0x0080u
#define STFS_VH_DETAIL_TAIL_TAG              0x0100u
#define STFS_VH_DETAIL_RESERVED_NONZERO      0x0200u
#define STFS_VH_DETAIL_STRUCT_SIZE           0x0400u
#define STFS_VH_DETAIL_FEATURE_SET_SIZE      0x0800u
#define STFS_VH_DETAIL_SELF_LBA              0x1000u
#define STFS_VH_DETAIL_GEOMETRY              0x2000u
#define STFS_VH_DETAIL_GENERATION            0x4000u /* 主副 generation 差 >1 或相等却内容不同 */
#define STFS_VH_DETAIL_UUID_MISMATCH         0x8000u
#define STFS_VH_DETAIL_MIXED_GENERATION      0x10000u /* 卷头与旧布局混在一张盘上 */
#define STFS_VH_DETAIL_DEGRADED              0x20000u /* 只有一份合法（另一份坏/缺失） */

/* ==========================================================================
 * 2. 解析结果
 * ========================================================================== */
typedef struct {
    uint32_t struct_size;          /* = sizeof(stfs_volhead_t)（调用方先填，用于兼容追加字段） */
    uint32_t verdict;              /* STFS_VH_CLASS_* */
    uint32_t detail;               /* STFS_VH_DETAIL_* 的位或 */
    uint32_t version;
    uint32_t feature_set_size;
    uint64_t compat_bits;
    uint64_t ro_compat_bits;
    uint64_t incompat_bits;
    uint32_t self_lba;
    uint32_t bytes_per_sector;
    uint32_t cluster_size;
    uint64_t total_sectors;
    uint8_t  volume_uuid[STFS_VOLHEAD_UUID_BYTES];
    uint16_t volume_label[STFS_VOLHEAD_LABEL_CHARS];
    uint64_t ledger_primary_lba;
    uint32_t ledger_sectors;
    uint32_t boot_table_lba;
    uint64_t event_log_lba;
    uint32_t event_log_sectors;
    uint64_t secondary_ledger_lba;
    uint32_t boot_table_backup_lba;
    uint32_t flags;
    uint64_t head_generation;
    uint32_t format_tool_ver;
    /* 主副比较（只有 V3 结论下有意义） */
    uint32_t primary_used;         /* 1 = 取的是主本；0 = 取的是副本 */
    uint32_t degraded;             /* 1 = 只有一份合法 ⇒ 只读挂载（VOLHEAD §3.5） */
} stfs_volhead_t;

/* 构造参数（D0 的格式化侧给；其余字段从 20 的布局常量取，**不在这里再写一遍数**）。 */
typedef struct {
    uint32_t struct_size;          /* = sizeof(stfs_volhead_params_t) */
    uint32_t self_lba;             /* 主本 0 / 副本 2 */
    uint32_t bytes_per_sector;     /* 0 ⇒ 512；只接受 512 / 4096 */
    uint32_t cluster_size;         /* 4096 / 16384 / 65536 */
    uint64_t total_sectors;        /* 卷总扇区数（>0） */
    uint8_t  volume_uuid[STFS_VOLHEAD_UUID_BYTES];
    uint16_t volume_label[STFS_VOLHEAD_LABEL_CHARS];  /* 零填充；可全 0（无卷标） */
    uint64_t head_generation;      /* 每次落盘 +1；主副择优唯一依据 */
    uint32_t format_tool_ver;      /* 0 ⇒ STFS_VOLHEAD_FORMAT_TOOL_VER */
} stfs_volhead_params_t;

/* ==========================================================================
 * 3. 语义判定（**唯一实现点**：版本 / incompat 三档）
 * ==========================================================================
 * 输入是**已读出的字段**（不做 IO）：三端/库各自把卷头的这三个数喂进来，
 * 由本函数给出结论。不返回错误码 —— 它**不能失败**（NULL/怪值都有确定结论），
 * 一个负错误码会让调用方以为「也许能读」，而正确方向是「说不清就不读」。
 *
 * `magic_ok == 0` ⇒ FOREIGN（不是我的卷，是合法答案，不是错误）。
 * `version <  3` ⇒ FOREIGN（magic 对但形状不对 ⇒ 调用方按 CORRUPT 处理，同 v2 的既有口径）。
 * `version >  3` ⇒ REFUSED_VERSION（未来版本：**明确拒读**，不是报损坏）。
 * `incompat & 压缩位` ⇒ REFUSED_FEATURE + COMPRESSION（v4 压缩卷：如实拒，不挂只读）。
 * `incompat & ~已知掩码` ⇒ REFUSED_FEATURE + UNKNOWN（未知 incompat 位：不降级只读）。
 * 其余 ⇒ V3。
 * ========================================================================== */
uint32_t stfs_volhead_gate(uint32_t magic_ok, uint32_t version, uint64_t incompat_bits,
                          uint32_t *out_detail);

/* ==========================================================================
 * 4. 构造 / 校验（D0 的写侧与读侧共用；单扇区粒度）
 * ========================================================================== */
/* 构造一个 512 B 卷头扇区（**先整扇区清零**再落字段 ⇒ 旧引导扇区一字节不留）。
 * 返回 STFS_OK / STFS_ERR_INVALID_ARG / STFS_ERR_NOT_SUPPORTED（几何不在合法集里）。 */
stfs_status_t stfs_volhead_build(uint8_t *out, const stfs_volhead_params_t *p);

/* 校验**一个**卷头扇区（`expect_self_lba` 给该副本应有的 self_lba）。
 * 返回：STFS_OK（+填 out）／STFS_ERR_CORRUPT／STFS_ERR_NOT_SUPPORTED（版本或特性位不认）
 *      ／STFS_ERR_INVALID_ARG（入参）。`out->verdict/detail` 在任何返回值下都尽量填（读数面）。 */
stfs_status_t stfs_volhead_verify(const uint8_t *sec, uint32_t bytes,
                                  uint32_t expect_self_lba, stfs_volhead_t *out);

/* ==========================================================================
 * 5. 「这卷我读不读」——三端与库的**唯一判定入口**（先判后读）
 * ==========================================================================
 * 入参是**已经读出的两个扇区**（主本 LBA0、副本 LBA2）；任一为 NULL 表示「读失败/读不到」，
 * 不构成证据（不猜）。判定顺序与 VOLHEAD §3.4 / §3.6 一致：
 *   ① 任一份给出「本端不读」的结论（版本/特性位）⇒ 如实拒（不被另一份的坏读数掩盖）
 *   ② 两份都合法 ⇒ 主副比较（uuid 必须相同；generation 差 1 取高者并标 degraded；否则 CORRUPT）
 *   ③ 只有一份合法 ⇒ 取它，标 degraded（只读），另一份若是**旧布局**⇒ 混代 ⇒ CORRUPT
 *   ④ 两份都坏但有一份带 `STFSHEAD` ⇒ CORRUPT
 *   ⑤ 两份都没有卷头 ⇒ 旧卷证据（LBA2 的总账魔数 / LBA0 的 BPB 形状 OEM）⇒ LEGACY；否则 FOREIGN
 * 返回 STFS_OK（结论在 `out->verdict`；判定本身永远有结论）。
 */
stfs_status_t stfs_volhead_decide(const uint8_t *primary, uint32_t primary_bytes,
                                  const uint8_t *copy, uint32_t copy_bytes,
                                  stfs_volhead_t *out);

/* **设备面入口**（三端/库的收油门）：自己读两个卷头扇区（主本 LBA0 / 副本 LBA2）再调
 * `stfs_volhead_decide()`。加这一层不是为了再写一份判据（判据仍在 decide 里），而是让
 * 「读哪两个扇区」也只写一遍 —— 三端各写一遍读循环，就是三份会漂的偏移表。
 * 入参是 20 自己的两个句柄（`stfs_safe_context_t` + `stfs_safepath_v1_t`）：它们本来就由
 * 每个端在调识别之前备好（40 的 identify_probe / B0 的 volume_mount 都有）。
 * 读失败的那一份**不构成证据**（NULL ⇒ 不猜），由 decide 按「只有一份合法」合并。
 * 返回：STFS_OK（结论在 out->verdict）／STFS_ERR_INVALID_ARG（无读后端）。 */
stfs_status_t stfs_volhead_probe_device(const stfs_safe_context_t *safe,
                                        const stfs_safepath_v1_t *sp,
                                        stfs_volhead_t *out);

/* **一行收油门**（给代码量受预算约束的端，如 B0）：只回「能不能继续」——
 * STFS_OK（干净 v3 / 不是我的卷：后者交给调用方既有判据）/ STFS_ERR_NOT_SUPPORTED
 * （旧卷 / 未来版本 / 不支持的 incompat）/ STFS_ERR_CORRUPT（卷头坏了）。 */
stfs_status_t stfs_volhead_device_status(const stfs_safe_context_t *safe,
                                        const stfs_safepath_v1_t *sp);

/* ==========================================================================
 * 6. 迁移入口占位（**本版未实现**）
 * ==========================================================================
 * 名字与错误码现在定死，实现留给「旧卷转当前格式」那一卡（政策阶段一之后的动作）：
 *   · 成功 ⇒ STFS_OK（未实现**不返回**它）；
 *   · 本版 ⇒ 恒 `STFS_ERR_NOT_SUPPORTED`，`out->refusal = STFS_VOLHEAD_MIGRATE_NOT_IMPLEMENTED`，
 *     并把能看出来的旧卷版本号如实写进 `out->legacy_version`（0 = 看不出来）。
 * 为什么现在就把入口写出来而不是只写文档：「迁移」是个**会被调度器/工具按名字调用**的面，
 *   名字晚定就会先长出一堆临时调用点；占位让调用方今天就能编译、能读出「未实现」这个事实。
 */
#define STFS_VOLHEAD_MIGRATE_OK                0u
#define STFS_VOLHEAD_MIGRATE_NOT_IMPLEMENTED   1u

typedef struct {
    uint32_t struct_size;      /* = sizeof(stfs_volhead_migrate_result_t) */
    uint32_t refusal;          /* STFS_VOLHEAD_MIGRATE_* */
    uint32_t legacy_version;   /* 旧卷自述版本（1/2）；0 = 看不出来 */
    uint32_t reserved0;        /* 必须 0 */
} stfs_volhead_migrate_result_t;

stfs_status_t stfs_volhead_migrate_legacy(const uint8_t *legacy_head, uint32_t head_bytes,
                                          const uint8_t *legacy_copy, uint32_t copy_bytes,
                                          uint8_t *out_primary, uint8_t *out_copy,
                                          stfs_volhead_migrate_result_t *out);

#ifdef __cplusplus
}
#endif

#endif /* STFS_VOLHEAD_H */
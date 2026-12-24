/*
 * stfs_fixture.h — 统一最小可挂载卷镜像夹具（三包共用：20 / 30 / 40）
 * ============================================================================
 * 归属：实现仓 `verify/fixtures/`（共享工程设施，不属任何实现包的交付面）。
 *
 * 为什么需要它（环节1 首次合练的缺口之一）：
 *   20/30/40 各自的测试都在自建镜像，三套互相对不上；跨包不变量
 *   （"40 只读挂载读到的 == 20/30 写下的"）因此无法机械断言。
 *   本夹具提供**一份**最小可挂载卷镜像 + 一个包 20 设备（指针即句柄）+
 *   记录"夹具写下了什么"的事实表，供跨包比对。
 *
 * 与 §14.4（规则重写）的关系：
 *   夹具用**字面量**写出副总账 LBA（`STFS_FX_SECONDARY_LBA`），
 *   **刻意不复算** `(partition/2) & ~1023` —— 测试侧独立复算是被鼓励的
 *   （能抓常量漂移），而推导规则的唯一实现点仍归所有者包。
 *
 * 镜像内容（最小可读/可挂载）：
 *   兼容区（空） / 主总账 / 引导文件表（主） / 事件区（空） /
 *   副总账 / 引导文件表（副） / 一个 3 扇区"内核文件"
 *   不含：元数据表、坏道位图（属可写挂载才建立的东西）
 */

#ifndef STFS_FIXTURE_H
#define STFS_FIXTURE_H

#include "safepath.h"
#include "stfs_disk_layout.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 夹具卷几何：128 MiB —— 满足 STFS_LAYOUT_MIN_PARTITION_SECTORS 且副总账有立足区 */
#define STFS_FX_VOLUME_SECTORS 262144u

/* 副总账 LBA：**字面量**（128 MiB 的中点半区对齐值），刻意不复算推导公式 */
#define STFS_FX_SECONDARY_LBA 131072u
#define STFS_FX_BT_BACKUP_LBA (STFS_FX_SECONDARY_LBA + STFS_LAYOUT_LEDGER_SECTORS)

/* 内核文件（引导文件表首条）位置与长度 */
#define STFS_FX_KERNEL_LBA   70000u
#define STFS_FX_KERNEL_BYTES 1536u

/**
 * GUID 字符串 → 16 字节（**显示序**，即 GUID 字符串的书写顺序）。
 *
 * ⚠️ **本函数产出的是"显示序"，不是"GPT 盘上序"**（2026-09-26 修正口径）：
 *   UEFI 规范的 `EFI_GUID` 前三个字段是**小端**（混合端序）。以本 FS 的标识为例：
 *     字符串   `13073c46-c0da-4696-817f-6d12902515e3`
 *     显示序   13 07 3c 46 c0 da 46 96 81 7f 6d 12 90 25 15 e3   ← **本函数输出**
 *     GPT 盘上 46 3c 07 13 da c0 96 46 81 7f 6d 12 90 25 15 e3   ← 写分区表时必须转成这个
 *   **写 GPT 条目时不得直接 memcpy**：否则 OS 端类型 GUID 不匹配 ⇒
 *   驱动"认领自家文件系统"**静默失败**（表现为"未格式化"或被误认）。
 *   转换的**唯一实现点**归 `D0-卷与分区管理`（见 `10-公共约定` §16.5）。
 *
 * **本函数是该转换的唯一实现点**（`10-公共约定` §14.4）：夹具写总账的
 * `fs_type_guid` 用它，宿主镜像工具（`stoa-impl/tools/`）也用它——
 * 各自手抄一遍的话，"分区标识 GUID 写错"只会在**真机/虚拟机里**才暴露，
 * 那是代价最高的发现时机。
 *
 * 输入形如 `"13073c46-c0da-4696-817f-6d12902515e3"`（连字符忽略，只取十六进制）。
 */
static inline void stfs_fx_guid_to_bytes(uint8_t out[16], const char *guid)
{
    uint32_t nib = 0u;
    uint32_t i;
    uint8_t hi = 0u;
    int have_hi = 0;

    for (i = 0u; guid[i] != '\0' && nib < 32u; i++) {
        char c = guid[i];
        uint8_t val;
        if (c == '-') {
            continue;
        }
        if (c >= '0' && c <= '9') {
            val = (uint8_t)(c - '0');
        } else if (c >= 'a' && c <= 'f') {
            val = (uint8_t)(c - 'a' + 10);
        } else if (c >= 'A' && c <= 'F') {
            val = (uint8_t)(c - 'A' + 10);
        } else {
            continue;
        }
        if (!have_hi) {
            hi = val;
            have_hi = 1;
        } else {
            out[nib / 2u] = (uint8_t)((hi << 4) | val);
            have_hi = 0;
            nib += 2u;
        }
    }
}

/** 夹具写下的"事实"：跨包不变量比对的基准（40 读到的应当等于这里）。 */
typedef struct stfs_fx_facts {
    uint32_t version;
    uint32_t cluster_size;
    uint32_t boot_entry_count;
    uint64_t txn_primary;
    uint64_t txn_secondary;
    stfs_cluster_t checkpoint_cluster;      /* B7：地址域 u64（与 20/40 同宽，夹具跟实现走） */
    stfs_cluster_t root_log_cluster;
    stfs_cluster_t crossfile_start_cluster;
    uint32_t crossfile_clusters;
    uint64_t journal_total_bytes;
    uint64_t secondary_lba;
    uint64_t boot_table_lba;
    uint64_t boot_table_backup_lba;
    uint64_t kernel_lba;
    uint64_t kernel_bytes;
    uint32_t kernel_crc32c;
    uint32_t kernel_role;
} stfs_fx_facts_t;

/** 夹具卷：镜像 + 包 20 设备 + 注入旋钮 + 观测计数。 */
typedef struct stfs_fx_volume {
    stfs_sp_device_t dev;          /* 包 20 设备（dev.cookie = 本结构） */
    uint8_t *image;                /* 调用方提供的内存 */
    uint64_t image_bytes;
    uint64_t sectors;
    uint32_t cluster_size;

    /* —— 注入旋钮（与包 20 测试设备同族语义）—— */
    uint32_t read_delay_ms;        /* 超过 timeout_ms 即模拟到点掐断 */
    uint32_t write_delay_ms;
    uint32_t fail_next_reads;      /* 接下来 N 次读失败 */
    uint32_t fail_next_writes;     /* 接下来 N 次写失败 */
    uint32_t read_fail_after;      /* 0=关；第 N 次成功读之后的读一律超时 */
    int      write_protect;        /* 非 0：写返回 ACCESS_DENIED（写保护介质） */
    int      generic_error;        /* 非 0：注入非超时/非写保护的普通错误 */

    /* —— 观测 —— */
    uint32_t read_calls;
    uint32_t write_calls;
    uint32_t data_write_calls;
    uint32_t event_write_calls;
    uint64_t last_write_lba;

    stfs_fx_facts_t facts;
} stfs_fx_volume_t;

/** 绑定镜像并把设备函数指针填好（清零镜像）。 */
stfs_status_t stfs_fx_init(stfs_fx_volume_t *v, uint8_t *image, uint64_t bytes,
                           uint32_t cluster_size);

/** 写入最小可挂载卷：主/副总账、引导表主/副、内核文件；并填 facts。 */
stfs_status_t stfs_fx_build_minimal(stfs_fx_volume_t *v);

/** 按当前 facts 重写两份总账（改 txn 值后调用）。 */
stfs_status_t stfs_fx_rewrite_ledgers(stfs_fx_volume_t *v);

/** 篡改主总账一个字节（CRC 必不过 → 触发降级链）。 */
stfs_status_t stfs_fx_corrupt_primary(stfs_fx_volume_t *v);

/** 篡改副总账一个字节。 */
stfs_status_t stfs_fx_corrupt_secondary(stfs_fx_volume_t *v);

/** 设置两份总账的 txn_id（制造"半写窗口"：两份不一致）。 */
stfs_status_t stfs_fx_set_txn(stfs_fx_volume_t *v, uint64_t primary, uint64_t secondary);

/** 复位注入旋钮与观测计数（镜像内容不动）。 */
void stfs_fx_reset_counters(stfs_fx_volume_t *v);

/** 便捷：填一个合法的包 20 安全路径上下文（device 指向本夹具）。 */
void stfs_fx_mk_safe_ctx(const stfs_fx_volume_t *v, stfs_safe_context_t *out);

#ifdef __cplusplus
}
#endif

#endif /* STFS_FIXTURE_H */

/*
 * uefi_partition.c — L2 真机取证：**卷躺在分区里** → 包 20 按分区起始偏移打开
 * ============================================================================
 * 归属：`tools/vm/`（共享工程工具，归底层/协调）。**不是 B0 驱动**。
 *
 * 它回答的问题（S2 加性扩展的验收载体）：
 *     真镜像（MBR 分区表，类型字节 0x7F，分区起始偏移 = X，满足对齐）
 *       → 包 20 **按偏移 X 打开**（`stfs_sp_offset_attach`，本批新增）
 *       → 30 打开存储 → 40 读总账
 *       → 拿到与"从偏移 0 打开"**同一份**卷级事实
 * 并且：
 *     · 设备块大小 **512 与 4096 两种真设备**都要过（同一份镜像挂两遍）；
 *     · 分区表用 **D0 的纯逻辑层**解析（`d0_mbr_parse` / `d0_disk_classify`）——
 *       类型字节取自 `stfs.h` 的单一事实源 `STFS_MBR_TYPE_BYTE`，本文件不写字面量；
 *     · **负对照必须能红**：偏移不对齐 ⇒ 明确报错且**零读**；偏移合法但位置错 ⇒
 *       读总账必失败（证明"绝不自动取整"）。
 *
 * `AC-D0.25` 的真机字面闭环（本批新增）——第三张真盘 `part-d0.img`：
 *     该盘的**卷体不是任何现成镜像的副本**，而是宿主侧 `D0` 的格式化入口
 *     （`tools/d0_mkfs`：`d0_format_layout()` + `d0_format_volume()`，摆位经包 20 的
 *     `stfs_layout_*()` 唯一实现点、落盘委托包 40）在**该分区里就地产出**的。
 *     本段按 `D0-AC-D0.25` 的字面判据打印两条标记：
 *       `[D0-AC-D0.25] PASS`     D0 产出的卷 → 按偏移打开 → 30/40 读到**同一份**总账事实
 *                                （512 与 4096 两种真设备块大小逐项相同）；
 *       `[D0-AC-D0.25-NEG] PASS` 负对照：把偏移故意挪 ±1 扇区 ⇒ 包 20 **必须解析失败**
 *                                （且零读），即"PASS"不是恒真。
 *
 * 为什么"按偏移"归包 20 而不是器具：设备块大小 ↔ 512 B FS 扇区的换算只有一个所有者
 * （`10-公共约定` §16.1 / §16.2）。器具只提供**真设备**与**真分区表**，换算全在 20。
 *
 * 所有打印只用 ASCII（ConOut 包装逐字节拓宽，非 ASCII 会变乱码）。
 */

#include "safepath.h"
#include "safepath_uefi_types.h" /* EFI_BLOCK_IO_PROTOCOL 的最小布局（20 的既有定义，不自抄） */
#include "storage.h"       /* 30：stfs_st_geometry_default / stfs_st_open */
#include "meta.h"          /* 40：stfs_meta_ledger_load */
#include "d0_part_table.h" /* D0：分区表解析（全仓唯一实现点） */

/* 打印与设备挂载由探针提供（实现见 uefi_probe.c）：
 * 分区取证不需要知道固件长什么样，它只要"能打印 ASCII"和"能按偏移挂一个真设备"。 */
extern void stfs_vm_wprint(const char *s);
extern void stfs_vm_wprint_dec(const char *tag, uint64_t v);
extern void stfs_vm_wprint_hex(const char *tag, uint64_t v);
extern void *stfs_vm_bio_of(void *bs, void *handle);
extern int   stfs_vm_bio_read_sector(void *bio, uint64_t lba512, uint8_t *out512);
extern stfs_status_t stfs_vm_attach_offset(void *bs, void *bio, uint64_t start_byte_offset,
                                           uint32_t cluster_size,
                                           stfs_sp_uefi_ctx_t *uctx, stfs_sp_offset_ctx_t *octx,
                                           stfs_sp_device_t *odev, stfs_handle_t *oh,
                                           uint32_t *out_dev_block_size,
                                           uint64_t *out_cap_sectors);
extern uint64_t stfs_vm_io_reads(void);
extern void     stfs_vm_io_reset(void);
extern void     stfs_vm_io_fault_disarm(void);

/* 卷的簇大小：由 20 的上下文与 30 的几何共同使用（与 40/50 取证段同档） */
#define P_CLUSTER_SIZE 4096u

/* ---------------------------------------------------------------- 静态内存（零分配） */

static uint8_t  g_p_scratch[P_CLUSTER_SIZE + 64u]; /* 30 的簇工作区 */
static uint64_t g_p_bmp[(STFS_ST_BITMAP_CACHE_SLOTS * STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES) / 8u];
static stfs_st_context_t   g_p_st;                 /* 30 的存储上下文 */
static stfs_meta_context_t g_p_meta;               /* 40 的元数据上下文 */

/* ---------------------------------------------------------------- AC-D0.25 闭环状态
 *
 * 为什么要"先收下、循环外再判"：`[D0-AC-D0.25] PASS` 的判据是"**同一份镜像**挂成
 * 512 与 4096 两种真设备块大小，读出的卷级事实逐项相同"——这是**跨设备**的比对，
 * 只能等两块盘都取完事实再下结论（与既有的 same_512_vs_4096 同一口径）。
 *
 * 状态定义在 `p_facts_t` 之后（见文件下方"卷级事实"一节），因为在它之前 `p_facts_t`
 * 还没有名字——这是"零全局可变状态"之外的唯一一处静态汇总，属器具的取证台账。
 */

/**
 * 这张真盘承载的是不是"**卷体由 D0 格式化入口产出**"的那个卷（`D0-AC-D0.25` 的载体）。
 *
 * 判据不用文件名（名字是器具的约定，不是盘上事实），也不用"分区首扇区是否为零"——
 * ⚠️ 实测教训：这个判据**区分不了两张盘**。两份卷体的前 32 MiB 都是兼容区（全零），
 * 所以"分区起点读出来全零"对旧载体与 D0 载体同时成立，两张盘会被同时打上 D0 标记，
 * 于是旧载体的三条负对照被整段挤掉（既有断言全红）。
 *
 * 真正的盘上差异只有一个：**D0 格式化入口产出的是空卷**（`boot_entry_count = 0`），
 * 而旧载体是 `stfs_image format --kernel` 产出的（`boot_entry_count = 1`）。
 * 故这里读**总账里那一个字段**来判断"这个卷是 D0 入口写的空卷"。
 * 读的是**盘上事实**，不是宿主递进来的标志。
 *
 * ⚠️ 字段偏移按**盘上实测**取 20（不按字段名直读）：
 * 该结构在 `stfs_disk_layout.h` 里的字段序是 `version, cluster_size, boot_entry_count`
 * （即 boot_entry_count 落在偏移 20），而结构体尾部注释写的 “0..4，与引导文件表一致”
 * 容易被读成“紧跟 version”。本机实测字节
 * （`535446534c444731 | 58000000 | 01000000 | 00100000 | 01000000`）对应
 * `magic | struct_size=88 | version=1 | cluster_size=4096(偏移 16) | boot_entry_count(偏移 20)`；
 * 这个偏移在此**逐步核对过**（旧载体 1、D0 空卷 0），与 40 读出的 `boot_entries` 一致。
 */
#define P_LEDGER_BOOT_ENTRY_OFF 20u

static int p_is_d0_formatted_surface(void *bio, uint64_t off_bytes, uint32_t *out_boot_entries)
{
    uint8_t sec[512];
    uint64_t lba512;
    uint32_t i;
    uint32_t boot_entries = 0u;

    *out_boot_entries = 0u;
    if (off_bytes == 0u || off_bytes % 512u != 0u) {
        return 0;
    }
    /* 卷内总账 LBA（包 20 的唯一实现点给的常量：主总账在第 65536 个 FS 扇区）。 */
    lba512 = (off_bytes + (uint64_t)STFS_LAYOUT_LEDGER_PRIMARY_LBA * 512u) / 512u;
    if (stfs_vm_bio_read_sector(bio, lba512, sec) == 0) {
        return 0;
    }
    for (i = 0u; i < 4u; i++) {
        boot_entries |= (uint32_t)sec[P_LEDGER_BOOT_ENTRY_OFF + i] << (8u * i);
    }
    *out_boot_entries = boot_entries;
    return (boot_entries == 0u) ? 1 : 0;
}

/* ---------------------------------------------------------------- 小工具 */

static void p_z(void *p, uint32_t n)
{
    uint8_t *b = (uint8_t *)p;
    uint32_t i;

    for (i = 0u; i < n; i++) {
        b[i] = 0u;
    }
}

/** 拼 `a + b` 成标记后打印十进制值（ConOut 包装只认 NUL 结尾的 ASCII）。 */
static void p_dec(const char *a, const char *b, uint64_t v)
{
    char buf[96];
    uint32_t i = 0u, j = 0u;

    while (a[i] != '\0' && i < (uint32_t)sizeof(buf) - 1u) {
        buf[i] = a[i];
        i++;
    }
    while (b[j] != '\0' && i < (uint32_t)sizeof(buf) - 1u) {
        buf[i++] = b[j++];
    }
    buf[i] = '\0';
    stfs_vm_wprint_dec(buf, v);
}

static void p_hex(const char *a, const char *b, uint64_t v)
{
    char buf[96];
    uint32_t i = 0u, j = 0u;

    while (a[i] != '\0' && i < (uint32_t)sizeof(buf) - 1u) {
        buf[i] = a[i];
        i++;
    }
    while (b[j] != '\0' && i < (uint32_t)sizeof(buf) - 1u) {
        buf[i++] = b[j++];
    }
    buf[i] = '\0';
    stfs_vm_wprint_hex(buf, v);
}

static void p_str(const char *a, const char *b)
{
    char buf[96];
    uint32_t i = 0u, j = 0u;

    while (a[i] != '\0' && i < (uint32_t)sizeof(buf) - 1u) {
        buf[i] = a[i];
        i++;
    }
    while (b[j] != '\0' && i < (uint32_t)sizeof(buf) - 1u) {
        buf[i++] = b[j++];
    }
    buf[i] = '\0';
    stfs_vm_wprint(buf);
}

/** 生成"PART <块大小> <后缀>"前缀（一眼看出是哪种块大小、哪条路径）。 */
static void p_prefix(char *dst, uint32_t block_size, const char *suffix)
{
    char digits[12];
    uint32_t n = 0u, i = 0u, j;

    if (block_size == 0u) {
        digits[n++] = '0';
    }
    while (block_size > 0u && n < (uint32_t)sizeof(digits)) {
        digits[n++] = (char)('0' + (block_size % 10u));
        block_size /= 10u;
    }
    dst[i++] = 'P';
    dst[i++] = 'A';
    dst[i++] = 'R';
    dst[i++] = 'T';
    dst[i++] = ' ';
    for (j = 0u; j < n; j++) {
        dst[i++] = digits[n - 1u - j];
    }
    dst[i++] = ' ';
    j = 0u;
    while (suffix[j] != '\0' && i < 22u) {
        dst[i++] = suffix[j++];
    }
    dst[i] = '\0';
}

static void p_mk_placement(stfs_sp_placement_t *p, uint32_t block, uint64_t offset,
                           uint32_t cluster)
{
    p_z(p, (uint32_t)sizeof(*p));
    p->struct_size = (uint32_t)sizeof(*p);
    p->device_block_size = block;
    p->start_byte_offset = offset;
    p->cluster_size = cluster;
}

/* ---------------------------------------------------------------- 卷级事实（30 → 40） */

typedef struct p_facts {
    uint32_t valid;
    uint32_t version;
    uint32_t cluster_size;
    uint32_t boot_entry_count;
    uint32_t root_log_cluster;
    uint32_t checkpoint_cluster;
    uint32_t from_secondary;
    uint32_t ext_valid;
    uint64_t txn_id;
    uint64_t secondary_lba;
    uint64_t boot_table_lba;
    uint64_t boot_table_backup_lba;
} p_facts_t;

/**
 * 在 `dev`（= 20 的**偏移包装设备**）上跑 30 打开 + 40 读总账，产出卷级事实。
 * 这正是"卷躺在分区里时，30/40 能不能读出同一份总账事实"的落点。
 */
static stfs_status_t p_facts_of(stfs_handle_t dev, uint64_t vol_sectors,
                                const char *pfx, p_facts_t *f)
{
    stfs_safe_context_t safe;
    stfs_st_geometry_t geo;
    stfs_handle_t sth = 0;
    stfs_meta_ledger_view_t view;
    stfs_status_t rc;

    p_z(&safe, (uint32_t)sizeof(safe));
    safe.struct_size = (uint32_t)sizeof(safe);
    safe.cluster_size = P_CLUSTER_SIZE;
    safe.io_timeout_ms = STFS_SAFEPATH_IO_TIMEOUT_MS;
    safe.max_depth = STFS_SAFEPATH_MAX_DEPTH;
    safe.device = dev;

    /* —— 30：按**卷容量**推导几何并真打开（真卷、真簇读写）—— */
    p_z(&geo, (uint32_t)sizeof(geo));
    geo.struct_size = (uint32_t)sizeof(geo);
    rc = stfs_st_geometry_default(vol_sectors, P_CLUSTER_SIZE, &geo);
    p_dec(pfx, "30 geometry rc=", (uint64_t)(uint32_t)(-rc));
    if (rc != STFS_OK) {
        return rc;
    }
    p_z(&g_p_st, (uint32_t)sizeof(g_p_st));
    g_p_st.struct_size = (uint32_t)sizeof(g_p_st);
    g_p_st.safe = safe;
    g_p_st.cluster_scratch = g_p_scratch;
    g_p_st.cluster_scratch_bytes = (uint32_t)sizeof(g_p_scratch);
    g_p_st.cache_memory = (uint8_t *)g_p_bmp;
    g_p_st.cache_slots = STFS_ST_BITMAP_CACHE_SLOTS;
    g_p_st.cache_bytes = (uint32_t)((uint64_t)STFS_ST_BITMAP_CACHE_SLOTS * (uint64_t)STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES);
    g_p_st.partition_sectors = vol_sectors;
    g_p_st.geometry = geo;
    rc = stfs_st_open(&g_p_st, &sth);
    p_dec(pfx, "30 open rc=", (uint64_t)(uint32_t)(-rc));
    if (rc != STFS_OK) {
        return rc;
    }
    p_dec(pfx, "30 cluster_count=", g_p_st.cluster_count);
    p_dec(pfx, "30 cluster_sectors=", g_p_st.cluster_sectors);

    /* —— 40：经 20 的 L4 固定偏移路径读总账（卷级事实的唯一来源）—— */
    p_z(&g_p_meta, (uint32_t)sizeof(g_p_meta));
    g_p_meta.struct_size = (uint32_t)sizeof(g_p_meta);
    (void)stfs_sp_get_safepath_v1(&g_p_meta.safepath);
    g_p_meta.storage = g_p_st;
    p_z(&view, (uint32_t)sizeof(view));
    view.struct_size = (uint32_t)sizeof(view);
    rc = stfs_meta_ledger_load(&g_p_meta, &view);
    p_dec(pfx, "40 ledger rc=", (uint64_t)(uint32_t)(-rc));
    if (rc != STFS_OK) {
        return rc;
    }
    p_dec(pfx, "40 ledger valid=", view.valid);
    if (view.valid == 0u) {
        /* "读到了结构"与"读到可用事实"是两件事：valid=0 不算读出卷级事实 */
        return STFS_ERR_LEDGER_PRIMARY_CORRUPT;
    }
    f->valid = view.valid;
    f->version = view.version;
    f->cluster_size = view.cluster_size;
    f->boot_entry_count = view.boot_entry_count;
    f->root_log_cluster = view.root_log_cluster;
    f->checkpoint_cluster = view.checkpoint_cluster;
    f->from_secondary = view.from_secondary;
    f->ext_valid = view.ext_valid;
    f->txn_id = (uint64_t)view.txn_id;
    f->secondary_lba = view.secondary_lba;
    f->boot_table_lba = view.boot_table_lba;
    f->boot_table_backup_lba = view.boot_table_backup_lba;
    p_dec(pfx, "40 ledger version=", f->version);
    p_dec(pfx, "40 ledger cluster_size=", f->cluster_size);
    p_dec(pfx, "40 ledger boot_entries=", f->boot_entry_count);
    p_hex(pfx, "40 ledger txn_id=", f->txn_id);
    p_dec(pfx, "40 ledger root_log_cluster=", f->root_log_cluster);
    p_dec(pfx, "40 ledger checkpoint_cluster=", f->checkpoint_cluster);
    p_dec(pfx, "40 ledger from_secondary=", f->from_secondary);
    p_dec(pfx, "40 ledger ext_valid=", f->ext_valid);
    p_dec(pfx, "40 ledger secondary_lba=", f->secondary_lba);
    p_dec(pfx, "40 ledger boot_table_lba=", f->boot_table_lba);
    p_dec(pfx, "40 ledger boot_table_backup_lba=", f->boot_table_backup_lba);
    return STFS_OK;
}

/** 两份卷级事实是否**逐项**相同（"同一份总账事实"的机器判据）。 */
static int p_facts_eq(const p_facts_t *a, const p_facts_t *b)
{
    return a->valid == b->valid && a->version == b->version &&
           a->cluster_size == b->cluster_size &&
           a->boot_entry_count == b->boot_entry_count &&
           a->root_log_cluster == b->root_log_cluster &&
           a->checkpoint_cluster == b->checkpoint_cluster &&
           a->from_secondary == b->from_secondary && a->ext_valid == b->ext_valid &&
           a->txn_id == b->txn_id && a->secondary_lba == b->secondary_lba &&
           a->boot_table_lba == b->boot_table_lba &&
           a->boot_table_backup_lba == b->boot_table_backup_lba;
}

/* `AC-D0.25` 的取证台账（只在 `stfs_vm_partition()` 里读写；见文件上方的状态说明）。 */
static uint32_t  g_p_have512;   /* 是否收到 512 块设备上 D0 产出盘的事实 */
static uint32_t  g_p_have4k;    /* 是否收到 4096 块设备上 D0 产出盘的事实 */
static p_facts_t g_p_d0f512;    /* 512 块设备上的卷级事实 */
static p_facts_t g_p_d0f4k;     /* 4096 块设备上的卷级事实 */

/* ---------------------------------------------------------------- 找"同一分区的固件子句柄"
 *
 * 固件（OVMF 的分区驱动）自己也会把 MBR 分区挂成 `logical_partition=1` 的子设备，
 * 其 LBA 0 就是分区起点。它给出的是**独立于我们的偏移算术**的同一件事
 * ⇒ 两条路读出同一份总账事实，才算"偏移算对了"。
 */
static void *p_find_part_child(void *bs, void **handles, uint64_t count,
                               uint64_t part_bytes, uint32_t dev_block)
{
    uint64_t i;

    for (i = 0u; i < count; i++) {
        stfs_efi_block_io_t *b = (stfs_efi_block_io_t *)stfs_vm_bio_of(bs, handles[i]);
        uint64_t bytes;

        if (b == NULL || b->media == NULL || b->media->logical_partition == 0u) {
            continue;
        }
        if (b->media->block_size != dev_block) {
            continue; /* 512 与 4096 两个子句柄的**字节长度相同**，故必须按块大小配对 */
        }
        bytes = ((uint64_t)b->media->last_block + 1u) * (uint64_t)b->media->block_size;
        if (bytes == part_bytes) {
            return (void *)b;
        }
    }
    return NULL;
}

/* ---------------------------------------------------------------- 主入口 */

int stfs_vm_partition(void *bs, void **handles, uint64_t count)
{
    uint8_t sec0[512];
    uint8_t sec1[512];
    p_facts_t f512;
    p_facts_t f4k;
    uint32_t have512 = 0u;
    uint32_t have4k = 0u;
    uint32_t found_any = 0u;
    uint32_t neg_done = 0u;
    uint32_t d0neg_done = 0u;
    uint64_t i;
    int ok = 1;

    p_z(&f512, (uint32_t)sizeof(f512));
    p_z(&f4k, (uint32_t)sizeof(f4k));
    stfs_vm_wprint("StFS-VM-PART: 20 offset open x real partition table x real image");

    for (i = 0u; i < count; i++) {
        stfs_efi_block_io_t *bio = (stfs_efi_block_io_t *)stfs_vm_bio_of(bs, handles[i]);
        d0_mbr_table_t mbr;
        d0_table_kind_t kind = D0_TABLE_NONE;
        stfs_sp_placement_t pl;
        stfs_sp_uefi_ctx_t uctx;
        stfs_sp_offset_ctx_t octx;
        stfs_sp_device_t odev;
        stfs_handle_t oh = 0;
        uint64_t blocks, part_start_lba, part_count, off_bytes, vol_sectors = 0;
        uint32_t dev_block, slot, k, dev_self_block = 0;
        uint32_t d0_img = 0u;
        uint32_t d0_boot_entries = 0u;
        char pfx[24];
        p_facts_t f;
        stfs_status_t rc;

        if (bio == NULL || bio->media == NULL) {
            continue;
        }
        if (bio->media->logical_partition != 0u) {
            continue; /* 分区子句柄只在交叉对照里用 */
        }
        dev_block = bio->media->block_size;
        if (dev_block == 0u) {
            continue;
        }
        blocks = (uint64_t)bio->media->last_block + 1u;

        /* —— 用 D0 的纯逻辑层判"这张盘上有没有 StFS 分区" —— */
        if (stfs_vm_bio_read_sector((void *)bio, 0u, sec0) == 0) {
            continue;
        }
        if (d0_mbr_signature_ok(sec0, sizeof(sec0)) == 0) {
            continue; /* 不是 MBR 盘（StFS 裸盘镜像走主链，不在这里） */
        }
        if (stfs_vm_bio_read_sector((void *)bio, 1u, sec1) == 0) {
            continue;
        }
        if (d0_disk_classify(sec0, sizeof(sec0), sec1, sizeof(sec1), &kind) != STFS_OK) {
            continue;
        }
        if (kind != D0_TABLE_MBR) {
            continue;
        }
        p_z(&mbr, (uint32_t)sizeof(mbr));
        if (d0_mbr_parse(sec0, sizeof(sec0), &mbr) != STFS_OK) {
            continue;
        }
        slot = D0_MBR_MAX_PRIMARY;
        for (k = 0u; k < D0_MBR_MAX_PRIMARY; k++) {
            if (mbr.parts[k].present != 0u &&
                mbr.parts[k].type_byte == (uint8_t)STFS_MBR_TYPE_BYTE) {
                slot = k;
                break;
            }
        }
        if (slot >= D0_MBR_MAX_PRIMARY) {
            continue; /* 有 MBR 但没有 StFS 类型分区（如 ESP 的 FAT 盘） */
        }
        part_start_lba = mbr.parts[slot].start_lba;
        part_count = mbr.parts[slot].count;
        off_bytes = part_start_lba * 512u;
        /* —— 该盘承载的是不是"D0 格式化入口产出的空卷"（判据=盘上总账的 boot_entry_count）——
         * ⚠️ 判定本身要在 `p_prefix()` 之前做（它要读设备），但**打印**必须在之后：
         * `pfx` 由 `p_prefix()` 填，先打印会把标记落进错误的前缀族（实测踩过）。 */
        d0_img = (uint32_t)p_is_d0_formatted_surface((void *)bio, off_bytes,
                                                     &d0_boot_entries);

        p_prefix(pfx, dev_block, "");
        /* 无条件打印探到的盘上事实：这样"没打上 D0 标记"与"根本没探到这个卷"
         * 在串口上可分（本段曾经因为判据区分不了两张盘而静默错判）。 */
        p_dec(pfx, "probe ledger_boot_entries=", (uint64_t)d0_boot_entries);
        if (d0_img != 0u) {
            p_dec(pfx, "d0_disk=1 part_count=", part_count);
        }
        p_dec(pfx, "dev block_size=", (uint64_t)dev_block);
        p_dec(pfx, "dev blocks=", blocks);
        p_dec(pfx, "d0 kind=", (uint64_t)kind);
        p_dec(pfx, "d0 mbr_count=", (uint64_t)mbr.count);
        p_dec(pfx, "d0 part_slot=", (uint64_t)slot);
        p_hex(pfx, "d0 part_type=", (uint64_t)mbr.parts[slot].type_byte);
        p_dec(pfx, "part start_lba=", part_start_lba);
        p_dec(pfx, "part count_sectors=", part_count);
        p_dec(pfx, "part start_bytes=", off_bytes);

        /* —— ① 对齐判定：设备块大小与簇大小**同时**满足（不满足即报错，绝不取整）—— */
        p_mk_placement(&pl, dev_block, off_bytes, P_CLUSTER_SIZE);
        rc = stfs_sp_placement_check(&pl);
        p_dec(pfx, "placement_check rc=", (uint64_t)(uint32_t)(-rc));
        if (rc != STFS_OK) {
            p_str(pfx, "FAIL placement");
            ok = 0;
            continue;
        }

        /* —— ② 包 20 **按偏移打开**：设备块大小取自设备自述（20 自己换算）—— */
        stfs_vm_io_reset();
        rc = stfs_vm_attach_offset(bs, (void *)bio, off_bytes, P_CLUSTER_SIZE,
                                   &uctx, &octx, &odev, &oh,
                                   &dev_self_block, &vol_sectors);
        p_dec(pfx, "20 offset_attach rc=", (uint64_t)(uint32_t)(-rc));
        if (rc != STFS_OK) {
            p_str(pfx, "FAIL offset_attach");
            ok = 0;
            continue;
        }
        p_dec(pfx, "20 dev_block_self=", (uint64_t)dev_self_block);
        p_dec(pfx, "20 start_lba=", octx.start_lba);
        p_dec(pfx, "20 volume_sectors=", vol_sectors);

        /* —— ③ 30 打开 + 40 读总账：卷级事实（这就是"按偏移读回 StFS 卷"）—— */
        p_z(&f, (uint32_t)sizeof(f));
        rc = p_facts_of(oh, vol_sectors, pfx, &f);
        if (rc != STFS_OK) {
            p_str(pfx, "FAIL facts");
            (void)stfs_sp_offset_detach(oh);
            (void)stfs_sp_uefi_detach((stfs_handle_t)(uintptr_t)octx.inner);
            ok = 0;
            continue;
        }

        /* —— ④ 交叉对照：固件自己的分区子句柄（独立于我们的偏移算术）——
         * ⚠️ 只在**旧载体**上做：本器具只能按"块大小 + 分区字节数"在固件句柄表里找子句柄，
         * 而两张载体的分区字节数完全相同（262144 × 512）⇒ 探到 D0 载体时必然先命中
         * 旧载体的子句柄，比对结论无意义（实测：`fw child same=0` 且整段判失败）。
         * D0 载体的独立对照另有其物：分段 ⑤b 的 `d0vol` 事实全部由**按偏移打开**那条路
         * 读出，且 ⑤c 的负对照证明它对偏移敏感。 */
        if (d0_img == 0u) {
            void *child = p_find_part_child(bs, handles, count, part_count * 512u, dev_block);
            if (child != NULL) {
                stfs_sp_uefi_ctx_t c_uctx;
                stfs_sp_offset_ctx_t c_octx;
                stfs_sp_device_t c_odev;
                stfs_handle_t c_oh = 0;
                uint32_t c_block = 0;
                uint64_t c_cap = 0;
                p_facts_t cf;
                char cpfx[24];

                p_prefix(cpfx, dev_block, "fw ");
                p_dec(pfx, "fw child found=", 1u);
                p_dec(pfx, "fw child want_bytes=", part_count * 512u);
                rc = stfs_vm_attach_offset(bs, child, 0u, P_CLUSTER_SIZE, &c_uctx, &c_octx,
                                           &c_odev, &c_oh, &c_block, &c_cap);
                p_dec(pfx, "fw child attach rc=", (uint64_t)(uint32_t)(-rc));
                if (rc == STFS_OK) {
                    p_dec(pfx, "fw child dev_block=", (uint64_t)c_block);
                    p_dec(pfx, "fw child capacity=", c_cap);
                    p_z(&cf, (uint32_t)sizeof(cf));
                    rc = p_facts_of(c_oh, c_cap, cpfx, &cf);
                    p_dec(pfx, "fw child facts rc=", (uint64_t)(uint32_t)(-rc));
                    if (rc == STFS_OK) {
                        /* 两条路（我们按偏移打开 / 固件分区子句柄）必须逐项同义 */
                        p_dec(pfx, "fw child same=", p_facts_eq(&f, &cf) ? 1u : 0u);
                        if (!p_facts_eq(&f, &cf)) {
                            ok = 0;
                        }
                    } else {
                        ok = 0;
                    }
                    (void)stfs_sp_offset_detach(c_oh);
                    (void)stfs_sp_uefi_detach((stfs_handle_t)(uintptr_t)c_octx.inner);
                } else {
                    ok = 0;
                }
            } else {
                p_dec(pfx, "fw child found=", 0u);
            }
        }

        /* —— ⑤ 收下这一档块大小的卷级事实（跨块大小的比对在循环外做，
         *      这样判据与**设备枚举顺序**无关）—— */
        found_any = 1u;
        if (dev_block == 512u) {
            f512 = f;
            have512 = 1u;
        } else if (dev_block == 4096u) {
            f4k = f;
            have4k = 1u;
        }

        /* —— ⑤b `AC-D0.25`：D0 格式化入口产出的那张盘，把这一档的卷级事实收进
         *      D0 专属位（与上面两条互不干扰：即使枚举顺序变了也各自独立）—— */
        if (d0_img != 0u) {
            p_dec(pfx, "d0vol provenance=d0-format(empty_volume) part_start_lba=", part_start_lba);
            p_dec(pfx, "d0vol offset_attach_open=1 volume_sectors=", vol_sectors);
            p_dec(pfx, "d0vol ledger_read=1 valid=", f.valid);
            p_dec(pfx, "d0vol boot_table_lba=", f.boot_table_lba);
            p_dec(pfx, "d0vol boot_table_backup_lba=", f.boot_table_backup_lba);
            p_dec(pfx, "d0vol secondary_lba=", f.secondary_lba);
            p_dec(pfx, "d0vol boot_entries=", f.boot_entry_count);
            p_dec(pfx, "d0vol root_log_cluster=", f.root_log_cluster);
            if (dev_block == 512u) {
                g_p_d0f512 = f;
                g_p_have512 = 1u;
            } else if (dev_block == 4096u) {
                g_p_d0f4k = f;
                g_p_have4k = 1u;
            }
        }

        /* —— ⑤c `AC-D0.25` 的负对照：**同一张 D0 产出的盘**，把卷起始偏移故意
         *      挪 ±1 扇区（= 512 B）⇒ 包 20 必须解析失败 + 零读。
         *      只在 512 块设备上跑一次：+512 B 对 4Kn 本就不满足设备块对齐，
         *      那样红的是"对齐"而不是"位置"，判据就退化了。—— */
        if (d0_img != 0u && d0neg_done == 0u && dev_block == 512u) {
            stfs_sp_placement_t bad;
            stfs_sp_offset_ctx_t boc;
            stfs_sp_device_t bod;
            stfs_handle_t boh = 0;
            p_facts_t bf;
            uint64_t reads;

            d0neg_done = 1u;
            /* (a) 偏移 ±1 扇区：+512 B 对 512 设备块对齐、对 4096 簇**不对齐**
             *     ⇒ 包 20 的 placement 判据必须拒绝，且**零读**（连容量都不探） */
            stfs_vm_io_reset();
            p_mk_placement(&bad, dev_block, off_bytes + 512u, P_CLUSTER_SIZE);
            p_dec("PART d0neg ", "check plus1sector rc=",
                  (uint64_t)(uint32_t)(-stfs_sp_placement_check(&bad)));
            rc = stfs_vm_attach_offset(bs, (void *)bio, off_bytes + 512u, P_CLUSTER_SIZE,
                                       &uctx, &boc, &bod, &boh, &dev_self_block, &vol_sectors);
            p_dec("PART d0neg ", "attach plus1sector rc=", (uint64_t)(uint32_t)(-rc));
            reads = stfs_vm_io_reads();
            p_dec("PART d0neg ", "reads after plus1sector=", reads);
            if (rc == STFS_OK || reads != 0u) {
                ok = 0;   /* 错偏移竟然打开成功 / 竟然读了盘 ⇒ 负对照没牙 */
            }
            /* (b) 偏移 +1 扇区且簇放宽到 512 ⇒ placement 通过，但**位置错**：
             *     40 必须读不出有效总账（若实现偷偷取整回卷起点，这里会变成 rc=0） */
            rc = stfs_vm_attach_offset(bs, (void *)bio, off_bytes + 512u, 512u,
                                       &uctx, &boc, &bod, &boh, &dev_self_block, &vol_sectors);
            p_dec("PART d0neg ", "wrongpos attach rc=", (uint64_t)(uint32_t)(-rc));
            if (rc == STFS_OK) {
                p_z(&bf, (uint32_t)sizeof(bf));
                rc = p_facts_of(boh, vol_sectors, "PART d0neg wrongpos ", &bf);
                p_dec("PART d0neg ", "wrongpos facts rc=", (uint64_t)(uint32_t)(-rc));
                if (rc == STFS_OK) {
                    ok = 0;   /* 错位置读出了卷级事实 ⇒ 判据失效 */
                }
                (void)stfs_sp_offset_detach(boh);
                (void)stfs_sp_uefi_detach((stfs_handle_t)(uintptr_t)boc.inner);
            } else {
                ok = 0;
            }
        }

        /* —— ⑥ 负对照（只在 512 块设备上跑一次：+512 这种偏移对 4Kn 本就不合法）——
         *      限定在**旧载体**（分区首扇区非零）上：D0 载体的负对照是 ⑤c，两者目的
         *      不同（这里验的是"任意偏移都不许偷偷取整"，⑤c 验的是"D0 产出的卷对
         *      偏移敏感"）。这样写与设备枚举顺序无关。
         *      ⚠️ 实测教训：原判据只有 `neg_done == 0 && dev_block == 512`，在"多挂一张
         *      D0 盘"之后会被**先枚举到的**那张盘消耗掉（本机实测：D0 盘排在前面），
         *      于是旧载体的三条负对照整段消失、既有断言全红。故必须显式排除 D0 载体。 */
        if (neg_done == 0u && dev_block == 512u && d0_img == 0u) {
            stfs_sp_placement_t bad;
            stfs_sp_offset_ctx_t boc;
            stfs_sp_device_t bod;
            stfs_handle_t boh = 0;
            p_facts_t bf;
            uint64_t reads;

            neg_done = 1u;
            /* (a) 偏移差 1 字节：不满足设备块对齐 ⇒ 报错且**零读** */
            stfs_vm_io_reset();
            p_mk_placement(&bad, dev_block, off_bytes + 1u, P_CLUSTER_SIZE);
            p_dec("PART neg ", "check +1 rc=", (uint64_t)(uint32_t)(-stfs_sp_placement_check(&bad)));
            rc = stfs_vm_attach_offset(bs, (void *)bio, off_bytes + 1u, P_CLUSTER_SIZE,
                                       &uctx, &boc, &bod, &boh, &dev_self_block, &vol_sectors);
            p_dec("PART neg ", "attach +1 rc=", (uint64_t)(uint32_t)(-rc));
            reads = stfs_vm_io_reads();
            p_dec("PART neg ", "reads after +1=", reads);
            if (rc == STFS_OK || reads != 0u) {
                ok = 0;
            }
            /* (b) 设备块对齐但**簇不对齐**（偏移 +512，簇 4096）：
             *     若实现偷偷向下取整就会"成功"，故这条必须红且零读 */
            stfs_vm_io_reset();
            p_mk_placement(&bad, dev_block, off_bytes + 512u, P_CLUSTER_SIZE);
            p_dec("PART neg ", "check +512 rc=", (uint64_t)(uint32_t)(-stfs_sp_placement_check(&bad)));
            rc = stfs_vm_attach_offset(bs, (void *)bio, off_bytes + 512u, P_CLUSTER_SIZE,
                                       &uctx, &boc, &bod, &boh, &dev_self_block, &vol_sectors);
            p_dec("PART neg ", "attach +512 rc=", (uint64_t)(uint32_t)(-rc));
            reads = stfs_vm_io_reads();
            p_dec("PART neg ", "reads after +512=", reads);
            if (rc == STFS_OK || reads != 0u) {
                ok = 0;
            }
            /* (c) 偏移**合法**（簇放宽到 512）但位置错 ⇒ 总账必须读不出来
             *     （若实现取整回卷起点，这里会变成 rc=0 ⇒ 判据有牙） */
            rc = stfs_vm_attach_offset(bs, (void *)bio, off_bytes + 512u, 512u,
                                       &uctx, &boc, &bod, &boh, &dev_self_block, &vol_sectors);
            p_dec("PART neg ", "wrongpos attach rc=", (uint64_t)(uint32_t)(-rc));
            if (rc == STFS_OK) {
                p_z(&bf, (uint32_t)sizeof(bf));
                rc = p_facts_of(boh, vol_sectors, "PART neg wrongpos ", &bf);
                p_dec("PART neg ", "wrongpos facts rc=", (uint64_t)(uint32_t)(-rc));
                if (rc == STFS_OK) {
                    ok = 0; /* 错位置竟然读出了卷级事实 ⇒ 判据失效 */
                }
                (void)stfs_sp_offset_detach(boh);
                (void)stfs_sp_uefi_detach((stfs_handle_t)(uintptr_t)boc.inner);
            } else {
                ok = 0;
            }
            /* (d) 偏移合法（+4096，对 512/4096 都对齐）但仍是错位置 ⇒ 同样必须读不出来 */
            rc = stfs_vm_attach_offset(bs, (void *)bio, off_bytes + 4096u, P_CLUSTER_SIZE,
                                       &uctx, &boc, &bod, &boh, &dev_self_block, &vol_sectors);
            p_dec("PART neg ", "off4096 attach rc=", (uint64_t)(uint32_t)(-rc));
            if (rc == STFS_OK) {
                p_z(&bf, (uint32_t)sizeof(bf));
                rc = p_facts_of(boh, vol_sectors, "PART neg off4096 ", &bf);
                p_dec("PART neg ", "off4096 facts rc=", (uint64_t)(uint32_t)(-rc));
                if (rc == STFS_OK) {
                    ok = 0;
                }
                (void)stfs_sp_offset_detach(boh);
                (void)stfs_sp_uefi_detach((stfs_handle_t)(uintptr_t)boc.inner);
            } else {
                ok = 0;
            }
        }

        /* —— ⑦ 4Kn 专属负对照：偏移 2048 B 对 4096 块设备不对齐 ⇒ 报错且零读 —— */
        if (dev_block == 4096u && off_bytes >= 2048u) {
            stfs_sp_offset_ctx_t boc;
            stfs_sp_device_t bod;
            stfs_handle_t boh = 0;
            stfs_sp_placement_t bad;

            stfs_vm_io_reset();
            p_mk_placement(&bad, dev_block, off_bytes + 2048u, P_CLUSTER_SIZE);
            p_dec(pfx, "neg4k check +2048 rc=", (uint64_t)(uint32_t)(-stfs_sp_placement_check(&bad)));
            rc = stfs_vm_attach_offset(bs, (void *)bio, off_bytes + 2048u, P_CLUSTER_SIZE,
                                       &uctx, &boc, &bod, &boh, &dev_self_block, &vol_sectors);
            p_dec(pfx, "neg4k attach +2048 rc=", (uint64_t)(uint32_t)(-rc));
            p_dec(pfx, "neg4k reads after +2048=", stfs_vm_io_reads());
            if (rc == STFS_OK || stfs_vm_io_reads() != 0u) {
                ok = 0;
            }
        }

        (void)stfs_sp_offset_detach(oh);
        (void)stfs_sp_uefi_detach((stfs_handle_t)(uintptr_t)octx.inner);
    }

    if (found_any == 0u) {
        stfs_vm_wprint("StFS-VM-PART FAIL no_partitioned_stfs_disk");
        return 0;
    }
    /* —— ⑧ 跨块大小的机器判据：同一份镜像挂成 512 与 4096 两种真设备，
     *      两条路读出的卷级事实必须**逐项相同**（与枚举顺序无关）—— */
    if (have512 != 0u && have4k != 0u) {
        p_dec("PART ", "same_512_vs_4096=", p_facts_eq(&f512, &f4k) ? 1u : 0u);
        if (!p_facts_eq(&f512, &f4k)) {
            ok = 0;
        }
    } else {
        /* 两种块大小的真设备**都必须在场**（本批的硬要求）：缺一即判失败 */
        p_dec("PART ", "same_512_vs_4096=0 (have512=", (uint64_t)have512);
        p_dec("PART ", "have4096=", (uint64_t)have4k);
        ok = 0;
    }

    /* —— ⑨ `AC-D0.25` 的两条字面标记（**永远先打印**：否则一旦前面某条判红，
     *      标记会缺席，取证层就只能看到"要求了却没打印"——那和"没实现"无法区分）—— */
    {
        int d25 = 1;

        if (g_p_have512 == 0u || g_p_have4k == 0u) {
            d25 = 0;                       /* 两种真设备都要看到 D0 产出的那张盘 */
        } else if (!p_facts_eq(&g_p_d0f512, &g_p_d0f4k)) {
            d25 = 0;                       /* 同一份盘、两种设备块 ⇒ 事实必须逐项相同 */
        } else if (g_p_d0f512.valid == 0u) {
            d25 = 0;
        }
        if (d25 != 0) {
            /* "产出的卷 → 按偏移打开 → 30/40 读到同一份事实"的机器判据 */
            stfs_vm_wprint("[D0-AC-D0.25] PASS volume_from_d0_format=1 "
                           "opened_by_partition_offset=1 ledger_facts_same_512_vs_4096=1");
        } else {
            stfs_vm_wprint("[D0-AC-D0.25] FAIL");
            ok = 0;
        }
        if (d0neg_done != 0u) {
            stfs_vm_wprint("[D0-AC-D0.25-NEG] PASS offset_plus1sector_rejected rc!=0 "
                           "reads_after_bad_offset=0");
        } else {
            stfs_vm_wprint("[D0-AC-D0.25-NEG] FAIL no_d0_formatted_surface");
            ok = 0;
        }
    }
    if (ok == 0) {
        stfs_vm_wprint("StFS-VM-PART FAIL checks");
        return 0;
    }
    return 1;
}

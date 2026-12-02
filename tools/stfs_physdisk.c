/*
 * stfs_physdisk.c — 宿主侧**物理盘（按盘号）**访问 + 真盘护栏（见 stfs_physdisk.h）
 * ============================================================================
 * 归属：`stoa-impl/tools/`（共享工程工具；不是包交付面）。归属依据见头注释三条。
 *
 * **盘无关**（2026-09-28 起，`dev/onsite-98`）：授权不再绑定"盘 0 / INTEL / 119.24 GiB"
 * 这组旧目标盘的身份，而是"**操作者显式声明的这一块盘**"：盘号由 `--disk N` 给出
 * （禁止自动挑盘），身份由 `--expect-serial <SN>` **硬闸**钉死；宿主保护由
 * `IsBoot` / `IsSystem` 判据承担。
 *
 * 结构（三段，边界清楚）：
 *   §1 纯逻辑：盘号显式性 / 序列号硬闸 / 各判据 / 身份解析与打印 —— **不碰设备**，可离线自测。
 *   §2 魔数打点：只经包 20 的设备 vtable 写 1 个扇区 + 读回比对（平台无关）。
 *   §3 平台分派：Windows 用 CreateFileW + IOCTL 取**实际身份**（含 IsBoot/IsSystem 派生）；
 *                其余平台一律 `STFS_ERR_NOT_SUPPORTED`（如实不可用，不假装）。
 *
 * 依赖：只用**公开面**——`safepath.h`（包 20 的设备接口与 `stfs_sp_user_*`）与
 *       `d0_part_table.h`（D0 公开面：扇区 0 的字节级解析）。**不碰任何包内头**。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "stfs_physdisk.h"
#include "d0_part_table.h"   /* D0 公开面：扇区 0 字节级解析（分区数来源②） */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define STFS_PHYS_SECTOR_BYTES 512u
#define STFS_PHYS_NAME_CAP     64u

/* ==========================================================================
 * §1 纯逻辑（不碰设备）
 * ========================================================================== */

const char *const stfs_phys_deny_models[STFS_PHYS_DENY_MODEL_COUNT] = {
    "SAMSUNG",   /* 宿主系统盘（C: 在其上）—— 绝不能碰 */
    "TOSHIBA",   /* 工作盘（F: 及其它数据盘都在其上）—— 绝不能碰 */
    "faspeed"    /* 伪装盘：与旧目标盘**同容量**（容量不足以认盘）—— 绝不能碰 */
};

static uint32_t phys_upper(char c)
{
    if (c >= 'a' && c <= 'z') {
        return (uint32_t)(unsigned char)(c - 'a' + 'A');
    }
    return (uint32_t)(unsigned char)c;
}

/** 大小写不敏感的子串包含（只对 ASCII 折叠；中文/UTF-8 字节原样比较）。 */
static int phys_contains_ci(const char *hay, const char *needle)
{
    size_t hn;
    size_t nn;
    size_t i;
    size_t j;

    if (hay == NULL || needle == NULL) {
        return 0;
    }
    nn = strlen(needle);
    if (nn == 0u) {
        return 0;
    }
    hn = strlen(hay);
    if (hn < nn) {
        return 0;
    }
    for (i = 0u; i + nn <= hn; i++) {
        for (j = 0u; j < nn; j++) {
            if (phys_upper(hay[i + j]) != phys_upper(needle[j])) {
                break;
            }
        }
        if (j == nn) {
            return 1;
        }
    }
    return 0;
}

/** 去尾空白（定义在下方；`stfs_phys_serial_ok()` 先用，故前置声明）。 */
static void phys_trim(char *s);

/** 大小写不敏感的**整串**相等（去尾空白后）。 */
static int phys_streq_ci(const char *a, const char *b)
{
    size_t i;

    if (a == NULL || b == NULL) {
        return 0;
    }
    for (i = 0u; a[i] != '\0' && b[i] != '\0'; i++) {
        if (phys_upper(a[i]) != phys_upper(b[i])) {
            return 0;
        }
    }
    return (a[i] == '\0' && b[i] == '\0') ? 1 : 0;
}

/** 容量**合理性下限**判据（不是身份判据）：读不到 / 0 / 小于下限 ⇒ 0（拒）。 */
static int phys_size_floor_ok(uint64_t size)
{
    return (size >= (uint64_t)STFS_PHYS_MIN_BYTES) ? 1 : 0;
}

stfs_phys_verdict_t stfs_phys_disk_allowed(uint32_t disk_no)
{
    /* **盘无关**：只要求"操作者显式声明了一个合法盘号"。
     * 没有默认盘、没有自动挑盘：`STFS_PHYS_DISK_UNSET` 与越界值一律拒。 */
    if (disk_no == (uint32_t)STFS_PHYS_DISK_UNSET) {
        return STFS_PHYS_DENY_DISK_NO;
    }
    if (disk_no > (uint32_t)STFS_PHYS_MAX_DISK) {
        return STFS_PHYS_DENY_DISK_NO;
    }
    return STFS_PHYS_ALLOW;
}

int stfs_phys_identity_same(const stfs_phys_identity_t *a, const stfs_phys_identity_t *b)
{
    if (a == NULL || b == NULL) {
        return 0;
    }
    if (a->number_known != b->number_known || a->number != b->number) { return 0; }
    if (a->serial_known != b->serial_known || strcmp(a->serial, b->serial) != 0) { return 0; }
    if (a->model_known != b->model_known || strcmp(a->model, b->model) != 0) { return 0; }
    if (a->size_known != b->size_known || a->size_bytes != b->size_bytes) { return 0; }
    if (a->sector_known != b->sector_known || a->sector_bytes != b->sector_bytes) { return 0; }
    if (a->is_boot_known != b->is_boot_known || a->is_boot != b->is_boot) { return 0; }
    if (a->is_system_known != b->is_system_known || a->is_system != b->is_system) { return 0; }
    return 1;
}

int stfs_phys_serial_ok(const stfs_phys_identity_t *id, const char *expect_serial)
{
    char want[STFS_PHYS_NAME_CAP];
    size_t n;

    if (id == NULL || id->serial_known == 0u || expect_serial == NULL) {
        return 0;   /* 未给期望值 / 实测读不到 ⇒ fail closed */
    }
    n = strlen(expect_serial);
    if (n == 0u || n >= sizeof(want)) {
        return 0;
    }
    memcpy(want, expect_serial, n + 1u);
    phys_trim(want);
    if (want[0] == '\0') {
        return 0;
    }
    return phys_streq_ci(id->serial, want);
}

/* 判据 ⓪~⑤ 的**唯一实现**（两条护栏共用；避免重复实现同一套身份判据）。 */
static stfs_phys_verdict_t phys_guard_pre(const stfs_phys_identity_t *id, uint32_t requested,
                                          const char *expect_serial, uint32_t allow_listed)
{
    uint32_t i;

    if (id == NULL) {
        return STFS_PHYS_DENY_NUMBER;   /* 读不到身份 ⇒ 拒（fail closed） */
    }
    if (stfs_phys_disk_allowed(requested) != STFS_PHYS_ALLOW) {
        return STFS_PHYS_DENY_DISK_NO;
    }
    /* ⓪ 毒盘黑名单（按 Model，**不依赖盘号**：盘号会因换线而漂移）。 */
    /* allow_listed（= 操作者显式给了 --range-only，维护者 2026-09-29 授权"红线完全放宽"）
     * ⇒ 跳过毒盘黑名单。默认路径**仍然拦**；放宽在结论与 why() 里可见。 */
    if (allow_listed == 0u && id->model_known != 0u) {
        for (i = 0u; i < STFS_PHYS_DENY_MODEL_COUNT; i++) {
            if (phys_contains_ci(id->model, stfs_phys_deny_models[i]) != 0) {
                return STFS_PHYS_DENY_BLACKLIST;
            }
        }
    }
    /* ① 宿主保护：IsBoot（宿主 OS 卷所在盘）—— 读不到也拒。 */
    if (id->is_boot_known == 0u || id->is_boot != 0u) {
        return STFS_PHYS_DENY_BOOT;
    }
    /* ② 宿主保护：IsSystem（宿主系统分区 / ESP / 活动分区所在盘）—— 读不到也拒。 */
    if (id->is_system_known == 0u || id->is_system != 0u) {
        return STFS_PHYS_DENY_SYSTEM;
    }
    /* ③ Number == 请求盘号（读不到 ⇒ 拒）。 */
    if (id->number_known == 0u || id->number != requested) {
        return STFS_PHYS_DENY_NUMBER;
    }
    /* ④ **序列号硬闸**（身份判据；不一致 / 未给 / 读不到 ⇒ 拒）。 */
    if (stfs_phys_serial_ok(id, expect_serial) == 0) {
        return STFS_PHYS_DENY_SERIAL;
    }
    /* ⑤ 容量合理性下限（读不到 / 0 / 过小 ⇒ 拒）。 */
    if (id->size_known == 0u || phys_size_floor_ok(id->size_bytes) == 0) {
        return STFS_PHYS_DENY_SIZE;
    }
    return STFS_PHYS_ALLOW;   /* ⓪~⑤ 全过（判据⑥ 由各调用方自行施加） */
}

int stfs_phys_path_is_device_like(const char *path_utf8)
{
    if (path_utf8 == NULL || path_utf8[0] == '\0') {
        return 1;   /* fail closed：没有路径就不是合法镜像 */
    }
    if (strncmp(path_utf8, "\\\\.\\", 4) == 0) {
        return 1;   /* \\.\PhysicalDriveN / \\.\X: 等设备命名空间 */
    }
#if defined(_WIN32)
    if (_strnicmp(path_utf8, "\\\\?\\Volume", 10) == 0) {
        return 1;
    }
    if (_strnicmp(path_utf8, "\\\\?\\GLOBALROOT", 15) == 0) {
        return 1;
    }
#endif
    return 0;
}

stfs_phys_verdict_t stfs_phys_guard(const stfs_phys_identity_t *id, uint32_t requested,
                                    const char *expect_serial, uint32_t allow_stfs_part)
{
    stfs_phys_verdict_t pre = phys_guard_pre(id, requested, expect_serial, 0u);

    if (pre != STFS_PHYS_ALLOW) {
        return pre;   /* ⓪~⑤ 不中 ⇒ 原样返回（fail closed） */
    }
    /* ⑥ Partitions == 0（读不到/两来源冲突取更严者后仍无法确认 ⇒ 拒）。
     *
     * ★ opt-in 放宽（`allow_stfs_part`，命令行 `--allow-stfs-partition`，**默认 0**）：
     *   格式化后盘上**必有** StFS 分区 ⇒ 严格口径会把"文件级操作"自锁
     *   （真盘实测暴露）。放宽的判据是**"LBA0 的 MBR 里每一个 present 分区项都是 StFS 类型"**：
     *     · 混合盘（StFS + 任何非 StFS 项）⇒ stfs_parts != partitions ⇒ **仍然拒**；
     *     · 那个分区不是 StFS 类型 ⇒ stfs_parts == 0 ⇒ **仍然拒**；
     *     · 来源①(ioctl) 报的比来源②(字节) 认得多 ⇒ 不相等 ⇒ **仍然拒**（fail closed）；
     *     · 非 MBR（GPT）/ 扇区 0 读不到 ⇒ stfs_parts_known == 0 ⇒ **仍然拒**。
     *   即放宽只把"StFS 自己的分区"算作合法占用，**不**放松成"任何分区都行"。
     *   成立时返回 `STFS_PHYS_ALLOW_STFS_PART`（**不是** `ALLOW`）⇒ 日志里看得出放宽了。 */
    if (id->partitions_known == 0u) {
        return STFS_PHYS_DENY_PARTITIONS;
    }
    if (id->partitions == 0u) {
        return STFS_PHYS_ALLOW;            /* 未分区：现行严格路径，逐字不变 */
    }
    if (allow_stfs_part != 0u && id->stfs_parts_known != 0u && id->stfs_parts != 0u &&
        id->stfs_parts == id->partitions) {
        return STFS_PHYS_ALLOW_STFS_PART;
    }
    return STFS_PHYS_DENY_PARTITIONS;
}

stfs_phys_verdict_t stfs_phys_guard_range(const stfs_phys_identity_t *id, uint32_t requested,
                                          const char *expect_serial,
                                          uint64_t start_lba, uint64_t count_sectors,
                                          uint32_t allow_range)
{
    stfs_phys_verdict_t pre;
    uint64_t disk_sectors, end_lba;
    uint32_t i, inside = 0u, free_range = 1u;

    if (allow_range == 0u) {
        return STFS_PHYS_DENY_PARTITIONS;   /* 默认：严格语义一字不变 */
    }
    pre = phys_guard_pre(id, requested, expect_serial, (allow_range != 0u) ? 1u : 0u);
    if (pre != STFS_PHYS_ALLOW) {
        return pre;
    }
    if (id->size_known == 0u || count_sectors == 0u) {
        return STFS_PHYS_DENY_PARTITIONS;
    }
    disk_sectors = id->size_bytes / 512u;
    if (count_sectors > (UINT64_MAX - start_lba)) {
        return STFS_PHYS_DENY_PARTITIONS;
    }
    end_lba = start_lba + count_sectors;
    if (end_lba > disk_sectors) {
        return STFS_PHYS_DENY_PARTITIONS;
    }
    if (start_lba < 34u) {
        return STFS_PHYS_DENY_PARTITIONS;               /* 保护 MBR + GPT 头/表 */
    }
    if (disk_sectors >= 33u && end_lba > (disk_sectors - 33u)) {
        return STFS_PHYS_DENY_PARTITIONS;               /* 保护 GPT 备份 */
    }
    if (id->part_ranges_known == 0u) {
        return STFS_PHYS_DENY_PARTITIONS;               /* 来源①不可用/超上限 ⇒ 不猜 */
    }
    for (i = 0u; i < id->part_ranges_count; i++) {
        uint64_t ps = id->part_ranges[i].start_lba;
        uint64_t pe = ps + id->part_ranges[i].sectors;  /* 半开 */
        if (start_lba < pe && end_lba > ps) {
            free_range = 0u;                            /* 与某分区相交 ⇒ 不在空闲段 */
            if (start_lba >= ps && end_lba <= pe) {
                inside++;                               /* 被该分区**完整包含** */
            }
        }
    }
    if (inside == 1u) {
        return STFS_PHYS_ALLOW_RANGE;   /* 完整落在同一个已存在分区内（MBR/GPT 同判据） */
    }
    if (inside == 0u && free_range == 1u) {
        return STFS_PHYS_ALLOW_RANGE;   /* 完整落在未分配段内（维护者要留的 512 GB 正是这种） */
    }
    return STFS_PHYS_DENY_PARTITIONS;   /* 跨分区 / 部分重叠 / 自相矛盾 ⇒ 拒 */
}

const char *stfs_phys_verdict_name(stfs_phys_verdict_t v)
{
    switch (v) {
    case STFS_PHYS_ALLOW:              return "ALLOW";
    case STFS_PHYS_DENY_DISK_NO:       return "DENY_DISK_NO";
    case STFS_PHYS_DENY_BLACKLIST:     return "DENY_BLACKLIST";
    case STFS_PHYS_DENY_BOOT:          return "DENY_BOOT";
    case STFS_PHYS_DENY_SYSTEM:        return "DENY_SYSTEM";
    case STFS_PHYS_DENY_NUMBER:        return "DENY_NUMBER";
    case STFS_PHYS_DENY_SERIAL:        return "DENY_SERIAL";
    case STFS_PHYS_DENY_SIZE:          return "DENY_SIZE";
    case STFS_PHYS_DENY_PARTITIONS:    return "DENY_PARTITIONS";
    case STFS_PHYS_ALLOW_STFS_PART:    return "ALLOW_STFS_PART";
    case STFS_PHYS_ALLOW_RANGE:        return "ALLOW_RANGE";
    case STFS_PHYS_DENY_EXACT:         return "DENY_EXACT";
    case STFS_PHYS_DENY_SHAPE:         return "DENY_SHAPE";
    case STFS_PHYS_DENY_CONFIRM:       return "DENY_CONFIRM";
    default:                           return "DENY_UNKNOWN";
    }
}

int stfs_phys_verdict_is_allow(stfs_phys_verdict_t v)
{
    return (v == STFS_PHYS_ALLOW || v == STFS_PHYS_ALLOW_STFS_PART ||
            v == STFS_PHYS_ALLOW_RANGE) ? 1 : 0;
}

const char *stfs_phys_verdict_why(stfs_phys_verdict_t v)
{
    switch (v) {
    case STFS_PHYS_ALLOW:
        return "全部判据通过（显式盘号 + 序列号硬闸 + 非 boot/system + 未分区）";
    case STFS_PHYS_DENY_DISK_NO:
        return "盘号未显式声明或越界（--disk N 必须显式给出，0..64；**没有自动挑盘**）";
    case STFS_PHYS_DENY_BLACKLIST:
        return "命中毒盘黑名单（SAMSUNG / TOSHIBA / faspeed）";
    case STFS_PHYS_DENY_BOOT:
        return "IsBoot==true 或读不到：该盘承着宿主 OS 卷（%SystemDrive%）";
    case STFS_PHYS_DENY_SYSTEM:
        return "IsSystem==true 或读不到：该盘承着宿主系统分区（ESP / 活动分区）";
    case STFS_PHYS_DENY_NUMBER:
        return "设备自述盘号 != 请求盘号，或读不到";
    case STFS_PHYS_DENY_SERIAL:
        return "序列号与 --expect-serial 不一致，或未给 / 读不到（硬闸，fail closed）";
    case STFS_PHYS_DENY_SIZE:
        return "容量读不到 / 为 0 / 小于合理性下限 64 MiB";
    case STFS_PHYS_DENY_PARTITIONS:
        return "分区数 != 0，或无法确认（两来源取更严者）；"
               "opt-in 放宽未开，或开了但盘上并非\"全部都是合法 StFS 分区\"";
    case STFS_PHYS_ALLOW_STFS_PART:
        return "全部判据通过；判据⑥**已 opt-in 放宽**：盘上只有合法 StFS MBR 分区"
               "（--allow-stfs-partition；混合盘 / 非 StFS 类型仍会被拒）";
    case STFS_PHYS_ALLOW_RANGE:
        /* ★ R7「API 不指空」（P4）：新增结论**必须**有人可读定义，否则等于接口指向空。 */
        return "全部判据通过；判据⑥换成**范围式**放宽：请求范围完整落在**同一已存在分区内**"
               "或**未分配段内**，且**绝不触碰** LBA[0,34) 与末 33 个 LBA（MBR 表 + GPT 头/表 + 备份）"
               "（--range-only；默认关闭；本模式**不打魔数探针**，不写 LBA0）";
    case STFS_PHYS_DENY_EXACT:
        return "序列号/型号与期望**不是逐字节相等**（trim 尾部空白后区分大小写比较），"
               "或应当比对却没有可比的值（期望为空 / 设备读不到）—— B5 三件套 ①";
    case STFS_PHYS_DENY_SHAPE:
        return "容量/逻辑扇区尺寸与场景期望不符，或读不到（B5 三件套 ②；fail closed）";
    case STFS_PHYS_DENY_CONFIRM:
        return "破坏性双确认缺失：需要环境变量 STFS_DESTRUCTIVE_OK=1 **且** 命令行"
               "--i-know-this-erases-the-disk（B5 三件套 ③；两半缺一即拒）";
    default:
        return "未知结论";
    }
}

void stfs_phys_identity_dump(const char *tag, const stfs_phys_identity_t *id)
{
    const char *t = (tag != NULL) ? tag : "phys";
    double div = 1024.0 * 1024.0 * 1024.0;

    if (id == NULL) {
        printf("%s: identity = NULL（未取到任何实际值）\n", t);
        return;
    }
    printf("%s: **实际值** number=%u (known=%u) model=\"%s\" (known=%u) serial=\"%s\" "
           "(known=%u) size_bytes=%llu (known=%u, %.2f GiB) partitions=%u (known=%u) "
           "[source ioctl=%ld, source bytes=%ld] stfs_parts=%u (known=%u) "
           "IsBoot=%u (known=%u) IsSystem=%u (known=%u) sector_bytes=%u (known=%u)\n",
           t, (unsigned)id->number, (unsigned)id->number_known, id->model,
           (unsigned)id->model_known, id->serial, (unsigned)id->serial_known,
           (unsigned long long)id->size_bytes, (unsigned)id->size_known,
           (double)id->size_bytes / div, (unsigned)id->partitions,
           (unsigned)id->partitions_known, (long)id->partitions_ioctl,
           (long)id->partitions_bytes, (unsigned)id->stfs_parts,
           (unsigned)id->stfs_parts_known, (unsigned)id->is_boot,
           (unsigned)id->is_boot_known, (unsigned)id->is_system,
           (unsigned)id->is_system_known, (unsigned)id->sector_bytes,
           (unsigned)id->sector_known);
}

void stfs_phys_expect_dump(const char *tag, uint32_t requested, const char *expect_serial)
{
    const char *t = (tag != NULL) ? tag : "expect";
    const char *sn = (expect_serial != NULL) ? expect_serial : "(未给 ⇒ 硬闸必拒)";

    printf("%s: **期望** disk=%u (显式声明，0..%u) expect_serial=\"%s\" "
           "require IsBoot=false IsSystem=false "
           "partitions=0（或 --allow-stfs-partition 且**全部** present 项都是 StFS 类型） "
           "size>=%llu B\n",
           t, (unsigned)requested, (unsigned)STFS_PHYS_MAX_DISK, sn,
           (unsigned long long)STFS_PHYS_MIN_BYTES);
}

/* ==========================================================================
 * §3b B5 真机三件套（**纯函数**；唯一实现点）
 * ========================================================================== */

int stfs_phys_env_destructive_ok(void)
{
    const char *v = getenv(STFS_PHYS_DESTRUCTIVE_ENV);

    /* 只认精确的 "1"：0/yes/true/1.0 都不算 —— 破坏性确认不许有歧义。 */
    return (v != NULL && v[0] == '1' && v[1] == '\0') ? 1 : 0;
}

int stfs_phys_confirm_ok(uint32_t env_ok, uint32_t flag_ok)
{
    return (env_ok != 0u && flag_ok != 0u) ? 1 : 0;
}

uint32_t stfs_phys_text_exact_eq(const char *actual, const char *expect)
{
    char a[STFS_PHYS_NAME_CAP];
    char e[STFS_PHYS_NAME_CAP];
    size_t n;

    if (actual == NULL || expect == NULL) {
        return 0u;
    }
    n = strlen(actual);
    if (n >= sizeof(a)) {
        return 0u;                       /* 超长 ⇒ 不猜，按不等处理 */
    }
    memcpy(a, actual, n + 1u);
    n = strlen(expect);
    if (n >= sizeof(e)) {
        return 0u;
    }
    memcpy(e, expect, n + 1u);
    /* 只 trim **两端空白**（驱动器回的是定长填充串）；之后逐字节、区分大小写。 */
    phys_trim(a);
    phys_trim(e);
    if (a[0] == '\0' || e[0] == '\0') {
        return 0u;                       /* 空期望 / 空实测 ⇒ 不相等（fail closed） */
    }
    return (strcmp(a, e) == 0) ? 1u : 0u;
}

uint64_t stfs_phys_part_table_max(const stfs_phys_identity_t *id, int *known)
{
    uint64_t max_end = 0ull;
    uint32_t i;

    if (known != NULL) { *known = 0; }
    if (id == NULL || id->part_ranges_known == 0u) { return 0ull; }
    for (i = 0u; i < id->part_ranges_count; i++) {
        const stfs_phys_range_t *r = &id->part_ranges[i];
        uint64_t end;
        if (r->present == 0u || r->sectors == 0ull) { continue; }
        end = (r->start_lba + r->sectors) * 512ull;   /* 上界：offset+size（字节） */
        if (end > max_end) { max_end = end; }
    }
    if (known != NULL) { *known = 1; }
    return max_end;
}

void stfs_phys_size_evidence_dump(const char *tag, const stfs_phys_identity_t *id)
{
    int known = 0;
    uint64_t pm = 0ull;
    uint64_t sz = 0ull;
    int consistent = 0;

    if (tag == NULL || id == NULL) { return; }
    pm = stfs_phys_part_table_max(id, &known);
    sz = (id->size_known != 0u) ? id->size_bytes : 0ull;
    consistent = (id->size_known != 0u && known != 0 && pm <= sz) ? 1 : 0;
    printf("%s: disk_size_ioctl=%llu part_table_max=%llu part_ranges_known=%d size_consistent=%d\n",
           tag, (unsigned long long)sz, (unsigned long long)pm, known, consistent);
}

stfs_phys_verdict_t stfs_phys_b5_checks(const stfs_phys_identity_t *id, const char *expect_serial,
                                        const char *expect_model, uint64_t expect_bytes,
                                        uint32_t expect_sector,
                                        uint32_t env_ok, uint32_t flag_ok)
{
    if (id == NULL) {
        return STFS_PHYS_DENY_EXACT;
    }
    /* ① 逐字节身份：序列号必须可读且逐字节相等；型号给了才比（空 = 不比） */
    if (id->serial_known == 0u ||
        stfs_phys_text_exact_eq(id->serial, expect_serial) == 0u) {
        return STFS_PHYS_DENY_EXACT;
    }
    if (expect_model != NULL && expect_model[0] != '\0') {
        if (id->model_known == 0u ||
            stfs_phys_text_exact_eq(id->model, expect_model) == 0u) {
            return STFS_PHYS_DENY_EXACT;
        }
    }
    /* ② 形状：容量与逻辑扇区（读不到也拒 —— 不拿"未知"当"相符"）
     *   expect_bytes = UINT64_MAX ⇒ **自动模式**：不猜容量，改用设备自报值做内部交叉校验：
     *     ① ioctl size（id->size_bytes）
     *     ② 分区表覆盖上界（stfs_phys_part_table_max）
     *   两者矛盾（分区上界 > 磁盘 size）⇒ DENY_SHAPE（真实异常，会写越界）。
     *   显式给值 ⇒ 仍硬比对（fail closed，行为不变）。 */
    if (expect_bytes == UINT64_MAX) {
        int ranges_known = 0;
        uint64_t pt_max;
        if (id->size_known == 0u || id->size_bytes == 0ull) {
            return STFS_PHYS_DENY_SHAPE;
        }
        pt_max = stfs_phys_part_table_max(id, &ranges_known);
        if (ranges_known == 0) {
            return STFS_PHYS_DENY_SHAPE;   /* 分区范围不可判定 ⇒ 不拿未知当安全 */
        }
        if (pt_max > id->size_bytes) {
            return STFS_PHYS_DENY_SHAPE;   /* 分区越界：真实异常 */
        }
    } else if (expect_bytes != 0ull) {
        if (id->size_known == 0u || id->size_bytes != expect_bytes) {
            return STFS_PHYS_DENY_SHAPE;
        }
    }
    if (expect_sector != 0u) {
        if (id->sector_known == 0u || id->sector_bytes != expect_sector) {
            return STFS_PHYS_DENY_SHAPE;
        }
    }
    /* ③ 双确认（两半缺一即拒；本判据**不做**"给出其一就放行"的松动） */
    if (stfs_phys_confirm_ok(env_ok, flag_ok) == 0) {
        return STFS_PHYS_DENY_CONFIRM;
    }
    return STFS_PHYS_ALLOW;               /* 三件套全中（底座结论由调用方保留） */
}

stfs_phys_verdict_t stfs_phys_guard_realdisk(const stfs_phys_identity_t *id, uint32_t requested,
                                             const char *expect_serial, const char *expect_model,
                                             uint64_t expect_bytes, uint32_t expect_sector,
                                             uint32_t allow_stfs_part,
                                             uint32_t env_ok, uint32_t flag_ok)
{
    stfs_phys_verdict_t base;
    stfs_phys_verdict_t b5;

    /* ⓪ 底座判据一丝不改（盘号/黑名单/boot/system/序列号归一化/容量下限/分区数） */
    base = stfs_phys_guard(id, requested, expect_serial, allow_stfs_part);
    if (stfs_phys_verdict_is_allow(base) == 0) {
        return base;
    }
    /* ① ② ③ 三件套（与范围式底座共用同一份实现） */
    b5 = stfs_phys_b5_checks(id, expect_serial, expect_model, expect_bytes, expect_sector,
                             env_ok, flag_ok);
    if (b5 != STFS_PHYS_ALLOW) {
        return b5;
    }
    return base;                          /* 放宽结论（ALLOW_STFS_PART / ALLOW_RANGE）必须可见 */
}

void stfs_phys_expect_dump_realdisk(const char *tag, uint32_t requested,
                                    const char *expect_serial, const char *expect_model,
                                    uint64_t expect_bytes, uint32_t expect_sector,
                                    uint32_t env_ok, uint32_t flag_ok)
{
    const char *t = (tag != NULL) ? tag : "expect-b5";

    printf("%s: **B5 期望** disk=%u expect_serial=\"%s\" expect_model=\"%s\" "
           "expect_bytes=%llu (0=不检查) expect_sector=%u (0=不检查) "
           "confirm_env=%u confirm_flag=%u => 双确认=%s\n",
           t, (unsigned)requested,
           (expect_serial != NULL) ? expect_serial : "(未给 ⇒ 必拒)",
           (expect_model != NULL) ? expect_model : "(未给 ⇒ 不比型号)",
           (unsigned long long)expect_bytes, (unsigned)expect_sector,
           (unsigned)env_ok, (unsigned)flag_ok,
           stfs_phys_confirm_ok(env_ok, flag_ok) ? "OK" : "缺失 ⇒ 必拒");
}


/** 取 `|` 分隔的第 `idx` 段到 `out`（`out_cap` 含终结符）；缺段 ⇒ 空串。 */
static void phys_field(const char *text, uint32_t idx, char *out, size_t out_cap)
{
    uint32_t cur = 0u;
    size_t n = 0u;
    const char *p = text;

    if (out_cap == 0u) {
        return;
    }
    out[0] = '\0';
    while (*p != '\0' && cur <= idx) {
        if (*p == '|') {
            cur++;
            p++;
            continue;
        }
        if (cur == idx && n + 1u < out_cap) {
            out[n++] = *p;
        }
        p++;
    }
    out[n] = '\0';
}

/** 去掉**首尾**空白。
 *
 * 为什么是首尾都要去（实测）：
 * `IOCTL_STORAGE_QUERY_PROPERTY` 回的序列号是**定长填充串**，本机实测为
 * `"            <SN>"`（**前导 12 空格** + 真值），而 Model 常带尾空格
 * ⇒ 只去尾会让**正确序列号被硬闸拒掉**（`DENY_SERIAL`，见 `stfs_phys_serial_ok()`）。
 * 本函数同时用于打印与比较：两侧口径一致 ⇒ 屏幕上的值与判定用的值不会不一致。 */
static void phys_trim(char *s)
{
    size_t n;
    size_t b = 0u;

    if (s == NULL) {
        return;
    }
    n = strlen(s);
    while (b < n) {
        char c = s[b];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            b++;
        } else {
            break;
        }
    }
    while (n > b) {
        char c = s[n - 1u];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            n--;
        } else {
            break;
        }
    }
    if (b > 0u) {
        memmove(s, s + b, n - b);
    }
    s[n - b] = '\0';
}

/**
 * 解析自测身份文本里的布尔段：`0/1`、`false/true`、`no/yes`（大小写不敏感）。
 * 空 / `?` / 无法识别 ⇒ 0（= "未知"，调用方据此不置 `*_known`；**未知会被 guard 拒**）。
 */
static int phys_bool_field(const char *s, uint32_t *out)
{
    if (s == NULL || out == NULL || s[0] == '\0' || s[0] == '?') {
        return 0;
    }
    if (phys_streq_ci(s, "1") != 0 || phys_streq_ci(s, "true") != 0 ||
        phys_streq_ci(s, "yes") != 0) {
        *out = 1u;
        return 1;
    }
    if (phys_streq_ci(s, "0") != 0 || phys_streq_ci(s, "false") != 0 ||
        phys_streq_ci(s, "no") != 0) {
        *out = 0u;
        return 1;
    }
    return 0;
}

stfs_status_t stfs_phys_identity_parse(const char *text, stfs_phys_identity_t *out)
{
    char num[STFS_PHYS_NAME_CAP];
    char model[STFS_PHYS_NAME_CAP];
    char serial[STFS_PHYS_NAME_CAP];
    char size[STFS_PHYS_NAME_CAP];
    char parts[STFS_PHYS_NAME_CAP];
    char isboot[STFS_PHYS_NAME_CAP];
    char issys[STFS_PHYS_NAME_CAP];
    char nxp[STFS_PHYS_NAME_CAP];
    char ranges[STFS_PHYS_NAME_CAP];
    unsigned long long v;

    if (text == NULL || out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    memset(out, 0, sizeof(*out));
    out->partitions_ioctl = -1;
    out->partitions_bytes = -1;

    phys_field(text, 0u, num, sizeof(num));
    phys_field(text, 1u, model, sizeof(model));
    phys_field(text, 2u, serial, sizeof(serial));
    phys_field(text, 3u, size, sizeof(size));
    phys_field(text, 4u, parts, sizeof(parts));
    phys_field(text, 5u, isboot, sizeof(isboot));
    phys_field(text, 6u, issys, sizeof(issys));
    phys_field(text, 7u, nxp, sizeof(nxp));   /* 第 8 段：StFS 类型的分区项数（opt-in 放宽自测用） */
    phys_field(text, 8u, ranges, sizeof(ranges));  /* 第 9 段：**分区范围条数**（范围式护栏自测用） */
    phys_trim(model);
    phys_trim(serial);

    if (num[0] == '\0') {
        return STFS_ERR_INVALID_ARG;   /* 盘号是必填段：没有它无法核身 */
    }
    out->number = (uint32_t)strtoul(num, NULL, 10);
    out->number_known = 1u;

    if (model[0] != '\0') {
        strncpy(out->model, model, sizeof(out->model) - 1u);
        out->model_known = 1u;
    }
    if (serial[0] != '\0') {
        strncpy(out->serial, serial, sizeof(out->serial) - 1u);
        out->serial_known = 1u;
    }
    if (size[0] != '\0') {
        /* 第 4 段可写 `SIZE_BYTES[@SECTOR_BYTES]`（B5 形状判据要逻辑扇区尺寸）：
         * 纯数字 = 旧格式（sector_known 保持 0，形状判据据此 fail closed，**不猜 512**）。 */
        char *at = strchr(size, '@');
        unsigned long long sec = 0ull;

        if (at != NULL) {
            *at = '\0';
            sec = strtoull(at + 1, NULL, 10);
        }
        v = strtoull(size, NULL, 10);
        if (v != 0ull) {
            out->size_bytes = (uint64_t)v;
            out->size_known = 1u;
        }
        if (sec != 0ull) {
            out->sector_bytes = (uint32_t)sec;
            out->sector_known = 1u;
        }
    }
    if (parts[0] != '\0') {
        long pv = strtol(parts, NULL, 10);
        if (pv >= 0) {
            out->partitions = (uint32_t)pv;
            out->partitions_ioctl = (int32_t)pv;   /* 自测：注入值记为"来源①" */
            out->partitions_known = 1u;
        }
    }
    /*
     * 第 8 段（STFS_PARTS）：**来源②**认出的 StFS 类型分区项数。省略/空 ⇒ known = 0
     * （如实"来源②不可判定" ⇒ opt-in 放宽也拒，fail closed）。
     */
    if (nxp[0] != '\0') {
        long qv = strtol(nxp, NULL, 10);
        if (qv >= 0) {
            out->stfs_parts = (uint32_t)qv;
            out->stfs_parts_known = 1u;
        }
    }
    /* 第 6/7 段（IsBoot/IsSystem）：空 / `?` ⇒ 未知（**未知会被 guard 拒**，fail closed）。 */
    if (phys_bool_field(isboot, &out->is_boot) != 0) {
        out->is_boot_known = 1u;
    }
    if (phys_bool_field(issys, &out->is_system) != 0) {
        out->is_system_known = 1u;
    }
    /*
     * 第 9 段（PART_RANGES = 范围**条数** R）+ 其后 **R 段**，每段一条 `start:sectors`：
     * **来源①的分区范围**注入 —— 范围式护栏（`stfs_phys_guard_range()`）的正向判据
     * （"完整落在同一分区内 / 未分配段内"）只依据 `part_ranges_*`，而真机只有
     * `stfs_phys_identify()`（Windows IOCTL）才填得出来 ⇒ **自测通道必须能注入**，
     * 否则 `STFS_PHYS_ALLOW_RANGE` 在离线环境**结构上不可达**（范围护栏零覆盖）。
     *
     * 取值纪律（**不猜**，一律 fail closed）：
     *   · 该段省略 / 空   ⇒ `part_ranges_known = 0`（= 来源①不可用）⇒ 范围护栏拒。
     *                        **与今天的行为一字不差**（既有 8 段身份串不受影响）。
     *   · 该段显式给 `0`  ⇒ known = 1、count = 0（"来源①可用且盘上 0 个分区"）
     *                        ⇒ 可用于覆盖"范围完整落在**未分配段**内"这条正向判据。
     *   · 条数 > 上限 / 任一条缺 `:` 或 sectors == 0 ⇒ known = 0（不猜）并**大声报错**。
     * 范围值本身**不做**合法性裁剪：例如注入 `0:262144` 交由范围护栏按
     * "绝不触碰 LBA[0,34)" 自行拒（负对照要能验的是护栏自己的判据，而不是解析器的）。
     */
    if (ranges[0] != '\0') {
        long rv = strtol(ranges, NULL, 10);
        if (rv < 0 || (unsigned long)rv > (unsigned long)STFS_PHYS_MAX_PART_RANGES) {
            fprintf(stderr, "selftest: PART_RANGES 条数非法（%ld，上限 %u）"
                            " ⇒ part_ranges_known = 0（范围护栏 fail closed）\n",
                    rv, (unsigned)STFS_PHYS_MAX_PART_RANGES);
        } else {
            uint32_t j;
            int ok = 1;
            for (j = 0u; j < (uint32_t)rv; j++) {
                char one[STFS_PHYS_NAME_CAP];
                char *colon;
                unsigned long long s0, l0;
                phys_field(text, 9u + j, one, sizeof(one));
                colon = strchr(one, ':');
                if (colon == NULL) {
                    ok = 0;
                    break;
                }
                *colon = '\0';
                s0 = strtoull(one, NULL, 10);
                l0 = strtoull(colon + 1, NULL, 10);
                if (l0 == 0ull) {
                    ok = 0;
                    break;
                }
                out->part_ranges[j].start_lba = (uint64_t)s0;
                out->part_ranges[j].sectors   = (uint64_t)l0;
                out->part_ranges[j].present   = 1u;
                out->part_ranges[j].is_stfs   = 0u;
            }
            if (ok != 0) {
                out->part_ranges_count = (uint32_t)rv;
                out->part_ranges_known = 1u;
            } else {
                fprintf(stderr, "selftest: PART_RANGES 第 %u 段不是 `start:sectors`"
                                "（或 sectors == 0）⇒ part_ranges_known = 0"
                                "（范围护栏 fail closed）\n", (unsigned)j);
            }
        }
    }
    return STFS_OK;
}

/* ==========================================================================
 * §2 魔数打点（平台无关：只经包 20 的设备 vtable）
 * ========================================================================== */

stfs_status_t stfs_phys_probe_magic(stfs_sp_device_t *dev, uint32_t timeout_ms)
{
    uint8_t wbuf[STFS_PHYS_SECTOR_BYTES];
    uint8_t rbuf[STFS_PHYS_SECTOR_BYTES];
    uint32_t done = 0u;
    uint32_t timed_out = 0u;
    stfs_status_t rc;
    uint32_t i;

    if (dev == NULL || dev->write_sectors == NULL || dev->read_sectors == NULL) {
        fprintf(stderr, "probe: 设备描述符不完整 —— 中止\n");
        return STFS_ERR_INVALID_ARG;
    }
    memset(wbuf, 0, sizeof(wbuf));
    memcpy(wbuf, STFS_PHYS_PROBE_MAGIC, STFS_PHYS_PROBE_MAGIC_LEN);

    rc = dev->write_sectors(dev, 0u, 1u, wbuf, timeout_ms, &done, &timed_out);
    printf("probe: write lba=0 magic=\"%s\" rc=%d done=%u timed_out=%u\n",
           STFS_PHYS_PROBE_MAGIC, (int)rc, (unsigned)done, (unsigned)timed_out);
    if (rc != STFS_OK || done != 1u) {
        fprintf(stderr, "probe: **魔数写入失败** —— 中止（未做任何格式化）\n");
        return (rc != STFS_OK) ? rc : STFS_ERR_CORRUPT;
    }

    memset(rbuf, 0, sizeof(rbuf));
    done = 0u;
    timed_out = 0u;
    rc = dev->read_sectors(dev, 0u, 1u, rbuf, timeout_ms, &done, &timed_out);
    printf("probe: readback rc=%d done=%u timed_out=%u bytes=[", (int)rc, (unsigned)done,
           (unsigned)timed_out);
    for (i = 0u; i < STFS_PHYS_PROBE_MAGIC_LEN; i++) {
        printf("%02X", (unsigned)rbuf[i]);
    }
    printf("]\n");
    if (rc != STFS_OK || done != 1u) {
        fprintf(stderr, "probe: **魔数读回失败** —— 中止（未做任何格式化）\n");
        return (rc != STFS_OK) ? rc : STFS_ERR_CORRUPT;
    }
    if (memcmp(rbuf, wbuf, STFS_PHYS_PROBE_MAGIC_LEN) != 0) {
        fprintf(stderr, "probe: readback MISMATCH（期望 \"%s\"）—— **中止**（未做任何格式化）\n",
                STFS_PHYS_PROBE_MAGIC);
        return STFS_ERR_CORRUPT;
    }
    printf("probe: readback MATCH magic=\"%s\" —— 写路径自证通过\n", STFS_PHYS_PROBE_MAGIC);
    return STFS_OK;
}

/* ==========================================================================
 * §2b' 第二道防线（真盘护栏）：视图内读回自证 + 分区表前后 SHA-256
 *
 * 两条都是"写前/写后**机器可验**的证明"，对应《不留坑清单》§H.1（130-135 行）：
 *   ① 视图内读回自证：偏移视图建成后、任何写入之前，读视图 LBA0 与物理 LBA0
 *      逐字节比对；完全相同 ⇒ 视图可能仍指向物理 LBA0（偏移未生效）⇒ fail-closed。
 *   ② 分区表前后 SHA-256：读 LBA[0,34)（MBR 0 + GPT 1..33 共 34 扇区）算 SHA-256，
 *      由调用方在操作前后各取一次并比对；不等 ⇒ 分区表被改动 ⇒ fail-closed。
 * 两条都**只读**（不写任何字节）；② 只在"绝不碰 LBA[0,34)"的单分区/范围模式里做
 * （--whole-disk 会**有意**重写 MBR，不适用"前后必须一致"）。
 * 实现归属：`tools/`（宿主工具的真盘护栏）；**不碰任何冻结包**。
 * ========================================================================== */

/** 分区表保护区扇区数：MBR(0) + GPT(1..33) = 34。 */
#define STFS_PHYS_PARTTABLE_SECTORS 34u

/* ---- SHA-256（FIPS 180-4，自包含；只为本文件的分区表摘要服务） ---- */

typedef struct stfs_phys_sha256 {
    uint32_t h[8];
    uint64_t bitlen;     /* 已处理的**满块**比特数（不含 data[] 里未满一块的部分） */
    uint8_t  data[64];
    uint32_t datalen;    /* data[] 里已填充的字节数（0..63） */
} stfs_phys_sha256_t;

static const uint32_t stfs_phys_sha256_k[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
    0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
    0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
    0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
    0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
    0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
    0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
    0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
    0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
};

static uint32_t phys_sha256_rotr(uint32_t x, uint32_t n)
{
    return (x >> n) | (x << (32u - n));
}

static void phys_sha256_transform(stfs_phys_sha256_t *ctx, const uint8_t block[64])
{
    uint32_t m[64];
    uint32_t a, b, c, d, e, f, g, h, i, t1, t2;

    for (i = 0u; i < 16u; i++) {
        uint32_t j = i * 4u;
        m[i] = ((uint32_t)block[j] << 24u) | ((uint32_t)block[j + 1u] << 16u) |
               ((uint32_t)block[j + 2u] << 8u) | ((uint32_t)block[j + 3u]);
    }
    for (i = 16u; i < 64u; i++) {
        uint32_t s0 = phys_sha256_rotr(m[i - 15u], 7u) ^ phys_sha256_rotr(m[i - 15u], 18u) ^
                      (m[i - 15u] >> 3u);
        uint32_t s1 = phys_sha256_rotr(m[i - 2u], 17u) ^ phys_sha256_rotr(m[i - 2u], 19u) ^
                      (m[i - 2u] >> 10u);
        m[i] = m[i - 16u] + s0 + m[i - 7u] + s1;
    }
    a = ctx->h[0];
    b = ctx->h[1];
    c = ctx->h[2];
    d = ctx->h[3];
    e = ctx->h[4];
    f = ctx->h[5];
    g = ctx->h[6];
    h = ctx->h[7];
    for (i = 0u; i < 64u; i++) {
        uint32_t S1 = phys_sha256_rotr(e, 6u) ^ phys_sha256_rotr(e, 11u) ^
                      phys_sha256_rotr(e, 25u);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t S0 = phys_sha256_rotr(a, 2u) ^ phys_sha256_rotr(a, 13u) ^
                      phys_sha256_rotr(a, 22u);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        t1 = h + S1 + ch + stfs_phys_sha256_k[i] + m[i];
        t2 = S0 + maj;
        h = g;
        g = f;
        f = e;
        e = d + t1;
        d = c;
        c = b;
        b = a;
        a = t1 + t2;
    }
    ctx->h[0] += a;
    ctx->h[1] += b;
    ctx->h[2] += c;
    ctx->h[3] += d;
    ctx->h[4] += e;
    ctx->h[5] += f;
    ctx->h[6] += g;
    ctx->h[7] += h;
}

static void phys_sha256_init(stfs_phys_sha256_t *ctx)
{
    ctx->h[0] = 0x6a09e667u;
    ctx->h[1] = 0xbb67ae85u;
    ctx->h[2] = 0x3c6ef372u;
    ctx->h[3] = 0xa54ff53au;
    ctx->h[4] = 0x510e527fu;
    ctx->h[5] = 0x9b05688cu;
    ctx->h[6] = 0x1f83d9abu;
    ctx->h[7] = 0x5be0cd19u;
    ctx->bitlen = 0u;
    ctx->datalen = 0u;
}

static void phys_sha256_update(stfs_phys_sha256_t *ctx, const uint8_t *p, size_t len)
{
    size_t i;

    for (i = 0u; i < len; i++) {
        ctx->data[ctx->datalen] = p[i];
        ctx->datalen++;
        if (ctx->datalen == 64u) {
            phys_sha256_transform(ctx, ctx->data);
            ctx->bitlen += 512u;
            ctx->datalen = 0u;
        }
    }
}

static void phys_sha256_final(stfs_phys_sha256_t *ctx, uint8_t digest[32])
{
    uint64_t bits = ctx->bitlen + (uint64_t)ctx->datalen * 8u;
    uint32_t i;

    ctx->data[ctx->datalen] = 0x80u;
    ctx->datalen++;
    if (ctx->datalen > 56u) {
        while (ctx->datalen < 64u) {
            ctx->data[ctx->datalen] = 0u;
            ctx->datalen++;
        }
        phys_sha256_transform(ctx, ctx->data);
        ctx->datalen = 0u;
    }
    while (ctx->datalen < 56u) {
        ctx->data[ctx->datalen] = 0u;
        ctx->datalen++;
    }
    for (i = 0u; i < 8u; i++) {
        ctx->data[63u - i] = (uint8_t)(bits >> (8u * i));
    }
    phys_sha256_transform(ctx, ctx->data);
    for (i = 0u; i < 4u; i++) {
        digest[i]       = (uint8_t)(ctx->h[0] >> (24u - 8u * i));
        digest[i + 4u]  = (uint8_t)(ctx->h[1] >> (24u - 8u * i));
        digest[i + 8u]  = (uint8_t)(ctx->h[2] >> (24u - 8u * i));
        digest[i + 12u] = (uint8_t)(ctx->h[3] >> (24u - 8u * i));
        digest[i + 16u] = (uint8_t)(ctx->h[4] >> (24u - 8u * i));
        digest[i + 20u] = (uint8_t)(ctx->h[5] >> (24u - 8u * i));
        digest[i + 24u] = (uint8_t)(ctx->h[6] >> (24u - 8u * i));
        digest[i + 28u] = (uint8_t)(ctx->h[7] >> (24u - 8u * i));
    }
}

/**
 * 第二道防线②：读分区表保护区 LBA[0,34)（MBR 0 + GPT 1..33 共 34 扇区），
 * 计算 SHA-256 写入 `digest[32]`。任一扇区读失败 ⇒ 非 0（fail-closed，不猜）。
 * **只读**，不写任何字节。`dev` 必须是**整盘视角**设备（LBA 0 = 介质第 0 扇区）。
 */
stfs_status_t stfs_phys_parttable_sha256(stfs_sp_device_t *dev, uint32_t timeout_ms,
                                         uint8_t digest[32])
{
    stfs_phys_sha256_t ctx;
    uint8_t sec[STFS_PHYS_SECTOR_BYTES];
    uint32_t i, done, timed_out;
    stfs_status_t rc;

    if (dev == NULL || dev->read_sectors == NULL || digest == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    phys_sha256_init(&ctx);
    for (i = 0u; i < STFS_PHYS_PARTTABLE_SECTORS; i++) {
        memset(sec, 0, sizeof(sec));
        done = 0u;
        timed_out = 0u;
        rc = dev->read_sectors(dev, (uint64_t)i, 1u, sec, timeout_ms, &done, &timed_out);
        if (rc != STFS_OK || done != 1u) {
            fprintf(stderr, "parttable-sha256: 读 LBA %u 失败（rc=%d done=%u timed_out=%u）"
                            "—— fail closed（未写任何字节）\n",
                    (unsigned)i, (int)rc, (unsigned)done, (unsigned)timed_out);
            return (rc != STFS_OK) ? rc : STFS_ERR_CORRUPT;
        }
        phys_sha256_update(&ctx, sec, sizeof(sec));
    }
    phys_sha256_final(&ctx, digest);
    return STFS_OK;
}

/**
 * 第二道防线①：视图内读回自证。读 `base` 的物理 LBA0 与 `view` 的视图 LBA0
 * （= 物理 range_start）逐字节比对。完全相同 ⇒ 偏移视图可能未建成（视图仍在
 * LBA0）⇒ STFS_ERR_CORRUPT（fail-closed，一个字节都不写）。**只读**。
 */
stfs_status_t stfs_phys_view_selfcheck(stfs_sp_device_t *base, stfs_sp_device_t *view,
                                       uint32_t timeout_ms)
{
    uint8_t base0[STFS_PHYS_SECTOR_BYTES];
    uint8_t view0[STFS_PHYS_SECTOR_BYTES];
    uint32_t done, timed_out, i;
    stfs_status_t rc;

    if (base == NULL || view == NULL || base->read_sectors == NULL ||
        view->read_sectors == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    memset(base0, 0, sizeof(base0));
    done = 0u;
    timed_out = 0u;
    rc = base->read_sectors(base, 0u, 1u, base0, timeout_ms, &done, &timed_out);
    if (rc != STFS_OK || done != 1u) {
        fprintf(stderr, "selfcheck: 读物理 LBA0 失败（rc=%d done=%u）—— fail closed\n",
                (int)rc, (unsigned)done);
        return (rc != STFS_OK) ? rc : STFS_ERR_CORRUPT;
    }
    memset(view0, 0, sizeof(view0));
    done = 0u;
    timed_out = 0u;
    rc = view->read_sectors(view, 0u, 1u, view0, timeout_ms, &done, &timed_out);
    if (rc != STFS_OK || done != 1u) {
        fprintf(stderr, "selfcheck: 读视图 LBA0 失败（rc=%d done=%u）—— fail closed\n",
                (int)rc, (unsigned)done);
        return (rc != STFS_OK) ? rc : STFS_ERR_CORRUPT;
    }
    printf("selfcheck: view0=[");
    for (i = 0u; i < 16u; i++) {
        printf("%02X", (unsigned)view0[i]);
    }
    printf("] base0=[");
    for (i = 0u; i < 16u; i++) {
        printf("%02X", (unsigned)base0[i]);
    }
    printf("]\n");
    if (memcmp(base0, view0, sizeof(base0)) == 0) {
        fprintf(stderr, "selfcheck: **视图内读回自证失败** —— 视图 LBA0 与物理 LBA0 完全相同，"
                        "偏移视图可能未建成（仍在 LBA0）⇒ 一个字节都不写，立即中止\n");
        return STFS_ERR_CORRUPT;
    }
    printf("selfcheck: 视图内读回自证通过（视图 LBA0 != 物理 LBA0 ⇒ 偏移视图已建成）\n");
    return STFS_OK;
}

/* ==========================================================================
 * §2b `--no-discard` 开关的解析（**平台无关的纯函数**）
 * ========================================================================== */

int stfs_phys_discard_flag_parse(int argc, const char *const *argv, uint32_t *out_enabled)
{
    int i;
    int found = 0;

    if (out_enabled != NULL) {
        *out_enabled = 1u; /* 默认：**开**（设备报告支持时才真发） */
    }
    if (argc <= 0 || argv == NULL) {
        return 0;
    }
    for (i = 0; i < argc; i++) {
        if (argv[i] != NULL && strcmp(argv[i], "--no-discard") == 0) {
            found = 1;
        }
    }
    if (found && out_enabled != NULL) {
        *out_enabled = 0u;
    }
    return found;
}

/* ==========================================================================
 * §2c 范围 discard（**平台无关**：只经包 20 的设备面，不碰任何 OS API）
 *
 * 为什么要有"范围版"而不是只用 `stfs_phys_discard_whole()`：格式化时被覆盖的是
 * [start, start+count) 这一段（整盘模式 = 整盘，单分区模式 = 该分区）。
 * **丢到范围之外 = 破坏别的分区**，所以给格式化用的入口必须能指定范围。
 * ========================================================================== */

stfs_status_t stfs_phys_discard_range(stfs_sp_device_t *dev, uint64_t lba, uint64_t sectors,
                                      uint64_t *out_sectors)
{
    uint64_t done = 0u;

    if (out_sectors != NULL) {
        *out_sectors = 0u;
    }
    if (dev == NULL || sectors == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    while (done < sectors) {
        uint64_t left = sectors - done;
        uint32_t chunk = (left > (uint64_t)STFS_PHYS_DISCARD_CHUNK_SECTORS)
                             ? STFS_PHYS_DISCARD_CHUNK_SECTORS
                             : (uint32_t)left;
        stfs_sp_discard_result_t r;
        stfs_status_t rc;

        memset(&r, 0, sizeof(r));
        r.struct_size = (uint32_t)sizeof(r);
        rc = stfs_sp_device_discard(dev, lba + done, chunk, STFS_PHYS_DISCARD_TIMEOUT_MS, &r);
        if (rc != STFS_OK) {
            if (out_sectors != NULL) {
                *out_sectors = done + r.sectors_discarded;
            }
            return rc; /* 真错误必须可见 */
        }
        if (r.supported == 0u || r.sectors_discarded == 0u) {
            /* 设备不支持 / 本次没丢成 ⇒ **空操作**收尾，不报错中断（老 HDD 走这条）。 */
            if (out_sectors != NULL) {
                *out_sectors = done;
            }
            return STFS_OK;
        }
        done += r.sectors_discarded;
    }
    if (out_sectors != NULL) {
        *out_sectors = done;
    }
    return STFS_OK;
}

/* ==========================================================================
 * §3 平台分派：Windows
 * ========================================================================== */

#if defined(_WIN32)

#  ifndef _WIN32_WINNT
#    define _WIN32_WINNT 0x0602
#  endif
#  include <windows.h>
#  include <winioctl.h>

#  define STFS_PHYS_PATH_CAP 64u

/* MBR 分区类型字节：EFI 系统分区（0xEF）。**只用于 IsSystem 判定**，不参与写路径。 */
#  define STFS_PHYS_MBR_TYPE_EFI 0xEFu

/** Win32 错误 → stfs 状态（与包 20 用户态包装同一口径，便于跨层判读）。 */
static stfs_status_t phys_map_error(DWORD e)
{
    switch (e) {
    case ERROR_ACCESS_DENIED:
    case ERROR_SHARING_VIOLATION:
    case ERROR_LOCK_VIOLATION:
        return STFS_ERR_ACCESS_DENIED;
    case ERROR_FILE_NOT_FOUND:
    case ERROR_PATH_NOT_FOUND:
    case ERROR_BAD_PATHNAME:
    case ERROR_INVALID_NAME:
        return STFS_ERR_NOT_FOUND;
    case ERROR_INVALID_PARAMETER:
    case ERROR_INVALID_HANDLE:
        return STFS_ERR_INVALID_ARG;
    case ERROR_WRITE_PROTECT:
        return STFS_ERR_READ_ONLY;
    case ERROR_NOT_READY:
    case ERROR_DEVICE_NOT_CONNECTED:
        return STFS_ERR_NOT_READY;
    default:
        return STFS_ERR_CORRUPT;
    }
}

/** `\\.\PhysicalDrive{N}` → 宽字符路径。盘号上界 64：路径拼接**自证盘号**。 */
static int phys_wide_path(uint32_t disk_no, WCHAR *out, size_t cap)
{
    char ascii[STFS_PHYS_PATH_CAP];

    if (disk_no > 64u) {
        return 0;
    }
    if (snprintf(ascii, sizeof(ascii), "\\\\.\\PhysicalDrive%u", (unsigned)disk_no) <= 0) {
        return 0;
    }
    return MultiByteToWideChar(CP_UTF8, 0, ascii, -1, out, (int)cap) > 0 ? 1 : 0;
}

/** 把一个 NUL 结尾的 Win32 字符串段拷进定长字段并去尾空白。 */
static void phys_copy_field(char *dst, size_t cap, const char *src, DWORD avail)
{
    size_t n = 0u;

    if (dst == NULL || cap == 0u || src == NULL) {
        return;
    }
    dst[0] = '\0';
    while (n + 1u < cap && n < (size_t)avail && src[n] != '\0') {
        dst[n] = src[n];
        n++;
    }
    dst[n] = '\0';
    phys_trim(dst);
}

/**
 * 分区数来源②：**扇区 0 的字节级解析**（用 D0 公开面，不自己解 MBR 字节）。
 *
 * `out_stfs`（可空）：**其中 `type_byte == STFS_MBR_TYPE_BYTE` 的 present 分区项数** ——
 * opt-in 放宽（`--allow-stfs-partition`）唯一的判据来源。类型字节取自单一事实源
 * `stfs.h` 的 `STFS_MBR_TYPE_BYTE`（`AC-D0.16`：本文件不写字面量）。
 */
static void phys_partitions_from_bytes(HANDLE h, int32_t *out_n, int32_t *out_stfs)
{
    uint8_t sec0[STFS_PHYS_SECTOR_BYTES];
    uint8_t sec1[STFS_PHYS_SECTOR_BYTES];
    DWORD got = 0;
    d0_table_kind_t kind = D0_TABLE_NONE;
    d0_mbr_table_t t;
    uint32_t k;
    int32_t n = 0;
    int32_t nxf = 0;

    *out_n = -1;
    if (out_stfs != NULL) {
        *out_stfs = -1;
    }
    if (!ReadFile(h, sec0, sizeof(sec0), &got, NULL) || got != (DWORD)sizeof(sec0)) {
        return;   /* 扇区 0 读不到 ⇒ 来源②不可判定（交来源①） */
    }
    memset(sec1, 0, sizeof(sec1));
    if (!ReadFile(h, sec1, sizeof(sec1), &got, NULL) || got != (DWORD)sizeof(sec1)) {
        memset(sec1, 0, sizeof(sec1));
    }
    if (d0_mbr_signature_ok(sec0, sizeof(sec0)) == 0) {
        *out_n = 0;   /* 无 MBR 签名 ⇒ 未分区（RAW）：**可判定为 0** */
        if (out_stfs != NULL) {
            *out_stfs = 0;
        }
        return;
    }
    if (d0_disk_classify(sec0, sizeof(sec0), sec1, sizeof(sec1), &kind) != STFS_OK) {
        return;
    }
    if (kind != D0_TABLE_MBR) {
        return;   /* GPT：扇区 0 看不完分区数 ⇒ 来源②不可判定（交来源①） */
    }
    memset(&t, 0, sizeof(t));
    if (d0_mbr_parse(sec0, sizeof(sec0), &t) != STFS_OK) {
        return;
    }
    for (k = 0u; k < D0_MBR_MAX_PRIMARY; k++) {
        if (t.parts[k].present != 0u && t.parts[k].count != 0u) {
            n++;
            if (t.parts[k].type_byte == (uint8_t)STFS_MBR_TYPE_BYTE) {
                nxf++;
            }
        }
    }
    *out_n = n;
    if (out_stfs != NULL) {
        *out_stfs = nxf;
    }
}

/* EFI 系统分区（ESP）的分区类型 GUID：{C12A7328-F81F-11D2-BA4B-00A0C93EC93B}。
 * 本地定义而不用头里的 `PARTITION_SYSTEM_GUID`，避免不同 mingw/DDK 头版本差异。 */
static const GUID phys_esp_type_guid = {
    0xC12A7328u, 0xF81Fu, 0x11D2u,
    { 0xBAu, 0x4Bu, 0x00u, 0xA0u, 0xC9u, 0x3Eu, 0xC9u, 0x3Bu }
};

/** GUID 逐字节相等（`sizeof(GUID) == 16`，无填充）。 */
static int phys_guid_eq(const GUID *a, const GUID *b)
{
    return (memcmp(a, b, sizeof(GUID)) == 0) ? 1 : 0;
}

/**
 * 取**某个卷**（如 `\\.\C:`）所在的盘号（`IOCTL_STORAGE_GET_DEVICE_NUMBER`）。
 * 失败（卷不存在 / 权限不足）⇒ 0（调用方据此不置 `is_boot_known` ⇒ 判据拒）。
 * **只读**：CreateFileW 不带写权限，也不写任何字节。
 */
static int phys_disk_number_of_volume(const WCHAR *volpath, uint32_t *out_no)
{
    HANDLE h;
    DWORD br = 0;
    STORAGE_DEVICE_NUMBER sdn;

    if (volpath == NULL || out_no == NULL) {
        return 0;
    }
    h = CreateFileW(volpath, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                    OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        return 0;
    }
    memset(&sdn, 0, sizeof(sdn));
    if (DeviceIoControl(h, IOCTL_STORAGE_GET_DEVICE_NUMBER, NULL, 0, &sdn,
                        (DWORD)sizeof(sdn), &br, NULL)) {
        *out_no = (uint32_t)sdn.DeviceNumber;
        (void)CloseHandle(h);
        return 1;
    }
    (void)CloseHandle(h);
    return 0;
}

/** 在**已打开**的句柄上取实际身份（只读语义：只做 IOCTL 与读扇区）。 */
static void phys_fill_identity(HANDLE h, stfs_phys_identity_t *id)
{
    DWORD br = 0;
    /* 静态 8 字节对齐缓冲：单线程宿主工具，64 KiB 足够（盘级布局 ≤ 64 KiB）。 */
    static ULONGLONG qbuf[8192u];      /* 64 KiB，8 字节对齐 */

    /* —— 盘号（IOCTL_STORAGE_GET_DEVICE_NUMBER：设备**自述**，不取自请求参数） —— */
    {
        STORAGE_DEVICE_NUMBER sdn;
        memset(&sdn, 0, sizeof(sdn));
        if (DeviceIoControl(h, IOCTL_STORAGE_GET_DEVICE_NUMBER, NULL, 0, &sdn,
                            (DWORD)sizeof(sdn), &br, NULL)) {
            id->number = (uint32_t)sdn.DeviceNumber;
            id->number_known = 1u;
        }
    }
    /* —— 型号 / 序列号（IOCTL_STORAGE_QUERY_PROPERTY） —— */
    {
        STORAGE_PROPERTY_QUERY q;
        BYTE *buf = (BYTE *)qbuf;
        memset(&q, 0, sizeof(q));
        q.PropertyId = StorageDeviceProperty;
        q.QueryType = PropertyStandardQuery;
        if (DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY, &q, (DWORD)sizeof(q), buf,
                            (DWORD)sizeof(qbuf), &br, NULL) &&
            br >= sizeof(STORAGE_DEVICE_DESCRIPTOR)) {
            STORAGE_DEVICE_DESCRIPTOR *d = (STORAGE_DEVICE_DESCRIPTOR *)buf;
            if (d->ProductIdOffset != 0u && (DWORD)d->ProductIdOffset < br) {
                phys_copy_field(id->model, sizeof(id->model),
                                (const char *)(buf + d->ProductIdOffset),
                                br - (DWORD)d->ProductIdOffset);
                id->model_known = (id->model[0] != '\0') ? 1u : 0u;
            }
            if (d->SerialNumberOffset != 0u && (DWORD)d->SerialNumberOffset < br) {
                phys_copy_field(id->serial, sizeof(id->serial),
                                (const char *)(buf + d->SerialNumberOffset),
                                br - (DWORD)d->SerialNumberOffset);
                id->serial_known = (id->serial[0] != '\0') ? 1u : 0u;
            }
        }
    }
    /* —— 容量（IOCTL_DISK_GET_LENGTH_INFO） —— */
    {
        GET_LENGTH_INFORMATION li;
        memset(&li, 0, sizeof(li));
        if (DeviceIoControl(h, IOCTL_DISK_GET_LENGTH_INFO, NULL, 0, &li, (DWORD)sizeof(li),
                            &br, NULL) &&
            li.Length.QuadPart > 0) {
            id->size_bytes = (uint64_t)li.Length.QuadPart;
            id->size_known = 1u;
        }
    }
    /* —— 逻辑扇区尺寸（IOCTL_DISK_GET_DRIVE_GEOMETRY_EX 的 BytesPerSector）——
     * B5 三件套② 的形状判据要用它；读不到 ⇒ sector_known = 0 ⇒ 形状判据 fail closed。 */
    {
        static DISK_GEOMETRY_EX geo;     /* 单线程宿主工具；结构本身不大 */
        memset(&geo, 0, sizeof(geo));
        if (DeviceIoControl(h, IOCTL_DISK_GET_DRIVE_GEOMETRY_EX, NULL, 0, &geo,
                            (DWORD)sizeof(geo), &br, NULL) &&
            geo.Geometry.BytesPerSector != 0u) {
            id->sector_bytes = (uint32_t)geo.Geometry.BytesPerSector;
            id->sector_known = 1u;
        }
    }
    /* —— 分区数来源①：IOCTL_DISK_GET_DRIVE_LAYOUT_EX（只数**非空**条目）
     *     并**顺带**派生 IsSystem：盘上若有 ESP（GPT）或活动分区（MBR）⇒ 宿主系统分区
     *     在这块盘上 ⇒ 一律拒。这个来源与"卷 → 盘"枚举相比不需要额外句柄，且**逐盘直接**。 —— */
    {
        BYTE *buf = (BYTE *)qbuf;
        if (DeviceIoControl(h, IOCTL_DISK_GET_DRIVE_LAYOUT_EX, NULL, 0, buf,
                            (DWORD)sizeof(qbuf), &br, NULL)) {
            DRIVE_LAYOUT_INFORMATION_EX *dl = (DRIVE_LAYOUT_INFORMATION_EX *)buf;
            DWORD i;
            int32_t n = 0;
            uint32_t sys = 0u;
            for (i = 0u; i < dl->PartitionCount; i++) {
                PARTITION_INFORMATION_EX *pe = &dl->PartitionEntry[i];
                if (pe->PartitionLength.QuadPart != 0) {
                    n++;
                }
                if (dl->PartitionStyle == PARTITION_STYLE_GPT) {
                    if (phys_guid_eq(&pe->Gpt.PartitionType, &phys_esp_type_guid) != 0) {
                        sys = 1u;   /* EFI 系统分区（ESP） */
                    }
                } else if (dl->PartitionStyle == PARTITION_STYLE_MBR) {
                    if (pe->Mbr.BootIndicator != 0) {
                        sys = 1u;   /* 活动分区（MBR） */
                    }
                    if (pe->Mbr.PartitionType == (BYTE)STFS_PHYS_MBR_TYPE_EFI) {
                        sys = 1u;   /* MBR 里的 EFI 系统分区 */
                    }
                }
            }
            /* —— 顺带把分区**范围**收进身份（MBR/GPT 同源；范围式护栏只依据这里）—— */
            {
                uint32_t k = 0u;
                int over = 0;
                for (i = 0u; i < dl->PartitionCount; i++) {
                    PARTITION_INFORMATION_EX *pe2 = &dl->PartitionEntry[i];
                    if (pe2->PartitionLength.QuadPart == 0) {
                        continue;
                    }
                    if (k >= (uint32_t)STFS_PHYS_MAX_PART_RANGES) { over = 1; break; }
                    id->part_ranges[k].start_lba = (uint64_t)pe2->StartingOffset.QuadPart / 512u;
                    id->part_ranges[k].sectors   = (uint64_t)pe2->PartitionLength.QuadPart / 512u;
                    id->part_ranges[k].present   = 1u;
                    id->part_ranges[k].is_stfs   = 0u;
                    if (dl->PartitionStyle == PARTITION_STYLE_MBR &&
                        pe2->Mbr.PartitionType == (BYTE)STFS_MBR_TYPE_BYTE) {
                        id->part_ranges[k].is_stfs = 1u;
                    }
                    k++;
                }
                id->part_ranges_count = k;
                id->part_ranges_known = over ? 0u : 1u;
            }
            id->partitions_ioctl = n;
            id->is_system = sys;
            id->is_system_known = 1u;
        } else if (GetLastError() == ERROR_INSUFFICIENT_BUFFER) {
            /* 缓冲不够 ⇒ **不猜**：明确记为"未知"，判据会拒。 */
            printf("phys: IOCTL_DISK_GET_DRIVE_LAYOUT_EX 报 ERROR_INSUFFICIENT_BUFFER"
                   "（需要 %lu 字节 > 64 KiB）⇒ 分区数来源①与 IsSystem 均未知\n",
                   (unsigned long)br);
        }
    }
    /* —— IsBoot：宿主 OS 卷（%SystemDrive%，通常是 C:）所在盘 —— */
    {
        WCHAR sysdrive[8];
        DWORD n = GetEnvironmentVariableW(L"SystemDrive", sysdrive,
                                          (DWORD)(sizeof(sysdrive) / sizeof(sysdrive[0])));
        if (n > 0u && n + 5u < 16u) {
            WCHAR volpath[16];
            uint32_t host_no = 0u;
            DWORD k;
            volpath[0] = L'\\';
            volpath[1] = L'\\';
            volpath[2] = L'.';
            volpath[3] = L'\\';
            for (k = 0u; k < n; k++) {
                volpath[4u + k] = sysdrive[k];
            }
            volpath[4u + n] = L'\0';
            if (id->number_known != 0u &&
                phys_disk_number_of_volume(volpath, &host_no) != 0) {
                id->is_boot = (host_no == id->number) ? 1u : 0u;
                id->is_boot_known = 1u;
            }
        }
    }
    /* —— 分区数来源②：扇区 0 字节级解析（同时数出 StFS 类型的分区项，供 opt-in 放宽） —— */
    {
        int32_t nbytes = -1;
        int32_t nstfs = -1;

        phys_partitions_from_bytes(h, &nbytes, &nstfs);
        id->partitions_bytes = nbytes;
        if (nstfs >= 0) {
            id->stfs_parts = (uint32_t)nstfs;
            id->stfs_parts_known = 1u;
        }
    }
    /* —— 两个来源取**更严者**（任一说"有分区"就拒；都不可判定 ⇒ 未知） —— */
    if (id->partitions_ioctl >= 0 && id->partitions_bytes >= 0) {
        id->partitions = (id->partitions_ioctl > id->partitions_bytes)
                             ? (uint32_t)id->partitions_ioctl
                             : (uint32_t)id->partitions_bytes;
        id->partitions_known = 1u;
    } else if (id->partitions_ioctl >= 0) {
        id->partitions = (uint32_t)id->partitions_ioctl;
        id->partitions_known = 1u;
    } else if (id->partitions_bytes >= 0) {
        id->partitions = (uint32_t)id->partitions_bytes;
        id->partitions_known = 1u;
    } else {
        id->partitions_known = 0u;
    }
}

stfs_status_t stfs_phys_identify(uint32_t disk_no, stfs_phys_identity_t *id_out)
{
    WCHAR wpath[STFS_PHYS_PATH_CAP];
    HANDLE h;
    DWORD err;

    if (id_out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    memset(id_out, 0, sizeof(*id_out));
    id_out->partitions_ioctl = -1;
    id_out->partitions_bytes = -1;
    if (stfs_phys_disk_allowed(disk_no) != STFS_PHYS_ALLOW) {
        fprintf(stderr, "phys: 盘号 %u 未显式声明或越界（合法 0..%u）"
                        "—— **不打开任何设备**\n",
                (unsigned)disk_no, (unsigned)STFS_PHYS_MAX_DISK);
        return STFS_ERR_INVALID_ARG;
    }
    if (!phys_wide_path(disk_no, wpath, STFS_PHYS_PATH_CAP)) {
        return STFS_ERR_INVALID_ARG;
    }
    /* 只读句柄：核身阶段**不存在可写句柄**。 */
    h = CreateFileW(wpath, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                    OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        err = GetLastError();
        fprintf(stderr, "phys: 只读打开 \\\\.\\PhysicalDrive%u 失败：Win32=%lu%s\n",
                (unsigned)disk_no, (unsigned long)err,
                (err == ERROR_ACCESS_DENIED)
                    ? "（未提权 / 被占用：真盘访问需**管理员**；本步**未写任何字节**）"
                    : "");
        return phys_map_error(err);
    }
    phys_fill_identity(h, id_out);
    (void)CloseHandle(h);
    return STFS_OK;
}

stfs_status_t stfs_phys_open(uint32_t disk_no, stfs_sp_user_ctx_t *uctx_out,
                             stfs_sp_device_t *dev_out, stfs_handle_t *handle_out)
{
    char path[STFS_PHYS_PATH_CAP];
    stfs_sp_user_ctx_t *uc;
    stfs_status_t rc;

    if (uctx_out == NULL || dev_out == NULL || handle_out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    /* 纵深防御：即便调用方漏了盘号显式性检查，这里再拒一次。 */
    if (stfs_phys_disk_allowed(disk_no) != STFS_PHYS_ALLOW) {
        fprintf(stderr, "phys: 盘号 %u 未显式声明或越界 —— 拒绝打开\n", (unsigned)disk_no);
        return STFS_ERR_INVALID_ARG;
    }
    if (snprintf(path, sizeof(path), "\\\\.\\PhysicalDrive%u", (unsigned)disk_no) <= 0) {
        return STFS_ERR_INVALID_ARG;
    }
    /* 扇区读写/容量**复用包 20 的用户态包装**（不另造设备实现）。 */
    rc = stfs_sp_user_open(path, uctx_out, dev_out, handle_out);
    if (rc != STFS_OK) {
        fprintf(stderr, "phys: 读写打开 %s 失败（rc=%d）—— 真盘访问需提权\n", path, (int)rc);
        return rc;
    }
    uc = (stfs_sp_user_ctx_t *)dev_out->cookie;
    if (uc != NULL && uc->read_only != 0u) {
        /* 包 20 在 ACCESS_DENIED 时会降级成只读；**写路径必须可写** ⇒ 明确拒绝，不静默继续。 */
        fprintf(stderr, "phys: %s 降级为只读（未提权？）—— 写路径要求读写，**拒绝继续**\n",
                path);
        (void)stfs_sp_user_close(*handle_out);
        *handle_out = 0u;
        return STFS_ERR_READ_ONLY;
    }
    printf("phys: 读写句柄已打开 %s capacity_sectors=%llu\n", path,
           (unsigned long long)uctx_out->capacity_sectors);
    return STFS_OK;
}

stfs_status_t stfs_phys_close(stfs_handle_t handle)
{
    return stfs_sp_user_close(handle);
}

/* ==========================================================================
 * §3b 可选能力：discard / TRIM（S2）—— Windows 实现，不支持即降级
 * ========================================================================== */

/** `\\.\PhysicalDriveN` 的句柄是否支持 discard：只查 `TrimEnabled`，**不丢任何数据**。 */
stfs_status_t stfs_phys_trim_probe(void *os_handle, uint32_t *out_trim_enabled)
{
    DEVICE_TRIM_DESCRIPTOR desc;
    STORAGE_PROPERTY_QUERY q;
    DWORD got = 0;
    BOOL ok;

    if (os_handle == NULL || os_handle == INVALID_HANDLE_VALUE || out_trim_enabled == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    *out_trim_enabled = 0;

    memset(&desc, 0, sizeof(desc));
    memset(&q, 0, sizeof(q));
    q.PropertyId = StorageDeviceTrimProperty;
    q.QueryType = PropertyStandardQuery;

    ok = DeviceIoControl((HANDLE)os_handle,
                         IOCTL_STORAGE_QUERY_PROPERTY,
                         &q, (DWORD)sizeof(q),
                         &desc, (DWORD)sizeof(desc),
                         &got, NULL);
    if (!ok) {
        /*
         * 查询本身不支持（老 HDD 的常见答复）⇒ **如实"不支持"**，
         * 不报错、不中断：上层会走空操作。
         */
        DWORD e = GetLastError();
        if (e == ERROR_INVALID_FUNCTION || e == ERROR_NOT_SUPPORTED ||
            e == ERROR_INVALID_PARAMETER) {
            return STFS_OK;
        }
        return phys_map_error(e);
    }
    if (got < sizeof(desc)) {
        return STFS_OK; /* 驱动答复不完整 ⇒ 当作"不支持"，不猜 */
    }
    *out_trim_enabled = (desc.TrimEnabled != 0u) ? 1u : 0u;
    return STFS_OK;
}

/**
 * 下发一次 trim。
 *
 * 主路径 `IOCTL_STORAGE_MANAGE_DATA_SET_ATTRIBUTES` + `DeviceDsmAction_Trim`
 * （物理盘支持的那一条）；若驱动回 `ERROR_INVALID_FUNCTION`，再退一步试
 * `FSCTL_FILE_LEVEL_TRIM`（卷/文件句柄才支持它，物理盘通常不行）——
 * 两者都不行 ⇒ 如实 `STFS_ERR_NOT_SUPPORTED`，由调用方降级为空操作。
 */
stfs_status_t stfs_phys_discard(void *os_handle, uint64_t offset_bytes,
                                uint64_t length_bytes)
{
    struct stfs_phys_dsm {
        DEVICE_MANAGE_DATA_SET_ATTRIBUTES attrs;
        DEVICE_DATA_SET_RANGE range;
    } dsm;
    DWORD got = 0;
    BOOL ok;

    if (os_handle == NULL || os_handle == INVALID_HANDLE_VALUE ||
        offset_bytes == 0u || length_bytes == 0u ||
        (offset_bytes % STFS_PHYS_SECTOR_BYTES) != 0u ||
        (length_bytes % STFS_PHYS_SECTOR_BYTES) != 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    if (offset_bytes > UINT64_MAX - length_bytes) {
        return STFS_ERR_INVALID_ARG;
    }

    memset(&dsm, 0, sizeof(dsm));
    dsm.attrs.Size = (DWORD)sizeof(dsm);
    dsm.attrs.Action = DeviceDsmAction_Trim;
    dsm.attrs.Flags = 0u;
    dsm.attrs.ParameterBlockOffset = (DWORD)sizeof(DEVICE_MANAGE_DATA_SET_ATTRIBUTES);
    dsm.attrs.ParameterBlockLength = (DWORD)sizeof(DEVICE_DATA_SET_RANGE);
    dsm.range.StartingOffset = offset_bytes;
    dsm.range.LengthInBytes = length_bytes;

    ok = DeviceIoControl((HANDLE)os_handle,
                         IOCTL_STORAGE_MANAGE_DATA_SET_ATTRIBUTES,
                         &dsm, (DWORD)sizeof(dsm),
                         NULL, 0u, &got, NULL);
    if (ok) {
        return STFS_OK;
    }
    {
        DWORD e = GetLastError();

        if (e != ERROR_INVALID_FUNCTION) {
            if (e == ERROR_NOT_SUPPORTED || e == ERROR_INVALID_PARAMETER) {
                return STFS_ERR_NOT_SUPPORTED;
            }
            return phys_map_error(e);
        }
    }

#ifdef FSCTL_FILE_LEVEL_TRIM
    /*
     * 退路评估（**有意不接**，理由写在这里免得后人重复踩）：
     *   · `FSCTL_FILE_LEVEL_TRIM` 只对**卷/文件句柄**有效；本文件拿到的是
     *     `\\.\PhysicalDriveN` 的物理盘句柄，这条路本来就会被拒；
     *   · 且本仓工具链（`zig cc` → mingw 头）**定义了控制码却没有
     *     `FILE_LEVEL_TRIM` / `FILE_LEVEL_TRIM_RANGE` 结构体** ⇒ 接了就是一段
     *     编不过的代码。要接就得自备一份结构体声明（`Key`/`NumRanges`/
     *     `Ranges[1]`，字段宽窄须与 SDK 严格一致），那是新的漂移点。
     * 故此处如实返回"不支持"，由调用方降级为空操作（老 HDD 走的也是这一条）。
     */
    return STFS_ERR_NOT_SUPPORTED;
#else
    return STFS_ERR_NOT_SUPPORTED;
#endif
}

stfs_status_t stfs_phys_discard_cb(stfs_sp_device_t *dev, uint64_t lba, uint32_t count,
                                   uint32_t timeout_ms)
{
    stfs_sp_user_ctx_t *uc;

    (void)timeout_ms; /* discard 走同步 IOCTL，无独立的超时旋钮 */
    if (dev == NULL || dev->cookie == NULL || count == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    /*
     * 只有 `stfs_phys_open()` / `stfs_sp_user_open()` 造出来的设备，
     * cookie 才是 `stfs_sp_user_ctx_t*`（本回调的安装前提，见头文件）。
     */
    uc = (stfs_sp_user_ctx_t *)dev->cookie;
    return stfs_phys_discard(uc->os_handle,
                             lba * (uint64_t)STFS_PHYS_SECTOR_BYTES,
                             (uint64_t)count * (uint64_t)STFS_PHYS_SECTOR_BYTES);
}

stfs_status_t stfs_phys_enable_discard(stfs_sp_device_t *dev, uint32_t *out_enabled)
{
    stfs_sp_user_ctx_t *uc;
    uint32_t enabled = 0u;
    stfs_status_t rc;

    if (dev == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (out_enabled != NULL) {
        *out_enabled = 0u;
    }
    /* 先**无条件**清成"无能力"：探测不通过时不必再清一次，行为也就与
       "未接本能力"逐字相同。 */
    dev->caps = dev->caps & ~STFS_SP_DEV_CAP_DISCARD;
    dev->discard_sectors = NULL;

    if (dev->cookie == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    uc = (stfs_sp_user_ctx_t *)dev->cookie;
    rc = stfs_phys_trim_probe(uc->os_handle, &enabled);
    if (rc != STFS_OK) {
        return rc;
    }
    if (uc->read_only != 0u) {
        enabled = 0u; /* 只读打开的句柄不下发 discard（纵深防御） */
    }
    if (enabled == 0u) {
        printf("discard: 设备未报告 TrimEnabled ⇒ **降级为空操作**（行为同未接本能力）\n");
        return STFS_OK;
    }
    dev->caps |= STFS_SP_DEV_CAP_DISCARD;
    dev->discard_sectors = stfs_phys_discard_cb;
    if (out_enabled != NULL) {
        *out_enabled = 1u;
    }
    printf("discard: 设备报告 TrimEnabled=1 ⇒ 已接上物理盘 discard 回调\n");
    return STFS_OK;
}

stfs_status_t stfs_phys_discard_whole(stfs_sp_device_t *dev, uint32_t timeout_ms,
                                      uint64_t *out_sectors)
{
    stfs_sp_discard_result_t r;
    stfs_status_t rc;

    if (out_sectors != NULL) {
        *out_sectors = 0u;
    }
    if (dev == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    memset(&r, 0, sizeof(r));
    r.struct_size = (uint32_t)sizeof(r);
    rc = stfs_sp_device_discard_whole(dev, timeout_ms, &r);
    if (rc != STFS_OK) {
        return rc;
    }
    if (out_sectors != NULL) {
        *out_sectors = r.sectors_discarded;
    }
    if (r.supported == 0u) {
        printf("discard: 设备不支持 ⇒ 整卷 discard **空操作**（格式化照常进行）\n");
    } else {
        printf("discard: 整卷 discard 完成 %llu 扇区（%llu 段）\n",
               (unsigned long long)r.sectors_discarded, (unsigned long long)r.ranges);
    }
    return STFS_OK;
}

#else /* 非 Windows：**如实不可用**，不假装 */

stfs_status_t stfs_phys_identify(uint32_t disk_no, stfs_phys_identity_t *id_out)
{
    (void)disk_no;
    if (id_out != NULL) {
        memset(id_out, 0, sizeof(*id_out));
        id_out->partitions_ioctl = -1;
        id_out->partitions_bytes = -1;
    }
    fprintf(stderr, "phys: 物理盘按盘号访问**只在 Windows 宿主有实现**"
                    "（本平台返回 NOT_SUPPORTED；未打开任何设备）\n");
    return STFS_ERR_NOT_SUPPORTED;
}

stfs_status_t stfs_phys_open(uint32_t disk_no, stfs_sp_user_ctx_t *uctx_out,
                             stfs_sp_device_t *dev_out, stfs_handle_t *handle_out)
{
    (void)disk_no;
    (void)uctx_out;
    (void)dev_out;
    (void)handle_out;
    return STFS_ERR_NOT_SUPPORTED;
}

stfs_status_t stfs_phys_close(stfs_handle_t handle)
{
    (void)handle;
    return STFS_ERR_NOT_SUPPORTED;
}

/* §3b 的对应桩：非 Windows 一律"如实不可用"，**不假装**（上层据此空操作）。 */
stfs_status_t stfs_phys_trim_probe(void *os_handle, uint32_t *out_trim_enabled)
{
    (void)os_handle;
    if (out_trim_enabled != NULL) {
        *out_trim_enabled = 0u;
    }
    return STFS_ERR_NOT_SUPPORTED;
}

stfs_status_t stfs_phys_discard(void *os_handle, uint64_t offset_bytes,
                                uint64_t length_bytes)
{
    (void)os_handle;
    (void)offset_bytes;
    (void)length_bytes;
    return STFS_ERR_NOT_SUPPORTED;
}

stfs_status_t stfs_phys_discard_cb(stfs_sp_device_t *dev, uint64_t lba, uint32_t count,
                                   uint32_t timeout_ms)
{
    (void)dev;
    (void)lba;
    (void)count;
    (void)timeout_ms;
    return STFS_ERR_NOT_SUPPORTED;
}

stfs_status_t stfs_phys_enable_discard(stfs_sp_device_t *dev, uint32_t *out_enabled)
{
    if (out_enabled != NULL) {
        *out_enabled = 0u;
    }
    if (dev != NULL) {
        dev->caps = dev->caps & ~STFS_SP_DEV_CAP_DISCARD;
        dev->discard_sectors = NULL;
    }
    return STFS_ERR_NOT_SUPPORTED;
}

stfs_status_t stfs_phys_discard_whole(stfs_sp_device_t *dev, uint32_t timeout_ms,
                                      uint64_t *out_sectors)
{
    (void)dev;
    (void)timeout_ms;
    if (out_sectors != NULL) {
        *out_sectors = 0u;
    }
    return STFS_ERR_NOT_SUPPORTED;
}

#endif /* _WIN32 */

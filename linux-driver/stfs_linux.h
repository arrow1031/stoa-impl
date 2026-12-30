/* SPDX-License-Identifier: GPL-2.0 */
/*
 * StFS Linux 薄层 —— 共享定义
 *
 * 状态：**内核态骨架，未编译验证**（本机无内核树/gcc/clang；见 README §0）。
 * 用户态可编译的部分在 usermode/（MSVC /std:c11，真编真跑）。
 *
 * 纪律：
 *   - 铁律 1/2：驱动只做 API 转译 + 拆除配对，不做库的重复实现。
 *   - 铁律 3：库是平台无关的；本目录是唯一允许出现内核头的地方。
 *   - 转译依据：handoff-2026-11-11/blocks/drv-linux.md §1.4。
 */
#ifndef STFS_LINUX_H
#define STFS_LINUX_H

/*
 * ── 内核 API 的**声明位置表**（T20 七轮的教训：符号存在 ≠ 头对）─────────────
 * 写任何内核 API / 结构之前，先在下表里确认它在哪个头，并在调用点注释标出处。
 * 这张表本身就是判据：新增一个内核 API 却不在表里 ⇒ 说明没读头。
 *
 *   bio_alloc / bio_add_page / bio_put / submit_bio / REQ_OP_* / BLK_STS_*
 *                                              → <linux/bio.h> + <linux/blk_types.h>
 *   bdev_nr_sectors / blkdev_issue_discard / struct block_device
 *                                              → <linux/blkdev.h>
 *   wait_for_completion_timeout / struct completion → <linux/completion.h>
 *   struct delayed_work / INIT_DELAYED_WORK / schedule_delayed_work /
 *     cancel_delayed_work_sync / to_delayed_work → <linux/workqueue.h>
 *   msecs_to_jiffies                            → <linux/jiffies.h>
 *   struct fs_context / fs_context_operations / get_tree_bdev
 *                                              → <linux/fs_context.h>
 *   struct iov_iter / struct iovec / iter_is_iovec / iov_iter_count
 *                                              → <linux/uio.h>   ★ 不是 uaccess.h
 *   copy_to_user / copy_from_user / copy_to_iter / copy_from_iter
 *                                              → <linux/uaccess.h>  ← 跨 iov_iter 类型的**稳定**入口
 *
 *   ❌ **在本内核里不存在（别写）**：
 *     · `iov_iter_single_seg_data` —— 从来没有过（T20 第 4 轮我编的）；
 *     · `iov_iter_iovec`          —— **6.8 已删**（上游只留 `iter_is_iovec` 谓词与
 *       `iov_iter_single_seg_count`；T20 第 7–8 轮踩了两次）。
 *       ⇒ 取/放数据一律用 `copy_{to,from}_iter`：它天然支持 iovec/bvec/kvec/xarray/ubuf 五种。
 *   struct super_block / struct inode / struct file / struct kiocb /
 *     struct dir_context / struct iattr / generic_fillattr / setattr_prepare /
 *     setattr_copy / inode_set_{a,m,c}time_to_ts / iget_locked / unlock_new_inode /
 *     iput / new_inode / generic_delete_inode / truncate_inode_pages_final /
 *     clear_inode / struct fstrim_range / FITRIM / DT_DIR / DT_REG
 *                                              → <linux/fs.h>（+ <linux/fs_types.h>）
 *   struct kstatfs                              → <linux/statfs.h>  ★ 不是 fs.h
 *   d_make_root / d_splice_alias / d_instantiate / struct dentry → <linux/dcache.h>
 *   kmem_cache_create / kmem_cache_free / alloc_inode_sb / kvmalloc / kvfree /
 *     SLAB_RECLAIM_ACCOUNT / SLAB_ACCOUNT       → <linux/slab.h>
 *   virt_to_page / offset_in_page / PAGE_SIZE   → <linux/mm.h>
 *   vmalloc_to_page / is_vmalloc_addr           → <linux/vmalloc.h>（+ mm.h）
 *   memcpy_to_folio / folio_mark_uptodate / folio_size / folio_pos /
 *     invalidate_mapping_pages                  → <linux/pagemap.h>
 *   DIV_ROUND_UP / min_t / ARRAY_SIZE / BUILD_BUG_ON → <linux/kernel.h> + <linux/build_bug.h>
 *   pr_info / pr_err / pr_warn / pr_warn_ratelimited → <linux/printk.h>
 */
#include <linux/blkdev.h>
#include <linux/bio.h>
#include <linux/completion.h>
#include <linux/workqueue.h>
#include <linux/jiffies.h>
#include <linux/fs_context.h>   /* struct fs_context / fs_context_operations / get_tree_bdev */
#include <linux/uio.h>          /* ★ struct iov_iter / struct iovec / iov_iter_iovec / iter_is_iovec */
#include <linux/uaccess.h>      /* copy_{to,from}_user */
#include <linux/fs.h>
#include <linux/dcache.h>       /* d_make_root / d_splice_alias / d_instantiate */
#include <linux/statfs.h>       /* struct kstatfs：statfs 回调要**完整类型**才能写 f_type/f_blocks */
#include <linux/mm.h>           /* virt_to_page / offset_in_page */
#include <linux/vmalloc.h>      /* vmalloc_to_page：库的簇缓冲是 kvmalloc，内核栈是 vmap 栈 */
#include <linux/pagemap.h>      /* memcpy_to_folio / folio_mark_uptodate / invalidate_mapping_pages */
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/string.h>       /* memcpy / memset（内核自带的 string.h，不是 libc 那个） */
#include <linux/module.h>       /* MODULE_LICENSE / THIS_MODULE / module_init·exit */
#include <linux/version.h>

#include "stfs.h"                 /* 公开 API（vtable + 状态码 + 选项结构） */
#include "stfs_linux_platform.h"  /* 路 A：设备绑定用的库内部头（债务 D1/D2，见该文件） */

#define STFS_FS_NAME        "stfs"
#define STFS_BLOCKSIZE      4096u
#define STFS_IO_TIMEOUT_MS  STFS_SAFEPATH_IO_TIMEOUT_MS  /* stfs.h:208 = 100 */

/* ★判据②（请求合并）：簇工作区**多大**的唯一事实源在 30，不在本层（2026-12-16 收口）。
 *
 *   `STFS_ST_CLUSTER_SCRATCH_BYTES_FOR_REQMERGE(cluster_size)`（storage.h）
 *   = 1 簇基础 + ceil(窗口 / 每簇载荷) 个整簇镜像，窗口同处定义为 STFS_ST_REQMERGE_WINDOW_BYTES。
 *   驱动**只按它要内存**，不再自拼 `cluster_size + 128 KiB`。
 *
 * 为什么曾经是错的（drift；Windows 侧同一处也错，另行安排）：
 *   `cs + 128 KiB` 在 4 KiB 簇下给 33 簇 = 135,168 B，库要 34 簇 = 139,264 B（**少 1 簇 = 4,096 B**）；
 *   16 KiB 簇少 16,384 B、64 KiB 簇少 65,536 B —— 三档全少 1 簇。
 *   后果不是"差一点"：合并分支按 `n = min(ceil(窗口/载荷), staging_bytes/cs)` **夹**簇数
 *   （storage.c:1552-1556）⇒ **满窗口那一趟（33 簇）永远只能按 32 簇发一次设备写**，剩下单簇再发一次
 *   —— 静默降级。再叠加 `g_st_reqmerge` 默认 0 与 40 的数据面不走该入口（storage.h:629-637 已登记），
 *   生产上今天等于「每卷白占 128 KiB，一次都没合并过」。
 *
 * 分配失败 ⇒ 降级回 1 簇（旧行为：合并自动退回逐簇），不失败挂载。 */
#ifndef STFS_ST_CLUSTER_SCRATCH_BYTES_FOR_REQMERGE
#  error "storage.h 缺 STFS_ST_CLUSTER_SCRATCH_BYTES_FOR_REQMERGE（30 的尺寸出口）"
#endif
/* 钉住契约：4 KiB 簇 ⇒ 34 簇（= 1 + ceil(131072 / 4088)）＝ 139,264 B。
 * 这个数变了说明 30 的窗口或簇头大小变了 ⇒ 必须重审上面那段后果分析，不许静默漂移。 */
STFS_STATIC_ASSERT(STFS_ST_CLUSTER_SCRATCH_BYTES_FOR_REQMERGE(4096u) == 139264u,
                   "30 的簇工作区公式变了（4 KiB 簇应给 139,264 B = 34 簇）");

struct stfs_sb_info {
    struct super_block  *sb;
    struct block_device *bdev;
    const stfs_api_v1_t *api;       /* stfs_ea_host_open() 取到的 const 表（唯一生产入口） */
    stfs_handle_t        vol;       /* volume_open 句柄（stfs.h:1628） */
    stfs_meta_context_t *ctx;       /* ctx_storage；尺寸先查后用（§3 R2） */
    uint32_t             ctx_bytes;
    /* v1.23.0：40 的 per-volume 缓冲（**调用方给内存**，尺寸由 kernel.meta_mem_plan 给）。
     * 生命周期与 ctx 相同：40 的 open 里把指针抄进 mctx，直到 volume_close 都在用。 */
    stfs_volume_meta_mem_t meta_mem;
    void                *meta_stage;
    void                *meta_obj;
    uint32_t             meta_stage_bytes;
    uint32_t             meta_obj_bytes;
    /* 30 的调用方内存：簇工作区（≥ cluster_size）与位图分片缓存（slots × 记录字节）。
     * 不给簇工作区 ⇒ storage.c:643 STFS_ERR_BUFFER_TOO_SMALL（挂载 -ENOBUFS）。 */
    void                *cluster_scratch;
    uint32_t             cluster_scratch_bytes;
    void                *cache_mem;
    uint32_t             cache_bytes;
    stfs_sp_device_t     dev;       /* 路 A 设备描述符（D1） */
    struct mutex         lib_lock;  /* 风险#3（原 P0-5）：每次库调用进出各一次 */
    uint32_t             read_only;
    uint32_t             io_timeout_ms;
#ifdef STFS_LINUX_WITH_RULINGS
    /* 裁定 4：50 的日志上下文（调用方提供内存；由 journal_ctx_bytes 定尺寸）。
     * 生命周期必须**晚于** volume_close 释放：40 的提交点钩子指向它。 */
    void                *jctx;
    uint32_t             jctx_bytes;
    /* 裁定 2：SMART 周期采集 */
    struct delayed_work  smart_work;
    uint32_t             smart_degraded_reported;
    uint32_t             smart_ticks;          /* 第几拍（trace 用；R2 运行期证据据此数拍） */
    uint32_t             smart_active;        /* 0 = 已停（防自身重排活着越过 stop） */
    /* A3：空闲向下渗透（40 的调度一跳，经 05 的桥）。与 SMART 分开一条 work。 */
    struct delayed_work  penetrate_work;
    stfs_cluster_t       pen_log_cluster;      /* journal open 回的日志区根簇 */
    uint8_t             *pen_head;             /* 50 回读脚手架（一簇，调用方给） */
    uint32_t             pen_head_bytes;
    uint32_t             pen_active;           /* 0 = 已停（防自身重排活着越过 stop） */
    uint32_t             pen_unwired_reported; /* 「未接线」只报一次（不是每拍刷屏） */
#endif
};

#ifdef STFS_LINUX_WITH_RULINGS
/* 裁定 4：挂载路径的重放（失败即拒绝挂载）。定义在 stfs_linux_health.c。 */
int  stfs_linux_recover(struct stfs_sb_info *sbi, const stfs_volume_info_t *vinfo);
/* 裁定 2：SMART 周期采集（delayed_work）。 */
void stfs_linux_smart_start(struct stfs_sb_info *sbi);
void stfs_linux_smart_stop(struct stfs_sb_info *sbi);
/* SMART 采集间隔：**取 30 的唯一事实源**（storage.h:105 = 300 000 ms），不自己写数字。
 *
 * 曾经的 drift（2026-12-16 更正）：这里写 60 000 且注释自称"30 层的建议值口径"——值是库的 1/5，
 * 注释和值一起骗人。Windows 用同一个库常量（stfs_win.c:6501-6510 的 300 s，注释明写"与 30 同值"）。
 * 真机取证要短周期时用 module_param `smart_poll_ms` 覆盖，**不要改默认值**。 */
#define STFS_SMART_POLL_MS STFS_ST_SMART_DEFAULT_POLL_INTERVAL_MS

/* A3：空闲向下渗透（40 的调度一跳，经 05 的桥）。
 * 节奏与 SMART 分开：健康采集要慢（默认 300 s，同 STFS_SMART_POLL_MS）、渗透要勤（空闲才跑，且每拍很便宜）。
 * 后两个都可用模块参数覆盖（真机取证要短周期，同 smart_poll_ms 的理由）。 */
void stfs_linux_penetrate_start(struct stfs_sb_info *sbi);
void stfs_linux_penetrate_stop(struct stfs_sb_info *sbi);
void stfs_linux_penetrate_release(struct stfs_sb_info *sbi);
#define STFS_PENETRATE_MS      5000u
#define STFS_PENETRATE_BUDGET  8u
#endif

/* ---- 设备 I/O 层（P0-2）---- */
stfs_status_t stfs_linux_dev_read(stfs_sp_device_t *dev, uint64_t lba, uint32_t count,
                                  uint8_t *buf, uint32_t timeout_ms,
                                  uint32_t *sectors_done, uint32_t *timed_out);
stfs_status_t stfs_linux_dev_write(stfs_sp_device_t *dev, uint64_t lba, uint32_t count,
                                   const uint8_t *buf, uint32_t timeout_ms,
                                   uint32_t *sectors_done, uint32_t *timed_out);
stfs_status_t stfs_linux_dev_capacity(stfs_sp_device_t *dev, uint64_t *out_sectors);
/* 必须与 safepath.h 的 stfs_sp_discard_fn 逐字一致：4 参、**无结果出参** */
stfs_status_t stfs_linux_dev_discard(stfs_sp_device_t *dev, uint64_t lba, uint32_t count,
                                     uint32_t timeout_ms);
void          stfs_linux_dev_bind(struct stfs_sb_info *sbi, stfs_sp_device_t *dev);

/* ---- 卷/挂载（P0-3 / P0-8）---- */
/* 现代 fs_context 形态：get_tree_bdev() 要求的 fill_super 签名 */
int  stfs_linux_fill_super(struct super_block *sb, struct fs_context *fc);
void stfs_linux_put_super(struct super_block *sb);
int  stfs_linux_statfs(struct dentry *dentry, struct kstatfs *buf);
int  stfs_linux_sync_fs(struct super_block *sb, int wait);

/* ---- inode / 文件（P0-4..P0-7）---- */
struct inode *stfs_linux_iget(struct super_block *sb, stfs_file_id_t id, uint32_t is_dir);
void stfs_linux_evict_inode(struct inode *inode);
struct inode *stfs_linux_alloc_inode(struct super_block *sb);
void stfs_linux_free_inode(struct inode *inode);
int  stfs_linux_inode_cache_init(void);
void stfs_linux_inode_cache_exit(void);

extern const struct inode_operations stfs_linux_dir_inode_ops;
extern const struct inode_operations stfs_linux_file_inode_ops;
extern const struct file_operations  stfs_linux_file_ops;
extern const struct file_operations  stfs_linux_dir_ops;
extern const struct address_space_operations stfs_linux_aops;

/*
 * 库调用纪律（唯一允许出现 "sbi->api->" 的地方）：
 * 所有库调用都必须经过本宏 —— 让"每次调用进出各一次锁"是结构性的，
 * 不靠人记得。判据脚本 C10 检查 .c 里没有裸 "sbi->api->"。
 */
#define STFS_LIB(sbi, call)                        \
    ({                                             \
        stfs_status_t __rc;                        \
        mutex_lock(&(sbi)->lib_lock);              \
        __rc = (sbi)->api->call;                   \
        mutex_unlock(&(sbi)->lib_lock);            \
        __rc;                                      \
    })

/*
 * ctx_storage 尺寸：**先查后用**。
 * API v1.8.0 已落地 volume_ctx_bytes（stfs.h:1765 文档 / :1772 字段）⇒ 债务 D3 已还清，
 * 本函数**不再**出现 sizeof(stfs_meta_context_t)（这正是 D3 的还清判据）。
 * 实现未申报（= 0）⇒ 拒绝，不猜。
 */
static inline uint32_t stfs_linux_ctx_bytes(const stfs_api_v1_t *api, stfs_status_t *out_rc)
{
    stfs_library_info_t info;
    stfs_status_t rc;

    memset(&info, 0, sizeof(info));
    info.struct_size = (uint32_t)sizeof(info);
    rc = api->info(&info);
    if (rc != STFS_OK) {
        if (out_rc)
            *out_rc = rc;
        return 0u;
    }
    if (info.volume_ctx_bytes == 0u) {
        if (out_rc)
            *out_rc = STFS_ERR_NOT_READY;   /* 未申报 ⇒ 明确拒绝，不拿猜测值去 kzalloc */
        return 0u;
    }
    if (out_rc)
        *out_rc = STFS_OK;
    return info.volume_ctx_bytes;
}

/* stfs_status_t -> errno（drv-linux.md §1.4 的表；未列出的按 -EIO 并打印原码）。 */
static inline int stfs_linux_errno(stfs_status_t rc, const char *what)
{
    switch (rc) {
    case STFS_OK:                        return 0;
    case STFS_ERR_NOT_FOUND:             return -ENOENT;
    case STFS_ERR_ALREADY_EXISTS:        return -EEXIST;
    case STFS_ERR_NOT_DIR:               return -ENOTDIR;
    case STFS_ERR_IS_DIR:                return -EISDIR;
    case STFS_ERR_DIR_NOT_EMPTY:         return -ENOTEMPTY;
    case STFS_ERR_NAME_CONFLICT:         return -EEXIST;
    case STFS_ERR_NO_SPACE:              return -ENOSPC;
    case STFS_ERR_JOURNAL_FULL:          return -ENOSPC;
    case STFS_ERR_ACCESS_DENIED:         return -EACCES;
    case STFS_ERR_READ_ONLY:             return -EROFS;
    case STFS_ERR_TIMEOUT:               return -ETIMEDOUT;
    case STFS_ERR_BUSY:                  return -EBUSY;
    case STFS_ERR_TXN_CONFLICT:          return -EBUSY;
    case STFS_ERR_CORRUPT:               return -EUCLEAN;
    case STFS_ERR_INTEGRITY_UNCERTAIN:   return -EIO;
    case STFS_ERR_NOT_SUPPORTED:         return -EOPNOTSUPP;
    /* task-226：旧卷/未来卷的格式版本不符（分类码 -5）如实上浮，不压成 -EIO */
    case STFS_ERR_VERSION_MISMATCH:      return -EOPNOTSUPP;
    case STFS_ERR_INVALID_ARG:           return -EINVAL;
    case STFS_ERR_INVALID_HANDLE:        return -EBADF;
    case STFS_ERR_BUFFER_TOO_SMALL:      return -ENOBUFS;
    case STFS_ERR_NAME_INVALID:          return -EINVAL;
    case STFS_ERR_PATH_TOO_LONG:         return -ENAMETOOLONG;
    case STFS_ERR_ABI_MISMATCH:          return -EPROTONOSUPPORT;
    case STFS_ERR_RECOVERY_REQUIRED:     return -EUCLEAN;
    default:
        pr_err_ratelimited(STFS_FS_NAME ": %s: 未映射状态码 %d（按 -EIO 上报，不静默）\n",
                           what, (int)rc);
        return -EIO;
    }
}

/*
 * file_id → i_ino 的**唯一**映射（os-nav：VFS 编号，作用对象是 OS 的 inode 键）。
 *
 * 为什么 +1（Lead 裁定 2026-12-16）：根目录的 folder_id 是 **0**（40 的 dir.c 约定），
 *   而 VFS 的 ino 0 表示「无 inode」（`iget_locked(sb, 0)` 不合法）。
 *   换成裸 file_id 就得给根另编一个 ino ⇒ 根与普通文件两套换算，**映射从一条变成两条**，
 *   得不偿失；+1 让「根 = 1、其余 = id + 1」共用一个式子。
 * 为什么必须走这个函数：2026-12-16 之前 iget 用 `id + 1`、create 直接写 `at.file_id`，
 *   同一个文件经两条路会拿到**两个不同的 ino**（勘察报告 D4）。
 * 判据：`i_ino` 的赋值只许出现在 iget / create 两处，且都必须经本函数。
 */
static inline unsigned long stfs_linux_ino(stfs_file_id_t id)
{
    return (unsigned long)(id + 1u);
}

/* 非法 UTF-8 的哨兵值（`stfs_linux_utf16_units` 用）。不用 UINT32_MAX：
 * 内核头不保证它与 <stdint.h> 同名可见（-nostdinc 下只有 <linux/types.h>）。 */
#define STFS_LINUX_UTF16_INVALID 0xFFFFFFFFu

/* Windows 面额外要求的"≤255 个 UTF-16 单元"（stfs_win.c:10616-10623 的
 * STFS_WIN_MAX_COMPONENT_WCHARS）。Linux 侧 VFS 已按 255 **字节**卡死输入，故这条今天
 * 不可能触发；留着是为了两件事：
 *   ① 将来 VFS 放宽或走非 VFS 入口时，不静默放过超限名；
 *   ② 把"同一套名字在两平台上限不一致"这个事实钉在代码里（勘察 D3）。
 * 两平台上限对齐后删掉本宏，并同步报告。 */
#define STFS_LINUX_NAME_MAX_UTF16_UNITS 255u

/*
 * UTF-8 字节流 → UTF-16 单元数（os-nav：为 Windows 面的上限口径服务）。
 * 4 字节序列（U+10000 以上）在 UTF-16 里是一对代理 ⇒ 记 2 个单元。
 * 非法 UTF-8 返回 STFS_LINUX_UTF16_INVALID：本层不猜，交给库的 NAME_INVALID。
 */
static inline uint32_t stfs_linux_utf16_units(const char *s, uint32_t bytes)
{
    uint32_t i = 0u;
    uint32_t units = 0u;

    while (i < bytes) {
        uint8_t c = (uint8_t)s[i];
        uint32_t adv;

        if (c < 0x80u)
            adv = 1u;
        else if ((c & 0xE0u) == 0xC0u)
            adv = 2u;
        else if ((c & 0xF0u) == 0xE0u)
            adv = 3u;
        else if ((c & 0xF8u) == 0xF0u)
            adv = 4u;
        else
            return STFS_LINUX_UTF16_INVALID;
        if (i + adv > bytes)
            return STFS_LINUX_UTF16_INVALID;
        units += (adv == 4u) ? 2u : 1u;
        i += adv;
    }
    return units;
}

#endif /* STFS_LINUX_H */

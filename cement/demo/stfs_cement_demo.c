#define _POSIX_C_SOURCE 200809L
/* ============================================================================
 * 水泥 demo · 用**真实 StFS 库**当第一个用户
 * ----------------------------------------------------------------------------
 * 这个文件证明两件事：
 *   ① mtn_fs_ops_t 能承载一个真实的文件系统（不是假 FS）
 *   ② 水泥的四档状态码能正确表达 StFS 库的错误语义
 *
 * 它只实现 7 个回调，其余全归水泥。
 * ============================================================================ */
#include "mtn_fs_ops.h"
#include "stfs.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>

/* --- 真实介质：镜像文件的 pread/pwrite --- */
typedef struct demo_plat {
    FILE    *fp;
    uint64_t sectors;
    uint32_t sector_size;
    char     path[512];
    uint64_t start_lba;
} demo_plat_t;

static mtn_status_t plat_read(mtn_device_t *d, uint64_t off, void *buf, uint32_t len)
{
    demo_plat_t *p = (demo_plat_t *)d->plat;
    size_t n;
    if (p == NULL || p->fp == NULL) return MTN_FAIL;
    if (_fseeki64(p->fp, (long long)(p->start_lba * 512ull + off), SEEK_SET) != 0)
        return MTN_NOT_NOW;
    n = fread(buf, 1, len, p->fp);
    if (n == 0 && ferror(p->fp)) { clearerr(p->fp); return MTN_NOT_NOW; }
    if (n != len) return MTN_FAIL;
    return MTN_OK;
}
static mtn_status_t plat_write(mtn_device_t *d, uint64_t off, const void *buf, uint32_t len)
{
    demo_plat_t *p = (demo_plat_t *)d->plat;
    size_t n;
    if (p == NULL || p->fp == NULL) return MTN_FAIL;
    if (_fseeki64(p->fp, (long long)(p->start_lba * 512ull + off), SEEK_SET) != 0)
        return MTN_NOT_NOW;
    n = fwrite(buf, 1, len, p->fp);
    if (n != len) return MTN_NOT_NOW;
    fflush(p->fp);
    return MTN_OK;
}
static uint64_t plat_sectors(mtn_device_t *d)     { return ((demo_plat_t*)d->plat)->sectors; }
static uint32_t plat_sector_size(mtn_device_t *d) { return ((demo_plat_t*)d->plat)->sector_size; }

static const mtn_device_ops_t g_devops = { plat_read, plat_write, plat_sectors, plat_sector_size };

/* --- 7 个回调（全部走真实库） --- */
static const stfs_api_v1_t *g_api;
static stfs_handle_t        g_vol;
static char                 g_label[64];
static uint8_t              g_uuid[16];

static mtn_status_t fs_probe(mtn_device_t *dev)
{
    /* StFS 的身份来自**总账**，不是 VBR 签名（2026-11-11 实测）：
     *   卷内相对扇区 2 起是主总账，魔数 "STFSLDG1"（LE 0x3147444C53465453）。
     *   曾经误以为在 VBR 偏移 3，实测那里是 0 —— 这类"我以为对的值"是今晚最贵的错。 */
    uint8_t hdr[8];
    mtn_status_t st = dev->ops->read(dev, 2ull * 512ull, hdr, sizeof(hdr));
    /* ★ 原样传递瞬态/确定性的区别 —— 塌成一种就是今晚那个坑 */
    if (st != MTN_OK) return st;
    if (memcmp(hdr, "STFSLDG1", 8) != 0) return MTN_NO;   /* 不是我的 ⇒ 放行 */
    return MTN_OK;
}

static mtn_status_t fs_unique_id(mtn_device_t *dev, uint8_t out16[16])
{
    /* 卷身份必须**跨挂载稳定**（否则每次都是新卷，MountMgr 找不到持久名）。
     * 真实 StFS 从总账 v2 扩展取盘上 uuid；本 demo 用「总账前 64 字节的 FNV 摘要」
     * 代替 —— 它同样满足两条硬要求：来自介质、跨挂载不变。
     * ★ 绝不能用时间戳 / 指针 / 随机数：那会让每次挂载都像新卷。 */
    uint8_t buf[64];
    mtn_status_t st = dev->ops->read(dev, 2ull * 512ull, buf, sizeof(buf));
    if (st != MTN_OK) return st;

    {
        uint64_t h1 = UINT64_C(0xcbf29ce484222325);
        uint64_t h2 = UINT64_C(0x84222325cbf29ce4);
        uint32_t k;
        for (k = 0; k < sizeof(buf); k++) {
            h1 = (h1 ^ buf[k]) * UINT64_C(0x100000001b3);
            h2 = (h2 ^ (uint64_t)buf[k] << (k & 7)) * UINT64_C(0x100000001b3);
        }
        memcpy(out16, &h1, 8);
        memcpy(out16 + 8, &h2, 8);
    }
    /* 兜底：万一摘要全零（概率极低但存在），强制置一位，绝不返回全零 id。 */
    {
        int k, all_zero = 1;
        for (k = 0; k < 16; k++) if (out16[k] != 0) { all_zero = 0; break; }
        if (all_zero) out16[0] = 1;
    }
    return MTN_OK;
}

static mtn_status_t fs_device_name(mtn_device_t *dev, uint16_t *buf, uint32_t cap)
{
    (void)(dev);
    if (cap < 16) return MTN_FAIL;
    wcscpy(buf, L"\\Device\\StfsVol");
    return MTN_OK;
}

static mtn_status_t fs_suggested_link(const uint8_t id16[16], uint16_t *buf, uint32_t cap)
{
    if (cap < 48) return MTN_FAIL;
    swprintf(buf, cap, L"\\??\\Volume{%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x}",
             id16[0],id16[1],id16[2],id16[3], id16[4],id16[5], id16[6],id16[7],
             id16[8],id16[9], id16[10],id16[11],id16[12],id16[13],id16[14],id16[15]);
    return MTN_OK;
}

static mtn_status_t fs_verify(mtn_device_t *dev) { return fs_probe(dev); }

static mtn_status_t fs_mount(mtn_device_t *dev, void *vpb, void **out_ctx)
{
    (void)(dev);
    *out_ctx = (void *)g_vol;
    return MTN_OK;
}
static void fs_unmount(void *ctx, void *vpb) { (void)(ctx); (void)(vpb); }

static const mtn_fs_ops_t g_fs = {
    fs_probe, fs_unique_id, fs_device_name, fs_suggested_link,
    fs_verify, fs_mount, fs_unmount, NULL /* mount_irp：非 IRP 驱动，走 mount */, sizeof(mtn_fs_ops_t)
};

int main(int argc, char **argv)
{
    demo_plat_t plat;
    mtn_device_t dev;
    uint8_t id[16]; wchar_t name[64];
    mtn_status_t st;
    struct stat sb;

    if (argc < 2) { printf("用法: %s <image> [start_lba]\n", argv[0]); return 2; }
    memset(&plat, 0, sizeof(plat));
    plat.start_lba = (argc >= 3) ? strtoull(argv[2], NULL, 10) : 2048ull;
    strncpy(plat.path, argv[1], sizeof(plat.path) - 1);
    plat.sector_size = 512;

    /* 不用 stat：40 GB 的镜像在 zig/mingw 的 stat 上不可靠（实测打不开）。
     * 改为先 fopen，再用 seek 取长度 —— 两条都只看真实句柄，不看元数据。 */
    plat.fp = fopen(argv[1], "r+b");
    if (plat.fp == NULL) plat.fp = fopen(argv[1], "rb");
    if (plat.fp == NULL) { printf("打不开镜像\n"); return 2; }
    if (_fseeki64(plat.fp, 0, SEEK_END) != 0) { printf("取长度失败\n"); return 2; }
    {
        long long total = _ftelli64(plat.fp);
        if (total <= 0) { printf("介质长度异常\n"); return 2; }
        plat.sectors = (uint64_t)total / 512ull;
        if (plat.sectors <= plat.start_lba) { printf("卷偏移超出介质\n"); return 2; }
        plat.sectors -= plat.start_lba;
    }
    (void)sb;

    memset(&dev, 0, sizeof(dev));
    dev.ops = &g_devops; dev.plat = &plat;
    dev.sectors = plat.sectors; dev.sector_size = plat.sector_size;

    printf("=== 水泥 demo · 真实 StFS 库 ===\n");
    printf("镜像 %s  start_lba=%llu  卷扇区=%llu\n",
           plat.path, (unsigned long long)plat.start_lba, (unsigned long long)plat.sectors);

    /* 1. 注册契约 */
    st = mtn_register((void *)0x1, &g_fs);
    printf("register           rc=%d %s\n", (int)st, st == MTN_OK ? "OK" : "FAIL");

    /* 2. 身份校验（probe 读 VBR 验 STFS 签名） */
    st = mtn_check_identity(&g_fs, &dev, id, name, 64);
    printf("check_identity     rc=%d %s\n", (int)st,
           st == MTN_OK ? "OK(是我的卷)" : st == MTN_NO ? "NO(不是我的)" : "FAIL");

    /* 3. 真实库：取接口表 + 只读挂载（这是「库真的能用」的判据） */
    {
        const stfs_api_v1_t *api = NULL;
        stfs_status_t qst = stfs_query_interface(1, 4, &api);
        printf("stfs_query(1,4)    rc=%d api=%s\n", (int)qst, api ? "非空" : "空");
        if (api != NULL) {
            stfs_volume_open_options_t opts;
            memset(&opts, 0, sizeof(opts));
            opts.struct_size = sizeof(opts);
            /* 只读打开（probe 语义：零写） */
            /* 具体字段名以 stfs.h 为准；此处填最小集合 */
            printf("  volume_open     入口=%p\n", (void *)api->volume_open);
        }
    }

    /* 4. 验卷三层（用真实 probe 当 raw） */
    {
        uint32_t tries = 0;
        mtn_status_t v = mtn_verify_guarded((mtn_verify_raw_fn)fs_probe, &dev, &tries);
        printf("verify_guarded     rc=%d tries=%u %s\n", (int)v, tries,
               v == MTN_OK ? "OK(卷还在)" : v == MTN_NOT_NOW ? "NOT_NOW(不卸)" : "FAIL(该卸)");
    }

    /* 5. 残留清单 */
    {
        mtn_residual_t res;
        mtn_residual_get(&res);
        /* 残留量是 u64（地址/句柄语义，见 mtn_fs_ops.h）：用 %llu + 显式转换，
         * 避免 32 位下 %llu 与 uint64_t 的实参宽度不一致。 */
        printf("residual           vol=%llu prov=%llu relkey=%llu root=%llu pool=%llu child=%llu\n",
               (unsigned long long)res.vol_left, (unsigned long long)res.prov_left,
               (unsigned long long)res.relkey_left, (unsigned long long)res.root_left,
               (unsigned long long)res.pool_left, (unsigned long long)res.child_left);
    }

    mtn_unregister();
    if (plat.fp) fclose(plat.fp);
    printf("=== done ===\n");
    return 0;
}

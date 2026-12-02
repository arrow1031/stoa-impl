/* ============================================================================
 * 水泥 · 参考最小 FSD（证明契约可实现，且五块地基的语义自洽）
 * ----------------------------------------------------------------------------
 * 这个文件不是 StFS，是一个"假文件系统"：它只回固定答案。
 * 它的作用是**证明 mtn_fs_ops_t 是完整的**——任何 FSD 只要实现这 7 个回调就能跑。
 * 同时它把今晚的几个判据变成可执行断言。
 * ============================================================================ */
#include "mtn_fs_ops.h"
#include <stdio.h>
#include <string.h>

/* --- 假设备：64 MiB，头部有魔数 "DEMO" --- */
#define DEMO_MAGIC "DEMO"
static uint8_t g_disk[65536];
static int     g_reads;
static int     g_fail_mode;   /* 0=正常 1=瞬态错 2=介质变了 */

static mtn_status_t dev_read(mtn_device_t *d, uint64_t off, void *buf, uint32_t len)
{
    (void)d; g_reads++;
    if (g_fail_mode == 1) return MTN_NOT_NOW;          /* 瞬态 */
    if (g_fail_mode == 2) return MTN_FAIL;             /* 确定性 */
    if (off + len > sizeof(g_disk)) return MTN_FAIL;
    memcpy(buf, g_disk + off, len);
    return MTN_OK;
}
static mtn_status_t dev_write(mtn_device_t *d, uint64_t off, const void *buf, uint32_t len)
{ (void)d; if (off + len > sizeof(g_disk)) return MTN_FAIL; memcpy(g_disk + off, buf, len); return MTN_OK; }
static uint64_t     dev_sectors(mtn_device_t *d)      { (void)d; return 131072ull; }
static uint32_t     dev_sector_size(mtn_device_t *d)  { (void)d; return 512u; }

static const mtn_device_ops_t g_devops = { dev_read, dev_write, dev_sectors, dev_sector_size };

/* --- 7 个回调 --- */
static mtn_status_t fs_probe(mtn_device_t *dev)
{
    uint8_t hdr[4];
    mtn_status_t st = dev->ops->read(dev, 0, hdr, 4);
    /* ★ 必须原样传递「瞬态」与「确定性」的区别：
     *   把 FAIL 塌成 NOT_NOW ⇒ 介质真的走了也不卸（卷永远活着）
     *   把 NOT_NOW 塌成 FAIL ⇒ 一次超时就卸载（数据风险）
     *   这是 FSD 侧最容易犯、也最贵的一类错。 */
    if (st != MTN_OK) return st;
    return memcmp(hdr, DEMO_MAGIC, 4) == 0 ? MTN_OK : MTN_NO;   /* 不是我的 ⇒ 放行 */
}
static mtn_status_t fs_unique_id(mtn_device_t *dev, uint8_t out16[16])
{
    (void)dev;
    /* 跨挂载稳定：来自介质，不是时间戳 */
    memset(out16, 0, 16); memcpy(out16, "DEMOVOL1", 8);
    return MTN_OK;
}
static mtn_status_t fs_device_name(mtn_device_t *dev, uint16_t *buf, uint32_t cap)
{
    (void)dev;
    if (cap < 16) return MTN_FAIL;
    wcscpy(buf, L"\\Device\\DemoVol");
    return MTN_OK;
}
static mtn_status_t fs_suggested_link(const uint8_t id16[16], uint16_t *buf, uint32_t cap)
{
    (void)id16;
    if (cap < 32) return MTN_FAIL;
    wcscpy(buf, L"\\??\\Volume{dem0-0000-0000-0000-000000000001}");
    return MTN_OK;
}
static mtn_status_t fs_verify(mtn_device_t *dev) { return fs_probe(dev); }
/* vpb 参数（G6，2026-11-12）：VPB 由 I/O 管理器给，FS 把卷设备填进 Vpb->DeviceObject。
 * 用户态测试没有 VPB，传 NULL 即可 —— 契约允许 NULL（内核态才有意义）。 */
static mtn_status_t fs_mount(mtn_device_t *dev, void *vpb, void **out_ctx) {
    (void)dev; (void)vpb; *out_ctx = (void*)1; return MTN_OK;
}
static void         fs_unmount(void *ctx, void *vpb) { (void)ctx; (void)vpb; }

static const mtn_fs_ops_t g_fs = {
    fs_probe, fs_unique_id, fs_device_name, fs_suggested_link,
    fs_verify, fs_mount, fs_unmount, NULL /* mount_irp：非 IRP 驱动，走 mount */, sizeof(mtn_fs_ops_t)
};

/* --- 断言 --- */
static int g_fail;
#define CHECK(cond, msg) do { if (!(cond)) { printf("FAIL: %s\n", msg); g_fail++; } else printf("ok  : %s\n", msg); } while (0)

int main(void)
{
    mtn_device_t dev;
    uint8_t id[16]; wchar_t name[64];
    mtn_status_t st;
    mtn_residual_t res;

    memset(&dev, 0, sizeof(dev));
    dev.ops = &g_devops;
    memcpy(g_disk, DEMO_MAGIC, 4);

    /* 1. 注册：缺回调必须被拒 */
    {
        mtn_fs_ops_t bad = g_fs; bad.verify = NULL;
        CHECK(mtn_register((void*)0x1, &bad) == MTN_FAIL, "缺 verify 的契约被拒绝注册");
        bad = g_fs; bad.struct_size = 4;
        CHECK(mtn_register((void*)0x1, &bad) == MTN_FAIL, "struct_size 不匹配被拒绝");
    }
    /* 2. 正常注册 */
    CHECK(mtn_register((void*)0x1, &g_fs) == MTN_OK, "完整契约注册成功");
    CHECK(mtn_register((void*)0x1, &g_fs) == MTN_FAIL, "重复注册被拒绝");

    /* 3. 身份校验：魔数对 ⇒ 通过；魔数错 ⇒ MTN_NO（放行给别人） */
    CHECK(mtn_check_identity(&g_fs, &dev, id, name, 64) == MTN_OK, "身份校验通过");
    g_disk[0] = 'X';
    CHECK(mtn_check_identity(&g_fs, &dev, id, name, 64) == MTN_NO, "魔数不符 ⇒ MTN_NO（放行）");
    g_disk[0] = 'D';

    /* 4. 全零 unique_id 必须被拒 */
    {
        mtn_fs_ops_t zero = g_fs;
        zero.unique_id = NULL;   /* 先测缺回调 */
        CHECK(mtn_register((void*)0x2, &zero) == MTN_FAIL, "缺 unique_id 被拒");
    }

    /* 5. 验卷三层：瞬态错 ⇒ 不卸（MTN_NOT_NOW） */
    {
        uint32_t tries = 0;
        mtn_status_t (*raw)(void*) = NULL;
        (void)raw;
        g_fail_mode = 1;
        st = mtn_verify_guarded((mtn_verify_raw_fn)fs_verify, &dev, &tries);
        CHECK(st == MTN_NOT_NOW, "瞬态错 ⇒ NOT_NOW（不卸）");
        CHECK(tries == 2, "瞬态错重试了一次（tries=2）");
        g_fail_mode = 2;
        tries = 0;
        st = mtn_verify_guarded((mtn_verify_raw_fn)fs_verify, &dev, &tries);
        CHECK(st == MTN_FAIL, "介质变了 ⇒ FAIL（该卸）");
        CHECK(tries == 1, "确定性错不重试（tries=1）");
        g_fail_mode = 0;
    }

    /* 6. 拆除：残留清单可读 */
    {
        mtn_teardown_step_t steps[1];
        steps[0].name = "noop"; steps[0].fn = NULL; steps[0].ctx = NULL;
        mtn_residual_get(&res);
        CHECK(res.vol_left == 0 && res.prov_left == 0 && res.relkey_left == 0,
              "初始残留全 0");
        CHECK(mtn_teardown(steps, 1, &res) == MTN_OK, "拆除返回 OK");
        mtn_residual_get(&res);
        CHECK(res.vol_left == 0, "无操作拆除后残留仍 0");
    }

    /* 7. 反注册 */
    mtn_unregister();
    CHECK(mtn_register((void*)0x3, &g_fs) == MTN_OK, "反注册后可重新注册");

    printf("\n%s (fail=%d, reads=%d)\n", g_fail ? "RESULT: FAIL" : "RESULT: PASS", g_fail, g_reads);
    return g_fail ? 1 : 0;
}

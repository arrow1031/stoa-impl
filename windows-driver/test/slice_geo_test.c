/* slice_geo_test.c —— 几何包装 + WinRawIo 前置参数门（StfsWinRawPlan）的生产原文回归（task-255）。
 *
 * 依赖：gen_slice.py geo 先把 stfs_win.c 里 `@slice:begin geo-plan` … `@slice:end geo-plan` 之间的
 *       **原文**抽到 <build>/slice_geo.inc；本文件提供同名类型 shim / 假 geo 表，然后 #include 它。
 *
 * 为什么这条切片存在：2026-12-16 的 S4 接线把 WinRawIo 的容量/换算判据改成两个薄包装
 *   （StfsWinSectorsFit / StfsWinBytesOfSectors），而这两个包装在 g_geo_ops == NULL 时**如实返回 0**；
 *   但 g_geo_ops 当时只在 StfsWinOpenVolumeBody（认领闸门之后）赋值 ⇒ 认领读还没发 I/O 就
 *   STATUS_INVALID_PARAMETER（VM 实测 Off0Rc=0xC000000D / Off0Got=0 / ClaimOffRc=9 / MountVolRc=0xC000014F），
 *   卷永远挂不上、且没有一条判据变红（静默挂不上）。
 * 现在把取表前移（StfsWinGeoOpsTryInit），并把 WinRawIo 的前置参数门抽成纯函数 StfsWinRawPlan：
 *   g_geo_ops == NULL ⇒ plan **必须回非 0**（拒，可判）；g_geo_ops 就绪 ⇒ 0 且给出 byte_off/want；
 *   越界/空范围 ⇒ 1（oob=1，调用方记 RawOob）；换算溢出 ⇒ 2。下面逐个判。
 */
#include "mock_win_types.h"

#ifndef SLICE_INC_FILE
#define SLICE_INC_FILE "slice_geo.inc"
#endif

/* stfs_geo_ops_t 用真头（mock_win_types.h → fs-api-design/stfs.h）里的定义，不手抄。 */

static const stfs_geo_ops_t *g_geo_ops = NULL;   /* 切片外的前置声明（驱动里是文件级 static） */

#include SLICE_INC_FILE

/* ---------------- 假 geo 表（行为与 30 的 stfs_geo.c 同口径的最小模型） ---------------- */
static uint32_t m_bytes(uint64_t sectors, uint64_t *out_bytes)
{
    if (out_bytes == NULL) { return 1u; }
    if (sectors > 0x001FFFFFFFFFFFFFull) { return 1u; }   /* 上界（与库一致：不猜） */
    *out_bytes = sectors * 512ull;
    return STFS_GEO_OK;
}
static uint32_t m_bytes_of(uint64_t bytes, uint64_t *out_sectors)
{
    if (out_sectors == NULL) { return 1u; }
    *out_sectors = bytes / 512ull;
    return STFS_GEO_OK;
}
static uint32_t m_fit(uint64_t lba, uint64_t count, uint64_t capacity)
{
    if (capacity == 0ull) { return 0u; }
    if (lba > capacity) { return 0u; }
    if (count > capacity - lba) { return 0u; }
    return 1u;
}
static uint32_t m_disk_lba(uint64_t base, uint64_t lba, uint64_t *out)
{
    if (out == NULL) { return 1u; }
    *out = base + lba;
    return STFS_GEO_OK;
}
static const stfs_geo_ops_t G = {
    .bytes_of_sectors = m_bytes,
    .sectors_of_bytes = m_bytes_of,
    .sectors_fit = m_fit,
    .disk_lba = m_disk_lba,
};

static int g_checks = 0;
static int g_failed = 0;
static void ck(int cond, const char *label)
{
    g_checks++;
    if (cond) { printf("  [OK]   %s\n", label); }
    else { g_failed++; printf("  [FAIL] %s\n", label); }
}

int main(void)
{
    uint64_t bo = 0ull, wt = 0ull, v = 0ull;
    int oob = -1;
    int rc;

    /* ── T1：g_geo_ops == NULL ⇒ 三个包装如实回 0（不假装算出来了） ── */
    g_geo_ops = NULL;
    ck(StfsWinSectorsFit(0ull, 1ull, 100ull) == 0, "T1 NULL 表：StfsWinSectorsFit 回 0");
    ck(StfsWinBytesOfSectors(1ull, &v) == 0, "T1 NULL 表：StfsWinBytesOfSectors 回 0");
    ck(StfsWinSectorsToBytes(1ull) == 0ull, "T1 NULL 表：StfsWinSectorsToBytes 回 0");
    /* ── T2：g_geo_ops == NULL ⇒ WinRawIo 前置参数门可判（非 0 + oob=1），绝不静默放行 ── */
    oob = -1; bo = 0xAA; wt = 0xBB;
    rc = StfsWinRawPlan(0ull, 1u, 0xFFFFFFFFull, &bo, &wt, &oob);
    ck(rc != 0, "T2 NULL 表：StfsWinRawPlan 回非 0（可判，不静默放行）");
    ck(oob == 1, "T2 NULL 表：oob=1（属越界族，调用方记 RawOob）");
    ck(bo == 0xAA && wt == 0xBB, "T2 NULL 表：拒时不改 out 参数");

    /* ── 表就绪 ── */
    g_geo_ops = &G;
    /* T3：正常 512 B 单扇区 */
    bo = 0xAA; wt = 0xBB; oob = -1;
    rc = StfsWinRawPlan(0ull, 1u, 0xFFFFFFFFull, &bo, &wt, &oob);
    ck(rc == 0, "T3 正常：StfsWinRawPlan 回 0");
    ck(bo == 0ull && wt == 512ull, "T3 正常：byte_off=0 / want=512");
    ck(oob == 0, "T3 正常：oob=0");
    /* T4：末端一扇区（lba=cap-1, count=1）可读 */
    bo = 0xAA; wt = 0xBB; oob = -1;
    rc = StfsWinRawPlan(99ull, 1u, 100ull, &bo, &wt, &oob);
    ck(rc == 0 && bo == 99ull * 512ull && wt == 512ull && oob == 0,
       "T4 末端一扇区：可读（byte_off=99*512, want=512）");
    /* T5：越界一扇区（lba=cap, count=1）⇒ 1 + oob=1 */
    oob = -1; bo = 0xAA; wt = 0xBB;
    rc = StfsWinRawPlan(100ull, 1u, 100ull, &bo, &wt, &oob);
    ck(rc == 1 && oob == 1, "T5 越界：rc=1 / oob=1");
    ck(bo == 0xAA && wt == 0xBB, "T5 越界：不改 out 参数");
    /* T6：跨末端（lba=99, count=2, cap=100）⇒ 1 + oob=1 */
    oob = -1;
    rc = StfsWinRawPlan(99ull, 2u, 100ull, &bo, &wt, &oob);
    ck(rc == 1 && oob == 1, "T6 跨末端：rc=1 / oob=1");
    /* T7：max_sectors == 0 ⇒ 1 + oob=1；count == 0 ⇒ 1 + oob=1 */
    oob = -1; rc = StfsWinRawPlan(0ull, 1u, 0ull, &bo, &wt, &oob);
    ck(rc == 1 && oob == 1, "T7 max_sectors=0：rc=1 / oob=1");
    oob = -1; rc = StfsWinRawPlan(0ull, 0u, 100ull, &bo, &wt, &oob);
    ck(rc == 1 && oob == 1, "T7 count=0：rc=1 / oob=1");
    /* T8：换算溢出（start 超 bytes_of_sectors 上界）⇒ 2（与越界族分开） */
    oob = -1; bo = 0xAA; wt = 0xBB;
    rc = StfsWinRawPlan(0x0020000000000000ull, 1u, 0xFFFFFFFFFFFFFFFFull, &bo, &wt, &oob);
    ck(rc == 2 && oob == 0, "T8 换算溢出：rc=2 / oob=0（不与越界混）");
    /* T9：三个包装 + 换算在表就绪时给出真值 */
    v = 0ull; ck(StfsWinBytesOfSectors(3ull, &v) == 1 && v == 1536ull, "T9 BytesOfSectors(3)=1536");
    v = 0ull; ck(StfsWinSectorsOfBytes(1024ull, &v) == 1 && v == 2ull, "T9 SectorsOfBytes(1024)=2");
    ck(StfsWinSectorsFit(99ull, 1ull, 100ull) == 1, "T9 SectorsFit(99,1,100)=1");
    ck(StfsWinSectorsFit(100ull, 1ull, 100ull) == 0, "T9 SectorsFit(100,1,100)=0");
    v = 0ull; ck(StfsWinDiskLba(2048ull, 5ull, &v) == 1 && v == 2053ull, "T9 DiskLba(2048,5)=2053");
    ck(StfsWinSectorsToBytes(4ull) == 2048ull, "T9 SectorsToBytes(4)=2048");

    printf("SUMMARY slice_geo verdict=%s checks=%d failed=%d\n",
           (g_failed == 0) ? "PASS" : "FAIL", g_checks, g_failed);
    return (g_failed == 0) ? 0 : 1;
}

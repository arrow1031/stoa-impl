/*
 * test_create_profile.c — 包 05 · 属性并集 v2 ②：创建模板（umask/uid/gid/special）+ 创建请求位
 * ============================================================================
 * 走公开表（stfs_query_interface → api）真挂载可挂载卷，钉：
 *   ① 默认 profile：get 回 umask=0022 / uid=gid=0 / flags=0；非法参数（umask 越界、struct_size 不符、NULL）拒；
 *   ② create_profile_set(umask=0027, uid=1000, gid=2000, special=HIDDEN) ⇒ 新建文件 v2 属性
 *      mode=0640 / uid=1000 / gid=2000 / special=HIDDEN|ARCHIVE；
 *   ③ file_open_options.create_special_bits=TEMPORARY 只并当次对象 ⇒ special=HIDDEN|TEMPORARY|ARCHIVE；
 *   ④ dir_create_ex(create_special_bits=SYSTEM) ⇒ 目录 mode=0750 / uid=1000 / gid=2000 / special=HIDDEN|SYSTEM；
 *   ⑤ flags=0 清除 profile ⇒ get 回默认；旧 dir_create 走默认 ⇒ 目录 0755/0/0；
 *   ⑥ v1.34.0 F+ 路：attr_sd_assign 显式 SD 原样存/无显式按父继承或默认模板生成（owner=调用者 SID、
 *      模板 4 ACE、目录 OI|CI、子目录继承、is_dir/坏 SD/坏 opts 拒）；attr_blob_get 回读逐字节一致。
 * 不带 main：由 test/test_assembly.c 的 main 调用（框架硬约定）。
 * ============================================================================ */
#include "stfs_api_assembly.h"
#include "stfs_mountable.h"
#include "meta.h"
#include <stdio.h>
#include <string.h>
#include <stddef.h>

static int cp_checks;
static int cp_fails;

#define CP_CHECK(cond, what)                                               \
    do {                                                                   \
        cp_checks++;                                                       \
        if (!(cond)) {                                                     \
            printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, (what));        \
            cp_fails++;                                                    \
        }                                                                  \
    } while (0)

static union {
    stfs_meta_context_t align8;
    uint8_t             raw[4u << 20];
} cp_ctx;

static stfs_status_t cp_ha_alloc(void *cookie, uint32_t count, uint32_t purpose,
                                 stfs_cluster_t *out_cluster)
{
    stfs_mnt_t *m = (stfs_mnt_t *)cookie;

    (void)purpose;
    if (m == NULL || out_cluster == NULL || count == 0u) { return STFS_ERR_INVALID_ARG; }
    if (m->alloc_next + (uint64_t)count > m->alloc_limit) { return STFS_ERR_NO_SPACE; }
    *out_cluster = (stfs_cluster_t)m->alloc_next;
    m->alloc_next += (uint64_t)count;
    return STFS_OK;
}

static stfs_status_t cp_ha_free(void *cookie, stfs_cluster_t cluster, uint32_t count)
{
    stfs_mnt_t *m = (stfs_mnt_t *)cookie;

    (void)cluster;
    if (m == NULL || count == 0u) { return STFS_ERR_INVALID_ARG; }
    m->free_calls += 1u;
    return STFS_OK;
}

static int64_t cp_ha_now(void *cookie)
{
    static int64_t tick = 1700000000000000000LL;

    (void)cookie;
    tick += 1000000LL;
    return tick;
}

static stfs_host_alloc_fns_t cp_hf;
static stfs_meta_handle_slot_t cp_slots[8];

static void cp_bounds(stfs_mnt_t *m)
{
    stfs_st_geometry_t geo;
    uint64_t clusters = 0u;
    uint64_t per_cluster = (uint64_t)(m->cluster_size / 512u);
    uint32_t i;

    memset(&geo, 0, sizeof(geo));
    geo.struct_size = (uint32_t)sizeof(geo);
    if (per_cluster == 0u ||
        stfs_st_geometry_default(m->sectors, m->cluster_size, &geo) != STFS_OK) {
        m->alloc_next = 1u;
        m->alloc_limit = 1u;
        return;
    }
    for (i = 0u; i < geo.segment_count; ++i) {
        clusters += (uint64_t)geo.segments[i].sectors / per_cluster;
    }
    m->alloc_next = 1u;
    m->alloc_limit = clusters;
}

static stfs_status_t cp_open(const stfs_api_v1_t *api, stfs_mnt_t *m, stfs_handle_t *out_vol)
{
    stfs_volume_open_options_t vo;
    stfs_volume_meta_mem_t mm;
    stfs_volume_info_t vi;
    stfs_handle_t vh = STFS_HANDLE_INVALID;
    stfs_status_t rc;

    (void)stfs_mnt_unmount(m);
    (void)memset(cp_ctx.raw, 0, sizeof(cp_ctx.raw));
    rc = stfs_mnt_format(m, "cprofile", 40u, 41u);
    if (rc != STFS_OK) { *out_vol = STFS_HANDLE_INVALID; return rc; }
    cp_bounds(m);
    m->free_calls = 0u;
    memset(&vo, 0, sizeof(vo));
    memset(&mm, 0, sizeof(mm));
    memset(&vi, 0, sizeof(vi));
    mm.struct_size = (uint32_t)sizeof(mm);
    mm.stage = m->stage;
    mm.stage_bytes = m->stage_bytes;
    mm.obj_scratch = m->obj_scratch;
    mm.obj_scratch_bytes = m->obj_scratch_bytes;
    vo.struct_size = (uint32_t)sizeof(vo);
    vo.device = "cprofile";
    vo.flags = (uint64_t)STFS_MOUNT_INIT_TABLES;
    vo.cluster_size = m->cluster_size;
    vo.meta_mem = &mm;
    memset(&cp_hf, 0, sizeof(cp_hf));
    cp_hf.struct_size = (uint32_t)sizeof(cp_hf);
    cp_hf.cookie = (void *)m;
    cp_hf.alloc_clusters = cp_ha_alloc;
    cp_hf.free_clusters = cp_ha_free;
    cp_hf.now_ns = cp_ha_now;
    vo.host_alloc = &cp_hf;
    vo.ctx_storage = (void *)cp_ctx.raw;
    vo.ctx_size = (uint32_t)sizeof(cp_ctx.raw);
    rc = api->volume_open(&vo, &vh, &vi);
    if (rc == STFS_OK) {
        (void)memset(cp_slots, 0, sizeof(cp_slots));
        stfs_meta_slots_attach((stfs_meta_context_t *)(void *)cp_ctx.raw, cp_slots, 8u);
    }
    *out_vol = vh;
    return rc;
}

int stfs_run_create_profile_tests(int *out_checks, int *out_fails)
{
    const stfs_api_v1_t *api = NULL;
    stfs_mnt_t m;
    stfs_handle_t vol = STFS_HANDLE_INVALID;
    stfs_attr_create_profile_t pr;
    stfs_file_open_options_t fo;
    stfs_file_attrs_v2_t a2;
    stfs_sd_assign_options_t so;
    stfs_handle_t fh = STFS_HANDLE_INVALID, dh = STFS_HANDLE_INVALID;
    stfs_handle_t sdfh = STFS_HANDLE_INVALID, sdgh = STFS_HANDLE_INVALID;
    stfs_handle_t sdd = STFS_HANDLE_INVALID, sdc = STFS_HANDLE_INVALID;
    stfs_handle_t sdb = STFS_HANDLE_INVALID;
    uint8_t ssd[64], sbuf[256], osid[28];
    uint32_t sblen = 0u, oo, dof, cnt;
    stfs_status_t rc;

    cp_checks = 0;
    cp_fails = 0;
    CP_CHECK(stfs_ea_main_bytes() <= (uint32_t)sizeof(cp_ctx.raw), "H-16: cp_ctx.raw >= stfs_ea_main_bytes()");
    rc = stfs_query_interface((uint16_t)STFS_ABI_MAJOR, (uint16_t)STFS_ABI_MINOR, &api);
    CP_CHECK(rc == STFS_OK && api != NULL, "公开面取表成功");
    if (api == NULL || api->create_profile_set == NULL || api->create_profile_get == NULL ||
        api->dir_create_ex == NULL || api->file_open == NULL || api->file_get_attr == NULL ||
        api->attr_sd_assign == NULL || api->attr_blob_get == NULL) {
        CP_CHECK(0, "v1.33.0 新成员在表里非 NULL");
        if (out_checks != NULL) { *out_checks = cp_checks; }
        if (out_fails != NULL) { *out_fails = cp_fails; }
        return cp_fails == 0 ? 0 : 1;
    }
    CP_CHECK(api->create_profile_set != NULL && api->create_profile_get != NULL &&
             api->dir_create_ex != NULL, "v1.33.0 新成员在表里非 NULL");
    memset(&m, 0, sizeof(m));
    rc = stfs_mnt_init(&m, STFS_MNT_DEFAULT_SECTORS, STFS_MNT_DEFAULT_CLUSTER,
                       (void *)cp_ctx.raw, (uint32_t)sizeof(cp_ctx.raw));
    CP_CHECK(rc == STFS_OK, "夹具初始化");
    if (rc != STFS_OK) { goto done_out; }
    rc = cp_open(api, &m, &vol);
    CP_CHECK(rc == STFS_OK && vol != STFS_HANDLE_INVALID, "挂载可挂载卷");
    if (rc != STFS_OK || vol == STFS_HANDLE_INVALID) { goto done_out; }

    /* ① 默认 profile + 参数校验 */
    memset(&pr, 0, sizeof(pr));
    rc = api->create_profile_get(vol, &pr);
    CP_CHECK(rc == STFS_OK && pr.umask == 0022u && pr.uid == 0u && pr.gid == 0u &&
             pr.special_bits == 0u && pr.flags == 0u, "默认 profile = 0022/0/0/0 flags=0");
    CP_CHECK(pr.struct_size == (uint32_t)sizeof(pr), "get 回填 struct_size");
    CP_CHECK(api->create_profile_get(vol, NULL) == STFS_ERR_INVALID_ARG, "get NULL ⇒ INVALID_ARG");
    memset(&pr, 0, sizeof(pr));
    pr.struct_size = (uint32_t)sizeof(pr);
    pr.umask = 01000u;
    CP_CHECK(api->create_profile_set(vol, &pr) == STFS_ERR_INVALID_ARG, "umask 越界 ⇒ INVALID_ARG");
    pr.umask = 0027u; pr.struct_size = 8u;
    CP_CHECK(api->create_profile_set(vol, &pr) == STFS_ERR_INVALID_ARG, "struct_size 不符 ⇒ INVALID_ARG");
    CP_CHECK(api->create_profile_set(vol, NULL) == STFS_ERR_INVALID_ARG, "set NULL ⇒ INVALID_ARG");

    /* ② profile：umask=0027 / uid=1000 / gid=2000 / HIDDEN */
    memset(&pr, 0, sizeof(pr));
    pr.struct_size = (uint32_t)sizeof(pr);
    pr.umask = 0027u; pr.uid = 1000u; pr.gid = 2000u;
    pr.special_bits = 0x0002u /* HIDDEN */;
    pr.flags = STFS_CREATE_PROFILE_SET;
    CP_CHECK(api->create_profile_set(vol, &pr) == STFS_OK, "设 profile");
    memset(&pr, 0, sizeof(pr));
    CP_CHECK(api->create_profile_get(vol, &pr) == STFS_OK && pr.umask == 0027u &&
             pr.uid == 1000u && pr.gid == 2000u && pr.flags == STFS_CREATE_PROFILE_SET,
             "profile 回读逐值一致");
    memset(&fo, 0, sizeof(fo));
    fo.struct_size = (uint32_t)sizeof(fo);
    fo.dir = vol; fo.component = "pf"; fo.flags = (uint64_t)STFS_FILE_FLAG_CREATE;
    rc = api->file_open(vol, &fo, &fh, NULL, NULL);
    CP_CHECK(rc == STFS_OK && fh != STFS_HANDLE_INVALID, "按 profile 建文件");
    if (rc == STFS_OK) {
        memset(&a2, 0, sizeof(a2));
        a2.v1.struct_size = (uint32_t)sizeof(a2);
        rc = api->file_get_attr(fh, 0u, &a2.v1);
        CP_CHECK(rc == STFS_OK && a2.posix_mode == 0640u && a2.uid == 1000u && a2.gid == 2000u,
                 "v2 属性：mode=0640 uid=1000 gid=2000");
        CP_CHECK(a2.special_bits == 0x0022u && (a2.v1.ntfs_attrs & 0x0002u) != 0u,
                 "v2 属性：special=HIDDEN|ARCHIVE（ntfs_attrs 同步）");
        (void)api->file_close(fh);
        fh = STFS_HANDLE_INVALID;
    }

    /* ③ 请求特殊位只并当次对象（TEMPORARY=0x100） */
    memset(&fo, 0, sizeof(fo));
    fo.struct_size = (uint32_t)sizeof(fo);
    fo.dir = vol; fo.component = "pt"; fo.flags = (uint64_t)STFS_FILE_FLAG_CREATE;
    fo.create_special_bits = 0x0100u;
    rc = api->file_open(vol, &fo, &fh, NULL, NULL);
    CP_CHECK(rc == STFS_OK, "带 create_special_bits 建文件");
    if (rc == STFS_OK) {
        memset(&a2, 0, sizeof(a2));
        a2.v1.struct_size = (uint32_t)sizeof(a2);
        rc = api->file_get_attr(fh, 0u, &a2.v1);
        CP_CHECK(rc == STFS_OK && a2.special_bits == 0x0122u,
                 "请求位并进 special：HIDDEN|TEMPORARY|ARCHIVE");
        (void)api->file_close(fh);
        fh = STFS_HANDLE_INVALID;
    }

    /* ④ dir_create_ex + 请求位 SYSTEM=0x4 */
    rc = api->dir_create_ex(vol, "pd", 0u, 0u, 0x0004u, &dh, NULL);
    CP_CHECK(rc == STFS_OK && dh != STFS_HANDLE_INVALID, "dir_create_ex 建目录");
    if (rc == STFS_OK) {
        memset(&a2, 0, sizeof(a2));
        a2.v1.struct_size = (uint32_t)sizeof(a2);
        rc = api->file_get_attr(dh, 0u, &a2.v1);
        CP_CHECK(rc == STFS_OK && a2.posix_mode == 0750u && a2.uid == 1000u && a2.gid == 2000u,
                 "目录 v2：mode=0750 uid/gid 继承 profile");
        CP_CHECK(a2.special_bits == 0x0006u && (a2.v1.ntfs_attrs & 0x0010u) != 0u,
                 "目录 special=HIDDEN|SYSTEM（DIRECTORY 位在）");
        (void)api->dir_close(vol, dh);
        dh = STFS_HANDLE_INVALID;
    }

    /* ⑤ 清除 profile ⇒ 默认 0644/0755、uid gid 0 */
    memset(&pr, 0, sizeof(pr));
    pr.struct_size = (uint32_t)sizeof(pr);
    CP_CHECK(api->create_profile_set(vol, &pr) == STFS_OK, "flags=0 清除 profile");
    memset(&pr, 0, sizeof(pr));
    CP_CHECK(api->create_profile_get(vol, &pr) == STFS_OK && pr.umask == 0022u && pr.flags == 0u,
             "清除后回默认 0022");
    rc = api->dir_create_ex(vol, "pd2", 0u, 0u, 0u, &dh, NULL);
    CP_CHECK(rc == STFS_OK, "默认 profile dir_create_ex");
    if (rc == STFS_OK) {
        memset(&a2, 0, sizeof(a2));
        a2.v1.struct_size = (uint32_t)sizeof(a2);
        rc = api->file_get_attr(dh, 0u, &a2.v1);
        CP_CHECK(rc == STFS_OK && a2.posix_mode == 0755u && a2.uid == 0u && a2.gid == 0u,
                 "默认目录 0755/0/0");
        (void)api->dir_close(vol, dh);
        dh = STFS_HANDLE_INVALID;
    }
    /* ⑥ v1.34.0 F+：attr_sd_assign（显式 SD / 默认模板 / 父继承 / 负对照） */
    {
        static const uint8_t sid_tail[20] = { 21u,0u,0u,0u, 1u,0u,0u,0u, 2u,0u,0u,0u, 3u,0u,0u,0u, 0xE8u,0x03u,0u,0u };
        static const uint8_t sid_head[8] = { 1u,5u, 0u,0u,0u,0u,0u,5u };
        memcpy(osid, sid_head, 8u);
        memcpy(osid + 8u, sid_tail, 20u);
        memset(ssd, 0, sizeof(ssd));
        ssd[0] = 1u; ssd[2] = 0x04u; ssd[3] = 0x80u;
        ssd[4] = 20u; memcpy(ssd + 20u, osid, 28u);
        ssd[16] = 48u; ssd[48] = 2u; ssd[50] = 8u;
        sblen = 56u;
        /* 建文件 sdf → 显式 SD 原样存 */
        memset(&fo, 0, sizeof(fo)); fo.struct_size = (uint32_t)sizeof(fo);
        fo.dir = vol; fo.component = "sdf"; fo.flags = (uint64_t)STFS_FILE_FLAG_CREATE;
        CP_CHECK(api->file_open(vol, &fo, &sdfh, NULL, NULL) == STFS_OK, "sd：建文件 sdf");
        memset(&so, 0, sizeof(so));
        so.struct_size = (uint32_t)sizeof(so);
        so.is_dir = 0u;
        so.explicit_sd = ssd; so.explicit_sd_bytes = sblen;
        so.parent = vol;
        CP_CHECK(api->attr_sd_assign(sdfh, &so) == STFS_OK, "sd：显式 SD 指派");
        memset(&a2, 0, sizeof(a2)); a2.v1.struct_size = (uint32_t)sizeof(a2);
        CP_CHECK(api->file_get_attr(sdfh, 0u, &a2.v1) == STFS_OK && a2.sd_cluster != 0u &&
                 a2.sd_bytes == sblen, "sd：v2 记录带 SD 引用");
        memset(sbuf, 0, sizeof(sbuf)); sblen = 0u;
        CP_CHECK(api->attr_blob_get(sdfh, STFS_ATTR_BLOB_SD, sbuf, (uint32_t)sizeof(sbuf), &sblen) == STFS_OK &&
                 sblen == 56u && memcmp(sbuf, ssd, 56u) == 0, "sd：显式 SD 原字节回读");
        (void)api->file_close(sdfh); sdfh = STFS_HANDLE_INVALID;
        /* 无显式 SD：默认模板（调用者 owner SID；根无 SD） */
        memset(&fo, 0, sizeof(fo)); fo.struct_size = (uint32_t)sizeof(fo);
        fo.dir = vol; fo.component = "sdg"; fo.flags = (uint64_t)STFS_FILE_FLAG_CREATE;
        CP_CHECK(api->file_open(vol, &fo, &sdgh, NULL, NULL) == STFS_OK, "sd：建文件 sdg");
        memset(&so, 0, sizeof(so));
        so.struct_size = (uint32_t)sizeof(so);
        so.is_dir = 0u; so.owner_sid = osid; so.owner_sid_bytes = 28u; so.parent = vol;
        CP_CHECK(api->attr_sd_assign(sdgh, &so) == STFS_OK, "sd：无显式 SD ⇒ 生成默认模板");
        memset(sbuf, 0, sizeof(sbuf)); sblen = 0u;
        CP_CHECK(api->attr_blob_get(sdgh, STFS_ATTR_BLOB_SD, sbuf, (uint32_t)sizeof(sbuf), &sblen) == STFS_OK && sblen > 20u,
                 "sd：生成 SD 落盘可读");
        oo = (uint32_t)sbuf[4] | ((uint32_t)sbuf[5] << 8) | ((uint32_t)sbuf[6] << 16) | ((uint32_t)sbuf[7] << 24);
        dof = (uint32_t)sbuf[16] | ((uint32_t)sbuf[17] << 8) | ((uint32_t)sbuf[18] << 16) | ((uint32_t)sbuf[19] << 24);
        cnt = (uint32_t)sbuf[dof + 4u] | ((uint32_t)sbuf[dof + 5u] << 8);
        CP_CHECK(oo > 0u && memcmp(sbuf + oo, osid, 28u) == 0, "sd：生成 SD owner=调用者 SID");
        CP_CHECK(cnt == 4u && sbuf[dof + 9u] == 0u, "sd：模板 4 ACE 且文件 flags=0");
        /* is_dir 不符/坏 SD/坏 opts 拒 */
        so.is_dir = 1u;
        CP_CHECK(api->attr_sd_assign(sdgh, &so) == STFS_ERR_INVALID_ARG, "sd：is_dir 与句柄不符拒");
        so.is_dir = 0u;
        CP_CHECK(api->attr_sd_assign(sdgh, NULL) == STFS_ERR_INVALID_ARG, "sd：opts NULL 拒");
        so.struct_size = 8u;
        CP_CHECK(api->attr_sd_assign(sdgh, &so) == STFS_ERR_INVALID_ARG, "sd：opts 尺寸不符拒");
        so.struct_size = (uint32_t)sizeof(so);
        /* 目录模板（OI|CI）→ 子目录继承保留 OI|CI */
        CP_CHECK(api->dir_create_ex(vol, "sdd", 0u, 0u, 0u, &sdd, NULL) == STFS_OK, "sd：建目录 sdd");
        memset(&so, 0, sizeof(so));
        so.struct_size = (uint32_t)sizeof(so);
        so.is_dir = 1u; so.owner_sid = osid; so.owner_sid_bytes = 28u; so.parent = vol;
        CP_CHECK(api->attr_sd_assign(sdd, &so) == STFS_OK, "sd：目录默认 SD 生成");
        memset(sbuf, 0, sizeof(sbuf)); sblen = 0u;
        CP_CHECK(api->attr_blob_get(sdd, STFS_ATTR_BLOB_SD, sbuf, (uint32_t)sizeof(sbuf), &sblen) == STFS_OK, "sd：读 sdd SD");
        dof = (uint32_t)sbuf[16] | ((uint32_t)sbuf[17] << 8) | ((uint32_t)sbuf[18] << 16) | ((uint32_t)sbuf[19] << 24);
        cnt = (uint32_t)sbuf[dof + 4u] | ((uint32_t)sbuf[dof + 5u] << 8);
        CP_CHECK(cnt == 4u && sbuf[dof + 9u] == 0x03u, "sd：目录模板 ACE 带 OI|CI");
        CP_CHECK(api->dir_create_ex(sdd, "sdc", 0u, 0u, 0u, &sdc, NULL) == STFS_OK, "sd：建子目录 sdc");
        memset(&so, 0, sizeof(so));
        so.struct_size = (uint32_t)sizeof(so);
        so.is_dir = 1u; so.parent = sdd;
        CP_CHECK(api->attr_sd_assign(sdc, &so) == STFS_OK, "sd：子目录继承父 SD");
        memset(sbuf, 0, sizeof(sbuf)); sblen = 0u;
        CP_CHECK(api->attr_blob_get(sdc, STFS_ATTR_BLOB_SD, sbuf, (uint32_t)sizeof(sbuf), &sblen) == STFS_OK, "sd：读 sdc SD");
        dof = (uint32_t)sbuf[16] | ((uint32_t)sbuf[17] << 8) | ((uint32_t)sbuf[18] << 16) | ((uint32_t)sbuf[19] << 24);
        cnt = (uint32_t)sbuf[dof + 4u] | ((uint32_t)sbuf[dof + 5u] << 8);
        oo = (uint32_t)sbuf[4] | ((uint32_t)sbuf[5] << 8) | ((uint32_t)sbuf[6] << 16) | ((uint32_t)sbuf[7] << 24);
        CP_CHECK(cnt == 4u && sbuf[dof + 9u] == 0x03u, "sd：sdc 继承 4 ACE 且保留 OI|CI");
        CP_CHECK(oo > 0u && memcmp(sbuf + oo, osid, 28u) == 0, "sd：sdc owner 回退父 owner");
        /* 坏显式 SD 拒且不落 SD */
        memset(&fo, 0, sizeof(fo)); fo.struct_size = (uint32_t)sizeof(fo);
        fo.dir = vol; fo.component = "sdb"; fo.flags = (uint64_t)STFS_FILE_FLAG_CREATE;
        CP_CHECK(api->file_open(vol, &fo, &sdb, NULL, NULL) == STFS_OK, "sd：建文件 sdb");
        memset(ssd, 0, sizeof(ssd)); ssd[0] = 9u;
        memset(&so, 0, sizeof(so));
        so.struct_size = (uint32_t)sizeof(so);
        so.explicit_sd = ssd; so.explicit_sd_bytes = 32u; so.parent = vol;
        CP_CHECK(api->attr_sd_assign(sdb, &so) == STFS_ERR_INVALID_ARG, "sd：坏显式 SD ⇒ INVALID_ARG");
        sblen = 99u;
        CP_CHECK(api->attr_blob_get(sdb, STFS_ATTR_BLOB_SD, sbuf, (uint32_t)sizeof(sbuf), &sblen) == STFS_ERR_NOT_FOUND,
                 "sd：坏 SD 不落 blob（对象不变）");
        (void)api->file_close(sdgh); sdgh = STFS_HANDLE_INVALID;
        (void)api->dir_close(vol, sdc); sdc = STFS_HANDLE_INVALID;
        (void)api->dir_close(vol, sdd); sdd = STFS_HANDLE_INVALID;
        (void)api->file_close(sdb); sdb = STFS_HANDLE_INVALID;
    }
    (void)api->volume_close(vol);
    vol = STFS_HANDLE_INVALID;
    (void)stfs_mnt_unmount(&m);

done_out:
    if (out_checks != NULL) { *out_checks = cp_checks; }
    if (out_fails != NULL) { *out_fails = cp_fails; }
    return cp_fails == 0 ? 0 : 1;
}

/*
 * storage_smart.c — S.M.A.R.T. 采集归一化与设备健康（开发包 30 交付物）
 * ============================================================================
 * 归属：开发包 `30-存储抽象层`（对应交付物 storage_smart.c）。
 *
 * 分工：**平台相关部分留给宿主**（ATA PASS THROUGH / SG_IO / 厂商接口都属 OS 胶水，
 * 与包 20 把 Windows/POSIX/UEFI 调用放在平台文件里是同一分工）——
 * 本层只做三件事：
 *   1. **归一化**：把厂商属性映射为统一语义（`reallocated` / `pending` /
 *      `uncorrectable` / `health_percent` / 温度 / 通电时长），
 *      **不把厂商属性 ID 暴露给上层**（开发包 30 常见坑 5）；
 *   2. **恶化判定**：按策略阈值判定 `degraded`，并在**状态跃迁**时上报
 *      迁移事件（不是每次采集都报——那会造成事件风暴）；
 *   3. **如实回报不可用**：无 S.M.A.R.T. 的宿主返回 OK + `smart_available = 0`，
 *      而不是报错（AC-30.7）。
 *
 * 为什么"按 ID 映射"必须能被宿主覆盖：ATA 属性 ID 只是**事实上的惯例**，
 * 不同厂商把同一语义放在不同 ID 上。宿主能用 `sem` 直接声明语义；
 * 只有 `sem == UNKNOWN` 时，本层才退回惯例表。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "storage.h"

/* ATA 惯例属性 ID（仅在宿主未声明语义时使用）。 */
#define ST_SMART_ATTR_REALLOCATED_SECTOR_CT  5u   /* Reallocated_Sector_Ct */
#define ST_SMART_ATTR_POWER_ON_HOURS         9u   /* Power_On_Hours */
#define ST_SMART_ATTR_REPORTED_UNCORRECT     187u /* Reported_Uncorrect */
#define ST_SMART_ATTR_TEMPERATURE            194u /* Temperature_Celsius */
#define ST_SMART_ATTR_CURRENT_PENDING_SECTOR 197u /* Current_Pending_Sector */
#define ST_SMART_ATTR_OFFLINE_UNCORRECTABLE  198u /* Offline_Uncorrectable */

/** 一次采集最多接受的属性条数（定长栈缓冲，零分配）。 */
#define ST_SMART_MAX_ATTRS 16u

static uint32_t st_smart_sem_of(const stfs_st_smart_attr_t *attr)
{
    if (attr->sem != (uint32_t)STFS_ST_SMART_SEM_UNKNOWN) {
        return attr->sem;
    }
    switch (attr->id) {
    case ST_SMART_ATTR_REALLOCATED_SECTOR_CT:
        return (uint32_t)STFS_ST_SMART_SEM_REALLOCATED_SECTORS;
    case ST_SMART_ATTR_CURRENT_PENDING_SECTOR:
        return (uint32_t)STFS_ST_SMART_SEM_PENDING_SECTORS;
    case ST_SMART_ATTR_REPORTED_UNCORRECT:
    case ST_SMART_ATTR_OFFLINE_UNCORRECTABLE:
        return (uint32_t)STFS_ST_SMART_SEM_UNCORRECTABLE_SECTORS;
    case ST_SMART_ATTR_POWER_ON_HOURS:
        return (uint32_t)STFS_ST_SMART_SEM_POWER_ON_HOURS;
    case ST_SMART_ATTR_TEMPERATURE:
        return (uint32_t)STFS_ST_SMART_SEM_TEMPERATURE_CELSIUS;
    default:
        return (uint32_t)STFS_ST_SMART_SEM_UNKNOWN;
    }
}

stfs_status_t stfs_st_smart_normalize(const stfs_st_smart_attr_t *attrs,
                                      uint32_t count,
                                      stfs_st_smart_state_t *out)
{
    uint32_t i;

    if (out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (attrs == NULL && count != 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    memset(out, 0, sizeof(*out));
    out->attr_count = count;
    for (i = 0; i < count; i++) {
        uint32_t sem = st_smart_sem_of(&attrs[i]);
        uint64_t raw = attrs[i].raw;

        switch (sem) {
        case (uint32_t)STFS_ST_SMART_SEM_REALLOCATED_SECTORS:
            out->reallocated_sectors = raw;
            break;
        case (uint32_t)STFS_ST_SMART_SEM_PENDING_SECTORS:
            out->pending_sectors = raw;
            break;
        case (uint32_t)STFS_ST_SMART_SEM_UNCORRECTABLE_SECTORS:
            /*
             * 187（Reported_Uncorrect）与 198（Offline_Uncorrectable）语义重叠：
             * 两条都映射到同一归一化字段，取**较大者**避免把同一批扇区数两遍。
             */
            if (raw > out->uncorrectable_sectors) {
                out->uncorrectable_sectors = raw;
            }
            break;
        case (uint32_t)STFS_ST_SMART_SEM_HEALTH_PERCENT:
            if (raw <= 100u) {
                out->health_percent = (uint32_t)raw;
            } else if (raw <= 0xFFFFu) {
                /* 有些厂商给 0..255 的规格化值（100 = 健康）：只在 >100 时按 255 折算。 */
                out->health_percent = (uint32_t)((raw * 100u) / 255u);
            }
            break;
        case (uint32_t)STFS_ST_SMART_SEM_POWER_ON_HOURS:
            out->power_on_hours = raw;
            break;
        case (uint32_t)STFS_ST_SMART_SEM_TEMPERATURE_CELSIUS:
            if (raw <= 1000u) {
                out->temperature_celsius = (uint32_t)raw;
            }
            break;
        default:
            break; /* 未知语义：忽略（能力/属性向前兼容的基础） */
        }
    }
    out->available = 1u;
    return STFS_OK;
}

static void st_smart_effective_policy(const stfs_st_context_t *ctx,
                                      const stfs_st_smart_policy_t *policy,
                                      stfs_st_smart_policy_t *out)
{
    *out = (policy != NULL) ? *policy : ctx->policy;
    if (out->reallocated_threshold == 0u) {
        out->reallocated_threshold = STFS_ST_SMART_DEFAULT_REALLOCATED_THRESHOLD;
    }
    if (out->pending_threshold == 0u) {
        out->pending_threshold = STFS_ST_SMART_DEFAULT_PENDING_THRESHOLD;
    }
    if (out->uncorrectable_threshold == 0u) {
        out->uncorrectable_threshold = STFS_ST_SMART_DEFAULT_UNCORRECTABLE_THRESHOLD;
    }
    if (out->poll_interval_ms == 0u) {
        out->poll_interval_ms = STFS_ST_SMART_DEFAULT_POLL_INTERVAL_MS;
    }
    out->struct_size = (uint32_t)sizeof(*out);
}

static void st_smart_eval_degraded(stfs_st_smart_state_t *state,
                                   const stfs_st_smart_policy_t *policy)
{
    if (state->reallocated_sectors >= (uint64_t)policy->reallocated_threshold ||
        state->pending_sectors >= (uint64_t)policy->pending_threshold ||
        state->uncorrectable_sectors >= (uint64_t)policy->uncorrectable_threshold) {
        state->degraded = 1u;
    } else {
        state->degraded = 0u;
    }
}

static void st_fill_health(const stfs_st_smart_state_t *state, stfs_device_health_t *out)
{
    memset(out, 0, sizeof(*out));
    out->struct_size = (uint32_t)sizeof(*out);
    out->smart_available = state->available;
    out->health_percent = state->health_percent;
    out->degraded = state->degraded;
    out->reallocated_sectors = state->reallocated_sectors;
    out->pending_sectors = state->pending_sectors;
    out->uncorrectable_sectors = state->uncorrectable_sectors;
    out->migrations_triggered = state->migrations_triggered;
}

stfs_status_t stfs_st_smart_poll(stfs_handle_t handle,
                                 const stfs_st_smart_policy_t *policy,
                                 stfs_device_health_t *out)
{
    stfs_st_context_t *ctx = stfs_st_ctx_of(handle);
    stfs_st_smart_policy_t eff;
    stfs_st_smart_attr_t attrs[ST_SMART_MAX_ATTRS];
    stfs_st_smart_state_t state;
    uint32_t count = 0;
    stfs_status_t rc;

    if (ctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    if (out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (out->struct_size != 0u && out->struct_size < sizeof(stfs_device_health_t)) {
        return STFS_ERR_STRUCT_SIZE_INVALID;
    }
    if (policy != NULL && policy->struct_size != 0u &&
        policy->struct_size < sizeof(stfs_st_smart_policy_t)) {
        return STFS_ERR_STRUCT_SIZE_INVALID;
    }
    st_smart_effective_policy(ctx, policy, &eff);

    if (ctx->host.smart_read == NULL) {
        /*
         * 无 S.M.A.R.T. 的宿主（虚拟设备、部分 UEFI 环境）：**不报错**，
         * 如实回报 smart_available = 0（AC-30.7）。
         */
        stfs_st_smart_state_t empty;
        memset(&empty, 0, sizeof(empty));
        empty.migrations_triggered = ctx->smart.migrations_triggered;
        ctx->smart = empty;
        st_fill_health(&ctx->smart, out);
        return STFS_OK;
    }

    memset(attrs, 0, sizeof(attrs));
    memset(&state, 0, sizeof(state));
    rc = ctx->host.smart_read(ctx->host.cookie, attrs, ST_SMART_MAX_ATTRS, &count);
    if (rc == STFS_ERR_NOT_SUPPORTED) {
        stfs_st_smart_state_t empty;
        memset(&empty, 0, sizeof(empty));
        empty.migrations_triggered = ctx->smart.migrations_triggered;
        ctx->smart = empty;
        st_fill_health(&ctx->smart, out);
        return STFS_OK;
    }
    if (rc != STFS_OK) {
        return rc;
    }
    if (count > ST_SMART_MAX_ATTRS) {
        count = ST_SMART_MAX_ATTRS;
    }
    rc = stfs_st_smart_normalize(attrs, count, &state);
    if (rc != STFS_OK) {
        return rc;
    }
    state.migrations_triggered = ctx->smart.migrations_triggered;
    st_smart_eval_degraded(&state, &eff);

    if (state.degraded != 0u && ctx->smart_degraded_reported == 0u) {
        /*
         * 恶化超阈值 → 触发数据迁移，并**登记事件**（不是静默干活）。
         *
         * 位置未知（S.M.A.R.T. 只给计数、不给 LBA），因此事件主体按
         * 10-公共约定 §6 的 DEFERRED_EVENT 行表达为 (a = 0, b = 0)：
         * "受影响位置未定，由排空方决定迁移范围"。
         * 只在**状态跃迁**（未恶化 → 恶化）时登记一次，避免事件风暴。
         */
        stfs_subject_t subject;
        uint32_t notified = 0;
        stfs_status_t nrc;

        memset(&subject, 0, sizeof(subject));
        subject.kind = (uint32_t)STFS_SUBJECT_DEFERRED_EVENT;
        subject.a = 0;
        subject.b = 0;
        nrc = stfs_st_notify_event(ctx, (uint32_t)STFS_EVENT_BAD_SECTOR_MIGRATION_PENDING,
                                   &subject, 0u, 0u, &notified);
        if (notified != 0u) {
            state.migrations_triggered = ctx->smart.migrations_triggered + 1u;
            ctx->smart_degraded_reported = 1u;
        }
        /* 无宿主回调时保持 degraded 可见、migrations_triggered 不虚增（诚实计数）。 */
        (void)nrc;
    } else if (state.degraded == 0u) {
        ctx->smart_degraded_reported = 0u;
    }

    ctx->smart = state;
    ctx->policy = eff;
    st_fill_health(&ctx->smart, out);
    return STFS_OK;
}

stfs_status_t stfs_st_device_health(stfs_handle_t handle, stfs_device_health_t *out)
{
    stfs_st_context_t *ctx = stfs_st_ctx_of(handle);

    if (ctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    if (out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (out->struct_size != 0u && out->struct_size < sizeof(stfs_device_health_t)) {
        return STFS_ERR_STRUCT_SIZE_INVALID;
    }
    st_fill_health(&ctx->smart, out);
    return STFS_OK;
}

stfs_status_t stfs_st_impl_caps(uint64_t *out_caps)
{
    if (out_caps == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    /*
     * 只声明本包**真正实现**的能力位（多报一位就是谎报，少报一位就是假绿）：
     *   · 坏道位图 / 设备健康 / 完整性校验：本层实现且有 AC；
     *   · **STFS_CAP_DISCARD**：S2 的 discard 引擎在本层实现完整（四入口 + 提交后丢弃 +
     *     元数据区保护，见 `30/test/test_discard_s2.c` 113 项）。设备不支持时**降级为空操作**
     *     并按 `noop_reason` 如实回报 —— 那是"设备没这个能力"，不是"实现没这个能力"，
     *     故本实现位**应当置位**（`stfs.h:387`：「实现支持 TRIM/discard」；卷属性里不设对应位）。
     *   · **不含 STFS_CAP_NAND_CACHE**：混合加速**禁止**（设计裁定 2026-11-11，AC-30.9），
     *     本层只留恒不可用的探测桩；这不是"二期再做"。
     */
    *out_caps = STFS_CAP_BAD_SECTOR_BITMAP | STFS_CAP_DEVICE_HEALTH_MONITOR |
                STFS_CAP_INTEGRITY_CHECKSUMS | STFS_CAP_DISCARD;
    return STFS_OK;
}

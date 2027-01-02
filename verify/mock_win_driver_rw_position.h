/* Translation-only mock: actual production Read/Write are extracted, core storage is stubbed.
 * This checks Windows offsets, not filesystem/VM acceptance or concurrent IRP scheduling. */
/* 类型层（WDK 标量 / 状态码 / Interlocked / 产品 STFS_WIN_FCB）统一在
 * verify/mock_win_types.h —— 以前这里手抄了一份 5 字段的 FCB 抄本；产品给 FCB 加
 * declared_size/declared_set/can_write_meta 之后抄本掉队，切片编译失败（2026-12-14
 * gate-sweep 的 rw_position 红门）。现在 FCB 只有一处定义，加字段只改那一处。 */
#include "mock_win_types.h"
typedef struct { ULONG Flags; LARGE_INTEGER CurrentByteOffset; STFS_WIN_FCB *FsContext; void *FsContext2; SECTION_OBJECT_POINTERS *SectionObjectPointer; void *PrivateCacheMap; } FILE_OBJECT,*PFILE_OBJECT;
typedef struct { PFILE_OBJECT FileObject; union { struct { ULONG Length; LARGE_INTEGER ByteOffset; } Read,Write; } Parameters; } IO_STACK_LOCATION,*PIO_STACK_LOCATION;
typedef struct { IO_STACK_LOCATION sp; ULONG Flags; void *MdlAddress; void *UserBuffer; struct { void *SystemBuffer; } AssociatedIrp; struct { ULONG_PTR Information; } IoStatus; } IRP,*PIRP;
/* ★B5：驱动不再直连包内 stfs_meta_file_*，改走公开 API 表 `d->api->file_read(...)`。
 *   mock 必须与真 STFS_WIN_DEV 同源；B5 加了 api/ktbl/slots —— 这里只镜像切片引用到的 api。 */
typedef struct { int opened,lib_lock; uint64_t vol,io_reads,io_writes; const stfs_api_v1_t *api; } STFS_WIN_DEV;
typedef struct { STFS_WIN_DEV *DeviceExtension; } DEVICE_OBJECT,*PDEVICE_OBJECT;
/* 件185 起，写/建路径在进库之前调 StfsWinLazyWire（首次写前懒接线日志）。
 * rw_position 切片只抽 Read/Write，不含该函数定义 ⇒ 这里给一个恒成功的替身：
 * 本套判的是 Windows 偏移语义，不断言日志接线（那由 io/pnp 套与件181..188 的验收覆盖）。 */
static NTSTATUS StfsWinLazyWire(STFS_WIN_DEV *d){(void)d;return STATUS_SUCCESS;}
/* ★件212c：READ/WRITE 改为共用 StfsWinResolveOffset，并落了 Off*_n / DiagGenStamp 诊断。
 *   mock 必须**同步同语义**（不能随便 return 0，否则“偏移哨兵”断言会假绿）。 */
/* 2026-12-01（238f77a 引入）：READ 路径新增两处 diag 落点，切片单独编译需要它们。
 * 注意生产代码 :17102 用的是 StfsWinDiagFlushKey，而 :17108/:17110 用了 StfsWinDiagFlush ——
 * 两者都要在夹具里存在；这里补的是后者，不改生产代码（夹具跟随生产，不是生产迁就夹具）。
 * ★2026-12-14：InterlockedIncrement / InterlockedCompareExchange / InterlockedExchange
 *   原来这里是三条**宏替身**（CompareExchange 恒返回 v ⇒ 任何依赖"旧值"的判据都会假绿），
 *   已换成 mock_win_types.h 里的同 WDK 语义实现。 */
#define MOCK_RW_INTERLOCKS_FROM_TYPES_H 1
static volatile LONG g_rd_off_zero_n;
static volatile LONG g_rd_last_len;
static void StfsWinDiagFlush(const wchar_t *k, ULONG v) { (void)k; (void)v; }
/* ★2026-12-03：WRITE 撞 -90 的"墙前自救"块（2026-12-02 落地）在切片里引用了三个函数外符号。
 *   夹具纪律是"夹具跟随生产"（见文件头），所以这里补替身，**不改生产代码**。
 *   默认值与生产一致：`g_stfs_rw_autocp = 0` ⇒ 该分支根本不会进（回收只在显式开启时发生）。
 *   回收替身返回 NOT_SUPPORTED：本套判的是 Windows 偏移语义，不断言日志回收（那由 50 的用例与门禁覆盖）。
 */
static volatile LONG g_stfs_rw_autocp;      /* 默认 0 = 与生产默认档一致 */
/* 2026-12-14：`g_jr_retry_ok_n` 的替身**删掉**了 —— 生产侧现在只在 stfs_win.c:3273
 *   定义、切片里的 -90 自救块不再引用它（grep 全文件只有定义那一处）。夹具跟随生产：
 *   留一个没人引用的替身会被 -Werror 判成 unused-variable（与生产里"死变量"同一条纪律）。 */
static stfs_status_t StfsWinReclaimJournal(STFS_WIN_DEV *d) {
    (void)d;
    return STFS_ERR_NOT_SUPPORTED;
}
static volatile LONG g_off_minus1_n, g_off_minus2_n, g_off_invalid_n;
static volatile LONG g_diag_gen __attribute__((unused));   /* 切片里只被 DiagGenStamp 引用（no-op 后未用） */
/* 2026-12-14：`g_rd_enter_n` 的替身同样删掉 —— 生产侧只剩定义（stfs_win.c:3267），
 *   切片不再引用它；夹具不为"生产里的死变量"保留替身（同 `g_jr_retry_ok_n`）。 */
/* ★件226：READ 布防快照（切片引用到 g_rd_arm / StfsWinRdArmExit / StfsWinDiagReadDword）。
 *   arm 关闭（令牌恒 0）⇒ 快照只写入不落键，对偏移断言无影响。 */
typedef struct { volatile LONG armed; ULONG raw_off_lo, off_lo, want, fo_sync, is_dir, mdl, lib_rc, exit_at, exit_rc; } STFS_WIN_RD_ARM;
static STFS_WIN_RD_ARM g_rd_arm;
static ULONG StfsWinDiagReadDword(const wchar_t *name, ULONG def){(void)name;return def;}
static void StfsWinRdArmExit(NTSTATUS st, ULONG at){(void)st;(void)at;g_rd_arm.armed=0;}
static void StfsWinDiagFlushKey(const wchar_t *k,ULONG v){(void)k;(void)v;}
/* ★task-214：Read/Write 新增的产品助手替身。本切片只测 Windows 偏移/文件指针语义，
 *   mmap/Cc 与写合并开关默认关（生产默认 0），因此这些替身按“不走 Cc/wcoal”的语义实现；
 *   只让编译后的生产函数能按原样进入直读/直写路径。 */
static ULONG StfsWinPagingNeedsDefer(ULONG is_paging, ULONG irql){(void)is_paging;(void)irql;return 0u;}
static int StfsWinUseCcOn(void){return 0;}
static int StfsWinVolLive(STFS_WIN_DEV *d){return (d != NULL && d->opened != 0) ? 1 : 0;}
static ULONG StfsWinBufForm(ULONG has_mdl, ULONG has_system, ULONG has_user){if(has_mdl!=0u)return 1u;if(has_system!=0u)return 2u;if(has_user!=0u)return 3u;return 0u;}
static NTSTATUS StfsWinBufFormStatus(ULONG form){return (form==1u||form==2u)?STATUS_SUCCESS:((NTSTATUS)0xC00000E8L);}
static NTSTATUS StfsWinNoBufferStatus(void){return (NTSTATUS)0xC00000E8L;}
static NTSTATUS StfsWinBufSpanCheck(ULONG want, ULONG mdl_bytes, ULONG has_mdl){(void)want;(void)has_mdl;(void)mdl_bytes;return STATUS_SUCCESS;}
static ULONG MmGetMdlByteCount(void *mdl){(void)mdl;return 0xFFFFFFFFu;}
static ULONG StfsWinWcoalDrainOverlap(STFS_WIN_DEV *d, stfs_handle_t h, uint64_t off, ULONG len){(void)d;(void)h;(void)off;(void)len;return 0u;}
static ULONG StfsWinWcoalOffer(STFS_WIN_DEV *d, PIRP Irp, STFS_WIN_FCB *f, uint64_t off, ULONG len, const uint8_t *src){(void)d;(void)Irp;(void)f;(void)off;(void)len;(void)src;return 0u;}
static STFS_WIN_SFCB *StfsWinSfcbOf(PFILE_OBJECT fo){(void)fo;return NULL;}
static ULONG StfsWinCcReadEligible(ULONG use_cc, ULONG has_sop, ULONG is_paging, ULONG nocache, ULONG is_dir, ULONG declared_set, ULONG irql_passive, ULONG handle_ok, ULONG cc_dead){(void)use_cc;(void)has_sop;(void)is_paging;(void)nocache;(void)is_dir;(void)declared_set;(void)irql_passive;(void)handle_ok;(void)cc_dead;return 0u;}
static ULONG StfsWinCcCopyRead(PFILE_OBJECT fo, STFS_WIN_FCB *f, STFS_WIN_SFCB *sf, uint64_t off, ULONG want, PVOID va, NTSTATUS *out_st, ULONG *out_got){(void)fo;(void)f;(void)sf;(void)off;(void)want;(void)va;if(out_st!=NULL)*out_st=STATUS_SUCCESS;if(out_got!=NULL)*out_got=0u;return 0u;}
static BOOLEAN StfsWinCcPurge(PFILE_OBJECT fo, uint64_t off, ULONG len, ULONG whole){(void)fo;(void)off;(void)len;(void)whole;return TRUE;}
static void StfsWinCcAfterSize(PFILE_OBJECT fo, STFS_WIN_FCB *f){(void)fo;(void)f;}
static uint64_t StfsWinFcbReportedSize(const STFS_WIN_FCB *f){return (f != NULL) ? f->size : 0ull;}
static void StfsWinMmapNoteLockBusy(void){(void)0;}
static NTSTATUS StfsWinPagingDeferKind(PDEVICE_OBJECT Dev, PIRP Irp, ULONG is_write){(void)Dev;(void)Irp;(void)is_write;return STATUS_SUCCESS;}
static NTSTATUS StfsWinResolveOffset(PIO_STACK_LOCATION sp,LONGLONG raw,ULONG len,uint64_t *out)
{
 LONGLONG pos=raw;
 if(out==NULL)return STATUS_INVALID_PARAMETER;
 if(pos==-1ll){pos=0;InterlockedIncrement(&g_off_minus1_n);}
 else if(pos==-2ll){
  InterlockedIncrement(&g_off_minus2_n);
  if(sp==NULL||sp->FileObject==NULL||(sp->FileObject->Flags&FO_SYNCHRONOUS_IO)==0u){
   InterlockedIncrement(&g_off_invalid_n);return STATUS_INVALID_PARAMETER;}
  pos=sp->FileObject->CurrentByteOffset.QuadPart;
  if(pos<0ll){InterlockedIncrement(&g_off_invalid_n);return STATUS_INVALID_PARAMETER;}
 }
 else if(pos<0ll){InterlockedIncrement(&g_off_invalid_n);return STATUS_INVALID_PARAMETER;}
 if((uint64_t)pos>0x7FFFFFFFFFFFFFFFull-(uint64_t)len)return STATUS_INVALID_PARAMETER;
 *out=(uint64_t)pos;return STATUS_SUCCESS;
}
static unsigned char disk[16384];
static uint64_t disk_size,last_read,last_write;
static int injected,depth,bad_lock;
static unsigned calls;
static void ExAcquireResourceExclusiveLite(int *p,int wait){(void)p;(void)wait;if(depth++)bad_lock++;}
static void ExReleaseResourceLite(int *p){(void)p;if(--depth)bad_lock++;}
static PIO_STACK_LOCATION IoGetCurrentIrpStackLocation(PIRP i){return &i->sp;}
static STFS_WIN_FCB *StfsWinFcbOf(PFILE_OBJECT f){return f->FsContext;}
static void StfsWinFnMark(unsigned v){(void)v;}
#define StfsWinDiag(n,v) ((void)(v))
static void *MmGetSystemAddressForMdlSafe(void *p,int pri){(void)pri;return p;}
static NTSTATUS StfsWinComplete(PIRP i,NTSTATUS s,ULONG_PTR n){i->IoStatus.Information=n;return s;}
static NTSTATUS StfsWinStatus(stfs_status_t s){return s ? (NTSTATUS)0xC0000185u : 0;}
static stfs_status_t stfs_meta_file_read(stfs_handle_t v,const stfs_read_options_t *o,stfs_read_result_t *r){
 uint64_t n=o->segments[0].length;(void)v;calls++;if(depth!=1)bad_lock++;last_read=o->offset;
 if(injected)return -777;
 if(o->offset>=disk_size)n=0;else if(n>disk_size-o->offset)n=disk_size-o->offset;
 if(n)memcpy((void*)o->base,disk+o->offset,(size_t)n);r->bytes_read=n;return 0;
}
static stfs_status_t stfs_meta_file_write(stfs_handle_t v,const stfs_write_options_t *o,stfs_write_result_t *r){
 uint64_t n=o->segments[0].length;(void)v;calls++;if(depth!=1)bad_lock++;last_write=o->offset;
 if(injected)return -777;
 if(o->offset>sizeof(disk)||n>sizeof(disk)-o->offset)return -777;
 memcpy(disk+o->offset,o->base,(size_t)n);if(o->offset+n>disk_size)disk_size=o->offset+n;
 r->bytes_written=n;return 0;
}
static stfs_status_t stfs_meta_file_get_attr(stfs_handle_t v,stfs_handle_t h,uint32_t flags,stfs_file_attrs_t *a){
 (void)v;(void)h;(void)flags;if(depth!=1)bad_lock++;if(injected)return -777;a->size_bytes=disk_size;return 0;
}
/* B5 的 API 表成员签名是 (opts,out) / (handle,bypass,out)——卷从 opts->handle 里还原
 * （生产注释同理）。适配器只换形状，记账口径（depth!=1 记 bad_lock、injected 返错）不变。 */
static stfs_status_t mock_api_file_read(const stfs_read_options_t *o,stfs_read_result_t *r){
 return stfs_meta_file_read(o->handle,o,r);
}
static stfs_status_t mock_api_file_write(const stfs_write_options_t *o,stfs_write_result_t *r){
 return stfs_meta_file_write(o->handle,o,r);
}
static stfs_status_t mock_api_file_get_attr(stfs_handle_t h,uint32_t bypass,stfs_file_attrs_t *a){
 return stfs_meta_file_get_attr(h,h,bypass,a);
}
/* 这张表本身就是漂移检查：成员是指针，签名一变（参数/返回/const）这里就编不过，
 * 不会像手抄原型那样"编过了但语义不对"。出参尺寸再钉一次（真 stfs.h:2145 钉的 24 B）。 */
_Static_assert(sizeof(stfs_flush_result_t)==24,"stfs_flush_result_t 必须 24 字节（真 stfs.h 同款）");
static const stfs_api_v1_t g_mock_api={
 .file_read=mock_api_file_read,.file_write=mock_api_file_write,.file_get_attr=mock_api_file_get_attr,
};

/* b261: rw_position slice refs */
static volatile LONG g_rd_arm_cfg = -1;
static const char *stfs_debug_site = 0;

/* b261: debug globals referenced by read/write slice */
static unsigned long long stfs_debug_map_blk = 0;
static unsigned int stfs_debug_map_n = 0;
static unsigned long long stfs_debug_map_first_lo = 0;
static unsigned int stfs_debug_map_len0 = 0;
static unsigned long long stfs_debug_chain_first = 0;
static unsigned int stfs_debug_chain_ndata = 0;
static unsigned int stfs_debug_chain_nseg = 0;
static unsigned int stfs_debug_obj_i = 0;
static unsigned int stfs_debug_obj_kind = 0;
static unsigned int stfs_debug_obj_clusters = 0;
static unsigned long long stfs_debug_obj_newcluster = 0;

/* b262: journal debug globals + helpers */
static unsigned int stfs_journal_dbg_root_lo = 0;
static unsigned int stfs_journal_dbg_spill_lo = 0;
static unsigned int stfs_journal_dbg_slot = 0;
static unsigned int stfs_journal_dbg_cidx = 0;
static unsigned int stfs_journal_dbg_entry = 0;
static unsigned int stfs_journal_dbg_cap = 0;
static unsigned int stfs_journal_dbg_inline = 0;
static __attribute__((unused)) VOID StfsWinDiagFlushStr(const WCHAR *n, const WCHAR *str, ULONG chars) { (void)n; (void)str; (void)chars; }
static __attribute__((unused)) VOID StfsWinFileLog(const char *tag, BOOLEAN has_rc, NTSTATUS rc) { (void)tag; (void)has_rc; (void)rc; }
static __attribute__((unused)) void StfsWinJrnAutoCpKick(void *d) { (void)d; }

static unsigned long long stfs_st_dbg_bad_lba = 0;
static unsigned int stfs_st_dbg_bad_site = 0;
static unsigned long long stfs_st_dbg_bad_cluster = 0;
static unsigned int stfs_st_dbg_crc_exp = 0;
static unsigned int stfs_st_dbg_crc_act = 0;
static int stfs_st_dbg_bad_rc = 0;

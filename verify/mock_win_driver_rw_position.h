/* Translation-only mock: actual production Read/Write are extracted, core storage is stubbed.
 * This checks Windows offsets, not filesystem/VM acceptance or concurrent IRP scheduling. */
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <stdio.h>
#include "fs-api-design/stfs.h"
typedef int32_t NTSTATUS;
typedef int64_t LONGLONG;
typedef uint32_t ULONG;
typedef uintptr_t ULONG_PTR;
typedef void *PVOID;
typedef union { LONGLONG QuadPart; } LARGE_INTEGER;
#define TRUE 1
#define FALSE 0
#define FO_SYNCHRONOUS_IO 2u
#define IRP_PAGING_IO 2u
#define STATUS_SUCCESS ((NTSTATUS)0)
#define NT_SUCCESS(s) ((NTSTATUS)(s) >= 0)
#define STATUS_END_OF_FILE ((NTSTATUS)0xC0000011u)
#define STATUS_INVALID_PARAMETER ((NTSTATUS)0xC000000Du)
#define STATUS_VOLUME_DISMOUNTED ((NTSTATUS)0xC000026Eu)
#define STATUS_INVALID_HANDLE ((NTSTATUS)0xC0000008u)
#define STATUS_INVALID_DEVICE_REQUEST ((NTSTATUS)0xC0000010u)
#define STATUS_INVALID_USER_BUFFER ((NTSTATUS)0xC00000E8u)
#define STATUS_MEDIA_WRITE_PROTECTED ((NTSTATUS)0xC00000A2u)
#define NormalPagePriority 0
#define RtlZeroMemory(p,n) memset(p,0,n)
typedef struct { uint64_t handle,position,size; uint32_t is_dir,can_write; } STFS_WIN_FCB;
typedef struct { ULONG Flags; LARGE_INTEGER CurrentByteOffset; STFS_WIN_FCB *FsContext; } FILE_OBJECT,*PFILE_OBJECT;
typedef struct { PFILE_OBJECT FileObject; union { struct { ULONG Length; LARGE_INTEGER ByteOffset; } Read,Write; } Parameters; } IO_STACK_LOCATION,*PIO_STACK_LOCATION;
typedef struct { IO_STACK_LOCATION sp; ULONG Flags; void *MdlAddress; struct { void *SystemBuffer; } AssociatedIrp; struct { ULONG_PTR Information; } IoStatus; } IRP,*PIRP;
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
typedef int32_t LONG;
#define InterlockedIncrement(p) ((LONG)(++(*(volatile LONG *)(p))))
#define InterlockedCompareExchange(p,v,c) ((LONG)(v))
/* 2026-12-01（238f77a 引入）：READ 路径新增两处 diag 落点，切片单独编译需要它们。
 * 注意生产代码 :17102 用的是 StfsWinDiagFlushKey，而 :17108/:17110 用了 StfsWinDiagFlush ——
 * 两者都要在夹具里存在；这里补的是后者，不改生产代码（夹具跟随生产，不是生产迁就夹具）。 */
#ifndef InterlockedExchange
#define InterlockedExchange(p,v) ((LONG)((*(volatile LONG *)(p)) = (LONG)(v)))
#endif
static volatile LONG g_rd_off_zero_n;
static volatile LONG g_rd_last_len;
static void StfsWinDiagFlush(const wchar_t *k, ULONG v) { (void)k; (void)v; }
static volatile LONG g_off_minus1_n, g_off_minus2_n, g_off_invalid_n;
static volatile LONG g_diag_gen __attribute__((unused));   /* 切片里只被 DiagGenStamp 引用（no-op 后未用） */
static volatile LONG g_rd_enter_n;   /* ★件214：READ 入口计数（切片引用，必须在 mock 里存在） */
/* ★件226：READ 布防快照（切片引用到 g_rd_arm / StfsWinRdArmExit / StfsWinDiagReadDword）。
 *   arm 关闭（令牌恒 0）⇒ 快照只写入不落键，对偏移断言无影响。 */
typedef struct { volatile LONG armed; ULONG raw_off_lo, off_lo, want, fo_sync, is_dir, mdl, lib_rc, exit_at, exit_rc; } STFS_WIN_RD_ARM;
static STFS_WIN_RD_ARM g_rd_arm;
static ULONG StfsWinDiagReadDword(const wchar_t *name, ULONG def){(void)name;return def;}
static void StfsWinRdArmExit(NTSTATUS st, ULONG at){(void)st;(void)at;g_rd_arm.armed=0;}
static void StfsWinDiagFlushKey(const wchar_t *k,ULONG v){(void)k;(void)v;}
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

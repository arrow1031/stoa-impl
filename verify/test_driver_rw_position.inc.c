static unsigned checks,fails;
#define CHECK(c) do{checks++;if(!(c)){fails++;printf("FAIL line=%u %s\n",__LINE__,#c);}}while(0)
int main(void){
 /* ★2026-12-14：FCB 现在用产品同构的那一份（mock_win_types.h），字段顺序与产品一致
  * ⇒ 位置初始化 {7,0,0,0,1} 不再成立（首成员是 Sop）。改成显式赋值，语义不变：
  * handle=7 / position=0 / size=0 / is_dir=0 / can_write=1。 */
 STFS_WIN_DEV d={1,0,1,0,0,&g_mock_api};DEVICE_OBJECT dev={&d};STFS_WIN_FCB f;FILE_OBJECT fo;memset(&fo,0,sizeof(fo));fo.Flags=FO_SYNCHRONOUS_IO;fo.FsContext=&f;
 memset(&f,0,sizeof(f));f.handle=7;f.can_write=1;
 IRP i;unsigned char buf[8192],out[8192];unsigned n;NTSTATUS s;
 memset(&i,0,sizeof(i));i.sp.FileObject=&fo;i.AssociatedIrp.SystemBuffer=buf;
 for(n=0;n<sizeof(buf);n++)buf[n]=(unsigned char)(n*13u+n/37u);
 i.sp.Parameters.Write.Length=1992;i.sp.Parameters.Write.ByteOffset.QuadPart=fo.CurrentByteOffset.QuadPart;
 CHECK(StfsWinWrite(&dev,&i)==0);CHECK(i.IoStatus.Information==1992);CHECK(fo.CurrentByteOffset.QuadPart==1992);CHECK(f.position==1992);
 i.AssociatedIrp.SystemBuffer=buf+1992;i.sp.Parameters.Write.Length=4152;i.sp.Parameters.Write.ByteOffset.QuadPart=fo.CurrentByteOffset.QuadPart;
 CHECK(StfsWinWrite(&dev,&i)==0);CHECK(last_write==1992);CHECK(disk_size==6144);CHECK(fo.CurrentByteOffset.QuadPart==6144);CHECK(!memcmp(disk,buf,6144));
 /* Explicit READ offset must beat FCB position, and stale size must not clip it. */
 f.size=0;f.position=5999;i.AssociatedIrp.SystemBuffer=out;i.sp.Parameters.Read.Length=2000;i.sp.Parameters.Read.ByteOffset.QuadPart=1992;
 CHECK(StfsWinRead(&dev,&i)==0);CHECK(last_read==1992);CHECK(i.IoStatus.Information==2000);CHECK(!memcmp(out,buf+1992,2000));CHECK(fo.CurrentByteOffset.QuadPart==3992);
 /* Pointer sentinel, EOF short read, explicit async and paging offsets. */
 i.sp.Parameters.Read.ByteOffset.QuadPart=-2;CHECK(StfsWinRead(&dev,&i)==0);CHECK(last_read==3992);CHECK(fo.CurrentByteOffset.QuadPart==5992);
 i.sp.Parameters.Read.ByteOffset.QuadPart=-2;CHECK(StfsWinRead(&dev,&i)==0);CHECK(i.IoStatus.Information==152);CHECK(fo.CurrentByteOffset.QuadPart==6144);
 CHECK(StfsWinRead(&dev,&i)==STATUS_END_OF_FILE);CHECK(fo.CurrentByteOffset.QuadPart==6144);
 fo.Flags=0;fo.CurrentByteOffset.QuadPart=73;f.position=73;i.sp.Parameters.Read.ByteOffset.QuadPart=100;
 CHECK(StfsWinRead(&dev,&i)==0);CHECK(last_read==100);CHECK(fo.CurrentByteOffset.QuadPart==73&&f.position==73);
 i.sp.Parameters.Read.ByteOffset.QuadPart=-2;CHECK(StfsWinRead(&dev,&i)==STATUS_INVALID_PARAMETER);
 i.AssociatedIrp.SystemBuffer=buf;i.sp.Parameters.Write.Length=17;i.sp.Parameters.Write.ByteOffset.QuadPart=88;
 CHECK(StfsWinWrite(&dev,&i)==0);CHECK(last_write==88);CHECK(fo.CurrentByteOffset.QuadPart==73&&f.position==73);
 fo.Flags=FO_SYNCHRONOUS_IO;i.Flags=IRP_PAGING_IO;i.sp.Parameters.Write.ByteOffset.QuadPart=91;
 CHECK(StfsWinWrite(&dev,&i)==0);CHECK(fo.CurrentByteOffset.QuadPart==73&&f.position==73);
 i.Flags=0;f.size=1;i.sp.Parameters.Write.ByteOffset.QuadPart=-1;
 CHECK(StfsWinWrite(&dev,&i)==0);CHECK(last_write==6144);CHECK(disk_size==6161);CHECK(fo.CurrentByteOffset.QuadPart==6161);
 i.sp.Parameters.Write.ByteOffset.QuadPart=-2;CHECK(StfsWinWrite(&dev,&i)==0);CHECK(last_write==6161);CHECK(fo.CurrentByteOffset.QuadPart==6178);
 injected=1;i.sp.Parameters.Write.ByteOffset.QuadPart=0;s=StfsWinWrite(&dev,&i);CHECK(s!=0);CHECK(fo.CurrentByteOffset.QuadPart==6178);CHECK(i.IoStatus.Information==0);
 i.sp.Parameters.Write.ByteOffset.QuadPart=-1;CHECK(StfsWinWrite(&dev,&i)!=0);CHECK(depth==0);
 i.sp.Parameters.Read.ByteOffset.QuadPart=0;CHECK(StfsWinRead(&dev,&i)!=0);CHECK(fo.CurrentByteOffset.QuadPart==6178);
 injected=0;n=calls;i.sp.Parameters.Write.ByteOffset.QuadPart=INT64_MAX;CHECK(StfsWinWrite(&dev,&i)==STATUS_INVALID_PARAMETER);CHECK(calls==n);
 i.sp.Parameters.Read.ByteOffset.QuadPart=-3;CHECK(StfsWinRead(&dev,&i)==STATUS_INVALID_PARAMETER);CHECK(calls==n);
 CHECK(depth==0&&bad_lock==0);printf("RW_POSITION checks=%u failed=%u\n",checks,fails);return fails?1:0;
}

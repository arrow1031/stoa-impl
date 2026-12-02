import pathlib, sys
p = pathlib.Path(sys.argv[1])
s = p.read_text(encoding="utf-8", errors="replace")
changed = 0

# 1) 加水泥声明
decl = """/* --- 水泥接线（conformance 实验，2026-11-12）---
 * 把 FSD 设备的创建/注册/反注册交给水泥，验证水泥契约能否原样承载真实 FSD。
 */
NTSTATUS mtn_win_create_fs_device_ex(PDRIVER_OBJECT drv, PCUNICODE_STRING name,
                                     ULONG devtype, ULONG ext_size, ULONG characteristics,
                                     PDEVICE_OBJECT *out);
NTSTATUS mtn_win_register_fs(PDEVICE_OBJECT dev);
VOID     mtn_win_unregister_fs(PDEVICE_OBJECT dev);

"""
anchor = '#include "btrfs_drv.h"'
if anchor in s and "mtn_win_register_fs" not in s:
    s = s.replace(anchor, anchor + "\n" + decl, 1)
    changed += 1

# 2) 设备创建 → 水泥（保留设备扩展与 characteristics）
old_dev = """    Status = IoCreateDevice(DriverObject, sizeof(control_device_extension), &device_nameW, FILE_DEVICE_DISK_FILE_SYSTEM,
                            FILE_DEVICE_SECURE_OPEN, false, &DeviceObject);"""
new_dev = """    /* 水泥接线：设备扩展 + characteristics 原样透传（G8） */
    Status = mtn_win_create_fs_device_ex(DriverObject, &device_nameW, FILE_DEVICE_DISK_FILE_SYSTEM,
                                         sizeof(control_device_extension), FILE_DEVICE_SECURE_OPEN, &DeviceObject);"""
if old_dev in s:
    s = s.replace(old_dev, new_dev, 1); changed += 1

# 3) 注册 → 水泥（含 ObReferenceObject 配对，G5）
if "IoRegisterFileSystem(DeviceObject);" in s:
    s = s.replace("IoRegisterFileSystem(DeviceObject);", "mtn_win_register_fs(DeviceObject);   /* 水泥接线（G5：含 ObReferenceObject） */", 1)
    changed += 1

# 4) 反注册 → 水泥
if "IoUnregisterFileSystem(master_devobj);" in s:
    s = s.replace("IoUnregisterFileSystem(master_devobj);", "mtn_win_unregister_fs(master_devobj);   /* 水泥接线 */", 1)
    changed += 1

p.write_text(s, encoding="utf-8")
print("changes:", changed)

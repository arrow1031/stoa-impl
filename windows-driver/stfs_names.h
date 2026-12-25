#pragma once
/* 唯一真值来源：驱动（C）与 verify（Python）共用。改这里，别改别处。 */
#define STFS_IMAGE_NAME          "stfs-fsd.sys"
#define STFS_IMAGE_NAME_W        L"stfs-fsd.sys"
#define STFS_SERVICE_NAME        "stfs"
#define STFS_SERVICE_NAME_W      L"stfs"
#define STFS_DEVICE_BASE         "StfsVolume"
#define STFS_DEVICE_BASE_W       L"StfsVolume"
#define STFS_DEVICE_PREFIX_W     L"\\Device\\StfsVolume"
#define STFS_BUILD_MIN           372u
#define STFS_DIAG_KEY_W          L"StFSDiag"
#define STFS_DIAG_KEY            "StFSDiag"
#define STFS_MOUNTDEV_GUID       "{53f5630d-b6bf-11d0-94f2-00a0c91efb8b}"

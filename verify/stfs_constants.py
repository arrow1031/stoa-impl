#!/usr/bin/env python3
# -*- coding: utf-8 -*-
'''从 windows-driver/stfs_names.h 读常量（唯一真值；本文件不重复定义任何字面量）。'''
import pathlib, re
HEADER = pathlib.Path(__file__).resolve().parent.parent / 'windows-driver' / 'stfs_names.h'
def load():
    txt = HEADER.read_text(encoding='utf-8', errors='replace')
    out = {}
    for m in re.finditer(r'^#define\s+(STFS_[A-Z0-9_]+)\s+L?"([^"]*)"', txt, re.M):
        out[m.group(1)] = m.group(2)
    for m in re.finditer(r'^#define\s+(STFS_[A-Z0-9_]+)\s+(\d+)u?', txt, re.M):
        out[m.group(1)] = int(m.group(2))
    return out
C = load()
STFS_IMAGE_NAME = C['STFS_IMAGE_NAME']
STFS_SERVICE_NAME = C['STFS_SERVICE_NAME']
STFS_DEVICE_BASE = C['STFS_DEVICE_BASE']
STFS_BUILD_MIN = C.get('STFS_BUILD_MIN', 0)
STFS_DIAG_KEY = C.get('STFS_DIAG_KEY', 'StFSDiag')

/*
 * Copyright (c) 2023, Unimax Inc.
 * Author: Alin(llilin@unimaxcomm.com)
 */
 
#ifndef _BOOTLOADER_OEMOPPARTITION_H
#define _BOOTLOADER_OEMOPPARTITION_H

//#include <math.h>
#include <Library/BootLinux.h>
#include "OemCommon.h"

#define FACTORY_PARTITON "factory"
#define FRP_PARTITON "frp"
#define MISC_PARTITON "misc"

typedef struct {
  CHAR8 PartName[MAX_GPT_NAME_SIZE];

  CHAR8 *Data;

  UINTN StartIndex;
  UINTN Length;
} OpPartInfo;


EFI_STATUS OperatePartition(IN CONST OpPartInfo *OpPartInfoStr, OUT CHAR8 *OutBuffer, BOOLEAN isWriteOrRead);

#endif

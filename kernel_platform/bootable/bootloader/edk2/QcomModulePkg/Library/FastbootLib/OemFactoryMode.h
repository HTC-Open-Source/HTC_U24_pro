/*
 * Copyright (c) 2023, Unimax Inc.
 * Author: Alin(llilin@unimaxcomm.com)
 */

#ifndef _BOOTLOADER_OEMFACTORYMODE_H
#define _BOOTLOADER_OEMFACTORYMODE_H

#include <Library/BootLinux.h>
#include "OemOpPartition.h"
#include "OemCommon.h"
#include "FastbootMain.h"

#define OUT_BUFFER_LEN 128

//Get sn number
#define SN_NUMBER_START_INDEX 136 //136 * 1
#define SN_NUMBER_LENGTH 32
EFI_STATUS GetSnNumber(OUT VOID *OutBuffer);

//Get imei number
#define IMEI_NUMBER_START_INDEX 272 //136 * 2
#define IMEI_NUMBER_LENGTH 32
#define IMEI_OEM_REAL_LENGTH 15
EFI_STATUS GetImeiNumber(OUT VOID *OutBuffer);
EFI_STATUS WriteImeiNumber(IN VOID *InParams, OUT VOID *OutBuffer);

EFI_STATUS ClearGoogleAccount(IN VOID *InParams, OUT VOID *OutBuffer);

//Read Partition info
EFI_STATUS ReadPartition(CHAR8 *PName, UINTN StartIndex, UINTN ReadLen, OUT VOID *OutBuffer);
EFI_STATUS WritePartition(CHAR8 *PName, UINTN StartIndex, UINTN WriteLen, IN VOID *WriteBuffer);

#endif // _BOOTLOADER_OEMFACTORYMODE_H

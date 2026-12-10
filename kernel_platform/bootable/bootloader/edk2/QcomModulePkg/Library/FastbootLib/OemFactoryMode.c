/*
 * Copyright (c) 2023, Unimax Inc.
 * Author: Alin(llilin@unimaxcomm.com)
 */

#include "OemFactoryMode.h"
#include <Library/BaseLib.h>


//Module {
EFI_STATUS ClearGoogleAccount(VOID *InParams, VOID *OutBuffer){
    if(OEM_DEBUG_LOG) DEBUG ((EFI_D_INFO, "ClearGoogleAccount ...\n"));
    EFI_STATUS Status = EFI_SUCCESS;

    //clear frp partition
    Status = WritePartition(FRP_PARTITON, 0, 0, NULL);
    if(Status != EFI_SUCCESS)
    {
        AsciiStrCpyS (OutBuffer, DEBUG_FAIL_BUFFER_LEN, "Failed to clear F");
        DEBUG ((EFI_D_INFO, "ClearGoogleAccount write frp failed"));
        return EFI_DEVICE_ERROR;
    }

    //write misc partition
    //ref "bootloader_message/bootloader_message.h"
    CHAR8 Misc_Message[88];
    //gBS->SetMem(Misc_Message,'\0', 88);
    gBS->CopyMem (Misc_Message, "boot-recovery  recovery", 23);
    gBS->CopyMem (Misc_Message + 64, "recovery\n--wipe_data\n", 21);
    if(OEM_DEBUG_LOG) DEBUG ((EFI_D_INFO, "ClearGoogleAccount Misc_Message:%a\n", Misc_Message));
    Status = WritePartition(MISC_PARTITON, 0, 88, Misc_Message);
    if(Status != EFI_SUCCESS)
    {
        AsciiStrCpyS (OutBuffer, DEBUG_FAIL_BUFFER_LEN, "Failed to clear M");
        DEBUG ((EFI_D_INFO, "ClearGoogleAccount write misc failed"));
        return EFI_DEVICE_ERROR;
    }

    AsciiStrCpyS (OutBuffer, DEBUG_FAIL_BUFFER_LEN, "Success");

    return Status;
}

EFI_STATUS GetSnNumber(VOID *OutBuffer)
{
    //DEBUG ((EFI_D_INFO, "GetSnNumber ...\n"));
    return ReadPartition(FACTORY_PARTITON, SN_NUMBER_START_INDEX, SN_NUMBER_LENGTH, OutBuffer);
}

EFI_STATUS GetImeiNumber(VOID *OutBuffer)
{
    //DEBUG ((EFI_D_INFO, "GetImeiNumber ...\n"));
    return ReadPartition(FACTORY_PARTITON, IMEI_NUMBER_START_INDEX, IMEI_NUMBER_LENGTH, OutBuffer);
}

EFI_STATUS WriteImeiNumber(VOID *InParams, VOID *OutBuffer)
{   EFI_STATUS Status = EFI_SUCCESS;
    Status = WritePartition(FACTORY_PARTITON, IMEI_NUMBER_START_INDEX, IMEI_NUMBER_LENGTH, InParams);
    if(Status != EFI_SUCCESS)
    {
        AsciiStrCpyS (OutBuffer, DEBUG_FAIL_BUFFER_LEN, "Failed to write imei");
        DEBUG ((EFI_D_INFO, "WriteImeiNumber write factory failed"));
        return EFI_DEVICE_ERROR;
    }

    AsciiStrCpyS (OutBuffer, DEBUG_FAIL_BUFFER_LEN, "Success");

    return Status;
}

EFI_STATUS ReadPartition(CHAR8 *PName, UINTN StartIndex, UINTN ReadLen, VOID *OutBuffer)
{
    EFI_STATUS Status = EFI_SUCCESS;

    OpPartInfo OpPartInfoPtr;
    AsciiStrCpy (OpPartInfoPtr.PartName, PName);
    OpPartInfoPtr.StartIndex = StartIndex;
    OpPartInfoPtr.Length = ReadLen;
    OpPartInfoPtr.Data = NULL;

    Status = OperatePartition(&OpPartInfoPtr, OutBuffer, FALSE);

    return Status;
}

EFI_STATUS WritePartition(CHAR8 *PName, UINTN StartIndex, UINTN WriteLen, VOID *WriteBuffer)
{
    if(OEM_DEBUG_LOG) DEBUG ((EFI_D_INFO, "WritePartition StartIndex:%d, WriteLen:%d\n", StartIndex, WriteLen));
    EFI_STATUS Status = EFI_SUCCESS;

    OpPartInfo OpPartInfoPtr;
    AsciiStrCpy(OpPartInfoPtr.PartName, PName);
    OpPartInfoPtr.StartIndex = StartIndex;
    OpPartInfoPtr.Length = WriteLen;

    if (WriteBuffer != NULL)
    {
        OpPartInfoPtr.Data = AllocatePool(WriteLen);
        if (OpPartInfoPtr.Data == NULL)
        {
            return EFI_OUT_OF_RESOURCES;
        }

        gBS->CopyMem(OpPartInfoPtr.Data, WriteBuffer, WriteLen);
    }
    else
    {
        OpPartInfoPtr.Data = NULL;
    }

    Status = OperatePartition(&OpPartInfoPtr, NULL, TRUE);

    if(WriteBuffer != NULL) FreePool(OpPartInfoPtr.Data);

    return Status;
}

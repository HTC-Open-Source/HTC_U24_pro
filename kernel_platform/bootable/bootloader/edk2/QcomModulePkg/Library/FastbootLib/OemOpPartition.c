/*
 * Copyright (c) 2023, Unimax Inc.
 * Author: Alin(llilin@unimaxcomm.com)
 */

#include "OemOpPartition.h"

EFI_STATUS OperatePartition(IN CONST OpPartInfo *OpPartInfoPtr, OUT CHAR8 *OutBuffer,  BOOLEAN isWriteOrRead)/*isWriteOrRead TRUE:write, FALSE:read*/
{
  if(OEM_DEBUG_LOG) DEBUG ((EFI_D_INFO, "OperatePartition 11 %a ..\n", OpPartInfoPtr->PartName));
  EFI_STATUS Status = EFI_SUCCESS;

  if(OpPartInfoPtr == NULL)
  {
    DEBUG ((EFI_D_INFO, "OperatePartition partition info is null\n"));
    return EFI_INVALID_PARAMETER;
  }

  if(OpPartInfoPtr->PartName == NULL)
  {
    DEBUG ((EFI_D_INFO, "OperatePartition partition name is null\n"));
    return EFI_INVALID_PARAMETER;
  }

  EFI_BLOCK_IO_PROTOCOL *BlkIo = NULL;
  PartiSelectFilter HandleFilter;
  HandleInfo HandleInfoList[1];
  UINT32 MaxHandles;
  UINT32 BlkIOAttrib = 0;
  CHAR16 UnicodePartition[MAX_GPT_NAME_SIZE] = {0};

  BlkIOAttrib = BLK_IO_SEL_PARTITIONED_GPT;
  BlkIOAttrib |= BLK_IO_SEL_MEDIA_TYPE_NON_REMOVABLE;
  BlkIOAttrib |= BLK_IO_SEL_MATCH_PARTITION_LABEL;

  AsciiStrToUnicodeStr(OpPartInfoPtr->PartName, UnicodePartition);
  HandleFilter.RootDeviceType = NULL;
  HandleFilter.VolumeName = 0;
  HandleFilter.PartitionLabel = UnicodePartition;

  MaxHandles = ARRAY_SIZE(HandleInfoList);
  Status = GetBlkIOHandles(BlkIOAttrib, &HandleFilter, HandleInfoList, &MaxHandles);

  if(Status == EFI_SUCCESS)
  {
    if(MaxHandles == 0){
      DEBUG ((EFI_D_INFO, "OperatePartition EFI_NO_MEDIA\n"));
      return EFI_NO_MEDIA;
    }

    if(MaxHandles != 1)
    {
      //Unable to deterministically load from single partition
      DEBUG((EFI_D_INFO, "OperatePartition EFI_LOAD_ERROR: multiple partitions found.\n"));
      return EFI_LOAD_ERROR;
    }
  }

  BlkIo = HandleInfoList[0].BlkIo;

  INT32 StartBlock = 0;
  INT32 StartIndex = OpPartInfoPtr->StartIndex;

  INT32 BlockSize = BlkIo->Media->BlockSize;
  INT32 EndBlock = BlockSize;
  INT32 EndIndex = OpPartInfoPtr->StartIndex + OpPartInfoPtr->Length;

  if(StartIndex - BlockSize > 0){
    if (StartIndex % BlockSize == 0) {
      StartBlock = (StartIndex / BlockSize) * BlockSize;
    }else{
      StartBlock = (StartIndex / BlockSize) * BlockSize;
    }
  }

  if(EndIndex - BlockSize > 0){
    if (EndIndex % BlockSize == 0) {
      EndBlock = (EndIndex / BlockSize) * BlockSize;
    }else{
      EndBlock = (EndIndex / BlockSize) * BlockSize + BlockSize;
    }
  }

  if(OEM_DEBUG_LOG) DEBUG ((EFI_D_INFO, "OperatePartition StartBlock:%d, EndBlock:%d\n", StartBlock, EndBlock));
  if(isWriteOrRead){
    if(OpPartInfoPtr->Data)//write partition
    {
      CHAR8 OemPagebuffer[EndBlock];
      Status = BlkIo->ReadBlocks(BlkIo, BlkIo->Media->MediaId, StartBlock, EndBlock, OemPagebuffer);
      if (EFI_ERROR(Status)) {
        return Status;
      }
      if(OemPagebuffer) {
        gBS->CopyMem((OemPagebuffer + OpPartInfoPtr->StartIndex), OpPartInfoPtr->Data, OpPartInfoPtr->Length);
      }

      if(OEM_DEBUG_LOG) DEBUG ((EFI_D_INFO, "OperatePartition 22 StartBlock:%d, EndBlock:%d\n", StartBlock, EndBlock));
      Status = BlkIo->WriteBlocks(BlkIo, BlkIo->Media->MediaId, StartBlock, EndBlock, OemPagebuffer);//Do not use without verification
    }else{//erase partition
      EFI_LBA LastBlock;
      VOID *EraseBuffer;
      //UINT32 MediaId = BlkIo->Media->MediaId;

      StartBlock = 0;
      LastBlock = BlkIo->Media->LastBlock + 1;//Block first index = 0
      EndBlock = LastBlock * BlockSize;

      Status = gBS->AllocatePool(EfiBootServicesData, EndBlock, &EraseBuffer);
      if (EFI_ERROR(Status)) {
        return Status;
      }


      if(OEM_DEBUG_LOG) DEBUG ((EFI_D_INFO, "OperatePartition MediaId:%d, StartBlock:%d, EndBlock:%d, LastBlock:%d\n", BlkIo->Media->MediaId, StartBlock, EndBlock, LastBlock));
      // Fill the erase buffer with 0x00
      SetMem(EraseBuffer, EndBlock, 0x00);
      Status = BlkIo->WriteBlocks(BlkIo, BlkIo->Media->MediaId, StartBlock, EndBlock, EraseBuffer);

      // Cycle erase each block
      /*EFI_LBA Lba;
      for (Lba = 0; Lba <= LastBlock; Lba++) {
        // Verify if the media has changed
        if (MediaId != BlkIo->Media->MediaId) {
          return EFI_MEDIA_CHANGED;
        }

        DEBUG ((EFI_D_INFO, "OperatePartition 22 Lba:%d, BlockSize:%d\n", Lba, BlockSize));
        Status = BlkIo->WriteBlocks(BlkIo, BlkIo->Media->MediaId, Lba, BlockSize, EraseBuffer);
        if (EFI_ERROR(Status)) {
          FreePool (EraseBuffer);
          EraseBuffer = NULL;
          return Status;
        }
      }*/

      FreePool (EraseBuffer);
      EraseBuffer = NULL;

      if (Status != EFI_SUCCESS) {
          return Status;
      }
    }
  }else{
    CHAR8 OemPagebuffer[EndBlock];
    Status = BlkIo->ReadBlocks(BlkIo, BlkIo->Media->MediaId, StartBlock, EndBlock, OemPagebuffer);

    if(OemPagebuffer) gBS->CopyMem(OutBuffer, (OemPagebuffer + OpPartInfoPtr->StartIndex), OpPartInfoPtr->Length);

    if(OEM_DEBUG_LOG) DEBUG ((EFI_D_INFO, "OperatePartition ReadBlocks finsh OutBuffer:%a\n", OutBuffer));
  }

  return Status;
}
#!/bin/bash
BUILD_CONFIG=./msm-kernel/build.config.msm.kalama TARGET_BUILD_VARIANT=user VARIANT=gki "./build/build.sh" 2>&1 | tee build_kernel_platform.log
if [ "$?" != "0" ];then
   echo "build kernel_platform failed?"
   exit 1
fi

echo "repackaging boot image"
./tools/mkbootimg/mkbootimg --kernel out/msm-kernel-kalama-gki/dist/Image --header_version 4 --os_version 13 --os_patch_level 2024-09-05 --output boot.img
./tools/mkbootimg/avbtool add_hash_footer --image ./boot.img --partition_size 100663296 --partition_name boot --prop com.android.build.boot.os_version:13 --prop com.android.build.boot.fingerprint:HTC/enodugls_00709/htc_enodugls:14/1.16.2401.2/1.16.2401.2:user/release-keys --prop com.android.build.boot.security_patch:2024-09-05 --prop com.android.build.boot.security_patch:2024-09-05 --rollback_index 1725494400

echo "repackaging init_boot image"
./tools/mkbootimg/mkbootimg --pagesize 4096 --header_version 4 --header_version 4 --os_version 13 --os_patch_level 2024-09-05 --ramdisk tools/mkbootimg/ramdisk.img --output init_boot.img
./tools/mkbootimg/avbtool add_hash_footer --image ./init_boot.img --partition_size 0x00800000 --partition_name init_boot --prop com.android.build.init_boot.os_version:13 --prop com.android.build.init_boot.fingerprint:HTC/enodugls_00709/htc_enodugls:14/1.16.2401.2/1.16.2401.2:user/release-keys --prop com.android.build.init_boot.security_patch:2024-09-05

echo "build completed successfully"

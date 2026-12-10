build:
 1. run build.sh in kernel_platform folder, command: ./build.sh
 2. After the build process finishes, the boot image will be located at current folder kernel_platform/boot.img
     the init_boot image will be located at current folder kernel_platform/init_boot.img

download:
 Before download, the device must unlock the oem lock first, otherwise it will not start the machine.
 only flash boot.img
  adb reboot bootloader
  fastboot flash boot boot.img
 only flash init_boot.img
  adb reboot bootloader
  fastboot flash init_boot init_boot.img

 Flash ROM with boot.img & init_boot.img
  Replace boot.img & init_boot in the ROM.
  


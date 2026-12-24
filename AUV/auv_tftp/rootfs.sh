#!/bin/bash -e
dd if=uramdisk.image.gz bs=64 skip=1 of=ramdisk.image.gz
gunzip ramdisk.image.gz

printf "将 ramdisk.image 挂载到rootfs目录...\n"
sudo mount -o loop ramdisk.image rootfs



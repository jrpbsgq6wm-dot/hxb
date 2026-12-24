#!/bin/bash -e
printf "Unmount ramdisk image... \n"

sudo umount rootfs 

# ==> 8. Compress ramdisk image
printf "Compress ramdisk image... \n"
gzip ramdisk.image

# ==> 9. Wrapping the image with a U-Boot header
#if ! which mkimage > /dev/null; then
if type mkimage >/dev/null 2>&1; then
    printf "Wrapping the image with a U-Boot header... \n"
    sudo mkimage -A arm -T ramdisk -C gzip -d ramdisk.image.gz uramdisk.image.gz

else
    error_exit "Missing mkimage command !!!"
fi

sudo rm ramdisk.image.gz

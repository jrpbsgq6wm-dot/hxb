mtd_debug erase /dev/mtd0 0x1000000 0x1000000

tftp  -g -r uImage 192.168.0.6
filesize1=`stat -c "%s" uImage`
echo $filesize1
mtd_debug write /dev/mtd0 0x1000000 $filesize1 uImage
rm uImage

tftp  -g -r devicetree.dtb 192.168.0.6
filesize2=`stat -c "%s" devicetree.dtb`
echo $filesize2
mtd_debug write /dev/mtd0 0x14F0000 $filesize2 devicetree.dtb
rm devicetree.dtb

tftp  -g -r system.bit 192.168.0.6
filesize3=`stat -c "%s" system.bit`
echo $filesize3
mtd_debug write /dev/mtd0 0x1500000 $filesize3 system.bit
rm system.bit

tftp  -g -r uramdisk.image.gz 192.168.0.6
filesize4=`stat -c "%s" uramdisk.image.gz`
echo $filesize4
mtd_debug write /dev/mtd0 0x1900000 $filesize4 uramdisk.image.gz
rm uramdisk.image.gz


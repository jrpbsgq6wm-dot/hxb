mtd_debug erase /dev/mtd0 0x1500000 0xB00000

tftp  -g -r system.bit 192.168.0.6
filesize1=`stat -c "%s" system.bit`
echo $filesize1
mtd_debug write /dev/mtd0 0x1500000 $filesize1 system.bit
rm system.bit

tftp  -g -r uramdisk.image.gz 192.168.0.6
filesize2=`stat -c "%s" uramdisk.image.gz`
echo $filesize2
mtd_debug write /dev/mtd0 0x1900000 $filesize2 uramdisk.image.gz
rm uramdisk.image.gz


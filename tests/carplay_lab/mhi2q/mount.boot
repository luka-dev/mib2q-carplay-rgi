/proc/boot/shmphys 0x80000000 1019215872 /app.img &
waitfor /dev/shmem/app.img 20
/proc/boot/shmphys2 0xc0000000 72163328 /hmi.img &
waitfor /dev/shmem/hmi.img 20
/proc/boot/shmphys3 0xd0000000 8388608 /system.img &
waitfor /dev/shmem/system.img 20
/proc/boot/devb-loopback loopback ro,denyno,fd=/dev/shmem/app.img,seek loopback ro,denyno,fd=/dev/shmem/hmi.img,seek loopback ro,denyno,fd=/dev/shmem/system.img,seek blk cache=2m &
waitfor /dev/lo2 25
/proc/boot/mount2 -t qnx6 /dev/lo0 /mnt/app
waitfor /mnt/app/eso/hmi/lsd/kzbs 15
/proc/boot/mount -t qnx6 /dev/lo1 /ifs
waitfor /ifs/jre/bin/libj9vm23.so 15
waitfor /ifs/lsd.jxe 15
/proc/boot/mount3 -t qnx6 /dev/lo2 /mnt/system
/proc/boot/shmphys4 0xd1000000 16777216 /patch.tar &
waitfor /dev/shmem/patch.tar 10

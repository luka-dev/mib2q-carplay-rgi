procmgr_symlink ../../proc/boot/libc.so.3 /usr/lib/ldqnx.so.2
procmgr_symlink /dev/shmem /var
/proc/boot/devc-serdebug -F -S
waitfor /dev/ser1 4
reopen /dev/ser1

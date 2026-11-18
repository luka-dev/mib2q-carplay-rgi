/proc/boot/slogger
CACHE_NOP=1
/proc/boot/io-pkt-v6-hc
waitfor /dev/socket 8
/proc/boot/ifconfig lo0 alias 10.0.0.15
/proc/boot/ifconfig lo0 alias 10.0.0.16
/proc/boot/pipe &
waitfor /dev/pipe 6
display_msg "--- starting io-usb (sysbus-OHCI @0x090d0000 irq44) ---"
/proc/boot/io-usb -vvv -d ohci ioport=0x090d0000,irq=44 &
waitfor /dev/io-usb 10
display_msg "--- mounting devnp-ecmplus (CDC-ECM) into io-pkt ---"
waitfor /wired-usb-settle 3
/proc/boot/mount5 -T io-pkt -o verbose /proc/boot/devnp-ecmplus.so
waitfor /wired-ecm-settle 3
/proc/boot/ifconfig ecm0 10.0.2.15 netmask 255.255.255.0 up
display_msg "=== honest Adreno paravirt: firmware userspace -> KGSL -> PM4/ir3 ==="
IPL_CONFIG_DIR=/config
GRAPHICS_ROOT=/gpu
LD_LIBRARY_PATH=/gpu:/proc/boot
/proc/boot/kgsl_resmgr &
waitfor /dev/kgsl-3D 8
display_msg "--- /dev/kgsl-3D is served by kgsl_resmgr ---"
WFD_PRESENT_SHM=/wfd_fb
/gpu/screen &
waitfor /dev/screen 20
display_msg "--- real QNX Screen server is up through paravirtual WFD ---"
LD_LIBRARY_PATH=/proc/boot:/mnt/app/eso/lib:/mnt/app/eso/lib/factories
/proc/boot/devb-ram ram capacity=8192 blk cache=512k,noatime &
waitfor /dev/hd0t77 15
/proc/boot/mount4 -t qnx4 /dev/hd0t77 /mnt/persist
/proc/boot/mkdir -p /mnt/persist/var/fw
/proc/boot/cp /proc/boot/persistence.sqlite /mnt/persist/var/fw/persistence.sqlite
/proc/boot/cp /proc/boot/persistence_rcc.sqlite /mnt/persist/var/fw/persistence_rcc.sqlite
display_msg "--- writable /mnt/persist (qnx4 ramdisk) seeded with rcc coding ---"
/proc/boot/ls -l /mnt/persist/var/fw
display_msg "--- starting broker ---"
LD_PRELOAD=/proc/boot/libslogf.so:/eso/lib/libkpgraft.so:/eso/lib/libctulgraft.so
/proc/boot/broker --node mmx --name broker &
waitfor /dev/eso 12
display_msg "--- starting servicemgr (-> persistence) ---"
/proc/boot/eso_launch
/proc/boot/sleep 12
display_msg "--- seed carCoding 28180695:1 ---"
/proc/boot/dumb_persistence_writer --flush 28180695 1 007206000000000030000000000000000f0000000020000006
/proc/boot/sleep 5
/proc/boot/ls -l /dev/eso

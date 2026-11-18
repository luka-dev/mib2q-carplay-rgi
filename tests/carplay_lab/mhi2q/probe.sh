# Runs on MU1316 under the same runtime and library search path as the HMI.
set -e
cd /dev/shmem
/mnt/app/armle/bin/pax -rf /dev/shmem/patch.tar
export IPL_CONFIG_DIR=/config IPL_CONFIG_DIR_DIO_MANAGER=/config
export LD_LIBRARY_PATH=/lab/lib:/gpu:/proc/boot:/mnt/app/eso/hmi/graphics:/mnt/app/root/lib-target:/ifs/jre/bin:/mnt/app/eso/hmi/lsd:/mnt/app/armle/lib:/mnt/app/armle/lib/dll:/mnt/app/armle/usr/lib:/mnt/app/eso/lib:/mnt/app/armle/graphics
LD_PRELOAD=/dev/shmem/libcarplay_hook.so /mnt/app/eso/bin/apps/dio_manager &
dio=$!
cd /ifs/jre/bin
./j9 -jcl:foun11 -Xint -Xbootclasspath:/dev/shmem/carplay_hook.jar:/lab/probe.jar:/ifs/lsd.jxe -cp /lab/probe.jar HmiProbe
/lab/pidin -p "$dio" mem > /dev/shmem/dio.mem
hook=0
airplay=0
while read -r line; do
    case "$line" in
        *libcarplay_hook.so*) hook=1 ;;
        *libairplay.so*) airplay=1 ;;
    esac
done < /dev/shmem/dio.mem
test "$hook:$airplay" = 1:1
echo MHI2Q_DIO_PRELOAD_PASS
if test "$1" = menu; then
    export LD_LIBRARY_PATH=/gpu:/proc/boot:.:/mnt/app/eso/hmi/graphics:/mnt/app/root/lib-target:/ifs/jre/bin:/mnt/app/eso/hmi/lsd:/mnt/app/armle/lib:/mnt/app/armle/lib/dll:/mnt/app/armle/usr/lib:/mnt/app/eso/lib:/navigation:/navigation/lib:/mnt/app/armle/graphics
    export LD_PRELOAD=/proc/boot/libhmi_bridge.so
    export JAVA_HOME=/ifs/jre LIBIMG_CFGFILE=/mnt/app/eso/hmi/graphics/img.conf
    exec /proc/boot/sh /lab/menu.sh
fi

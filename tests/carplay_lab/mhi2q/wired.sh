if test "$1" = services; then
    if ! /proc/boot/mkdir -p /mnt/persist/ramdisk/var/run; then
        echo MHI2Q_STOCK_SI_EXITED
        exit 1
    fi
    cd /mnt/app/eso || exit 1
    export IPL_CONFIG_DIR=/config IPL_CONFIG_DIR_SMARTPHONE_INTEGRATOR=/config
    export LD_LIBRARY_PATH=/lab/lib:/proc/boot:/mnt/app/eso/lib:/mnt/app/eso/lib/factories:/mnt/app/armle/lib:/mnt/app/armle/lib/dll:/mnt/app/armle/usr/lib
    export USB_HOST_LIB_PATH=/proc/boot/libusbdi.so.2 USB_DEVICE_LIB_PATH=/mnt/app/armle/lib/libusbdci.so
    LD_PRELOAD= ./bin/apps/smartphone_integrator -sm-name smartphone_integrator -sm-id 353 -sm-time 1 -sm-restart 0 &
    si=$!
    /proc/boot/sleep 1
    if kill -0 "$si" 2>/dev/null; then
        /lab/pidin -p "$si" ar
        echo MHI2Q_STOCK_SI_STARTED
        wait "$si"
    fi
    echo MHI2Q_STOCK_SI_EXITED
    exit 1
fi

# The host supplies the actual link-local vphone address in the payload slot.
cd /dev/shmem || exit 1
/mnt/app/armle/bin/pax -rf /dev/shmem/patch.tar wired-peer || exit 1
read -r peer < wired-peer
export LD_LIBRARY_PATH=/proc/boot:/mnt/app/armle/lib:/mnt/app/armle/usr/lib:/mnt/app/armle/lib/dll
echo MHI2Q_USB_LIST_BEGIN
/mnt/app/armle/sbin/usb -vv
echo MHI2Q_USB_LIST_END
if test -n "$peer" && /proc/boot/ifconfig ecm0 up; then
    # QNX creates its link-local address asynchronously and marks it tentative
    # until duplicate address detection finishes.
    tries=0
    while test "$tries" -lt 15; do
        state=$(/proc/boot/ifconfig ecm0)
        case "$state" in
            *tentative*) ;;
            *"inet6 fe80:"*) break ;;
        esac
        /proc/boot/sleep 1
        tries=$((tries + 1))
    done
    /proc/boot/ifconfig ecm0
    echo MHI2Q_PING_BEGIN
    /mnt/app/armle/usr/bin/ping6 -n -c 3 "$peer%ecm0"
fi
echo MHI2Q_PING_END

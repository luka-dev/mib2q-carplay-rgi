browse_carplay() {
    # The native responder uses this socket directory on MU1316.
    /proc/boot/mkdir -p /var/run/mdnsd
    if ! test -e /var/run/mdnsd/mdnsd; then
        MDNS_DIRECTLINK_IFACE="$1" mDNSPlatformDefaultProbeCountForTypeUnique=0 LD_PRELOAD= /mnt/app/armle/usr/sbin/mdnsd -f &
    fi
    n=0
    while ! test -e /var/run/mdnsd/mdnsd && test "$n" -lt 10; do
        /proc/boot/sleep 1
        n=$((n + 1))
    done
    if test -e /var/run/mdnsd/mdnsd; then
        echo MHI2Q_CARPLAY_BROWSE
        LD_PRELOAD= /mnt/app/armle/usr/bin/dns-sd -B _carplay-ctrl._tcp local. &
    fi
}

if test "$1" = services; then
    if ! /proc/boot/mkdir -p /mnt/persist/ramdisk/var/run; then
        echo MHI2Q_STOCK_SI_EXITED
        exit 1
    fi
    cd /mnt/app/eso || exit 1
    export IPL_CONFIG_DIR=/config IPL_CONFIG_DIR_SMARTPHONE_INTEGRATOR=/config
    export LD_LIBRARY_PATH=/lab/lib:/proc/boot:/mnt/app/eso/lib:/mnt/app/eso/lib/factories:/mnt/app/armle/lib:/mnt/app/armle/lib/dll:/mnt/app/armle/usr/lib:/gpu:/mnt/app/armle/graphics
    export USB_HOST_LIB_PATH=/proc/boot/libusbdi.so.2 USB_DEVICE_LIB_PATH=/mnt/app/armle/lib/libusbdci.so
    if test -e /dev/shmem/check-media-plane; then
        (
            LD_PRELOAD= LD_LIBRARY_PATH=/gpu:/proc/boot:/mnt/app/armle/lib /lab/display-check
            echo MHI2Q_MEDIA_EXIT=$?
        ) &
    fi
    # MU1316 starts PPS and the host-port publisher before the SI service.
    export PATH=/proc/boot:/mnt/app/armle/bin:/mnt/app/armle/sbin:/mnt/app/armle/usr/bin:/mnt/app/eso/bin/apps
    if test -x /mnt/app/armle/bin/hostname; then
        LD_PRELOAD= /mnt/app/armle/bin/hostname mhi2q-audi
    fi
    if ! test -e /dev/urandom && test -x /mnt/app/armle/usr/sbin/random; then
        LD_PRELOAD= /mnt/app/armle/usr/sbin/random -t -p &
    fi
    if test -x /lab/video-core; then
        LD_PRELOAD= LD_LIBRARY_PATH="/lab/video:$LD_LIBRARY_PATH" /lab/video-core &
    fi
    if test -e /dev/shmem/wired-mc && test -x /lab/altscreen_render; then
        # AltScreen renderer (lab sink); the hook in dio_manager connects to it on :19831.
        LD_PRELOAD= /lab/altscreen_render > /dev/shmem/altscreen_render.log 2>&1 &
        echo MHI2Q_ALT_RENDERER_STARTED
    fi
    if test -x /proc/boot/kpsend; then
        LD_PRELOAD= /proc/boot/kpsend &
        echo MHI2Q_KPSEND_STARTED
    fi
    /proc/boot/mkdir -p /ramdisk/pps_dummy_persist || exit 1
    LD_PRELOAD= /mnt/app/armle/usr/sbin/pps -m /ramdisk/pps -p /ramdisk/pps_dummy_persist
    /proc/boot/sleep 1
    if test -e /dev/shmem/wired-ncm; then
        echo MHI2Q_NCM_BRIDGE
        browse_carplay ecm0 &
    else
        LD_PRELOAD= /mnt/app/armle/bin/usblauncher -e -vv -c /etc/usblauncher.lua \
            -M /etc/mcd.mnt -t -l -m /ramdisk/pps -p 2 \
            -s /mnt/app/armle/lib/dll/pubs -n /dev/io-usb/io-usb -S 0 -O &
        host_pid=$!
        # Without the emulated MediaConnector the lab attaches directly to a root
        # port: start the same idle OTG publisher that the MediaConnector 2.5 rule
        # starts in the car. With it (wired-mc) the stock rule starts it itself.
        if test -e /dev/shmem/wired-mc; then
            otg_pid=$host_pid
        else
            LD_PRELOAD= /mnt/app/armle/bin/usblauncher -H -e -r -v -c /etc/usblauncher_otg.lua \
                -M /etc/mcd_otg.mnt -t -l -m /ramdisk/pps -p 2 \
                -s /mnt/app/armle/lib/dll/pubs -n /dev/io-usb/otg -S 1 &
            otg_pid=$!
        fi
        tries=0
        while test "$tries" -lt 8 && kill -0 "$host_pid" && kill -0 "$otg_pid"; do
            if test -e /ramdisk/pps/device/usb_ctrl0 && test -e /ramdisk/pps/device/usb_ctrl1; then
                echo MHI2Q_STOCK_USB_CONTROLS_READY
                if test -e /dev/shmem/wired-mc; then
                    # Trace server as in the car's start_framework; its CallbackBackend
                    # publishes SI's si_* commands under /dev/eso.
                    LD_PRELOAD= LD_LIBRARY_PATH="$LD_LIBRARY_PATH:/eso/lib/tracingPlugins" /mnt/app/eso/bin/traceserver &
                    # Stock MediaConnector daemon against the emulated hub 0424:4502,
                    # HFC 0424:2530, S2530 bridge and MFi chip (mhi2q-emu W12/W33).
                    LD_PRELOAD= ./bin/apps/mediaconnector -v1 -map 0x11,0x10 &
                    (
                        # SI starts the Audi device stack after the role switch.
                        while ! test -e /dev/io-usb/otg_dev; do /proc/boot/sleep 1; done
                        echo MHI2Q_OTG_DEVICE_NODE
                    ) &
                elif test -e /dev/shmem/wired-otg-host; then
                    /proc/boot/sh /etc/scripts/start_otg_stack_host_mode.sh
                    (
                        attempt=0
                        while test "$attempt" -lt 12; do
                            if test -e /dev/io-usb/otg; then
                                /mnt/app/armle/sbin/usb -N /dev/io-usb/otg -vv > /dev/shmem/usb4-list
                                while read -r row; do
                                    case "$row" in "Device Address "* ) break 2 ;; esac
                                done < /dev/shmem/usb4-list
                            fi
                            /proc/boot/sleep 1
                            attempt=$((attempt + 1))
                        done
                        echo MHI2Q_USB4_HOST_BEGIN
                        if test -e /dev/shmem/usb4-list; then /proc/boot/cat /dev/shmem/usb4-list; fi
                        echo MHI2Q_USB4_HOST_END
                    ) &
                elif test -e /dev/shmem/wired-otg-probe; then
                    echo "start_stack::device,2" >> /ramdisk/pps/device/usb_ctrl1
                    echo MHI2Q_OTG_DEVICE_REQUESTED
                    n=0
                    while test "$n" -lt 10; do
                        if test -e /dev/io-usb/otg_dev; then
                            echo MHI2Q_OTG_DEVICE_NODE
                            break
                        fi
                        /proc/boot/sleep 1
                        n=$((n + 1))
                    done
                    /proc/boot/sleep 2
                    /proc/boot/ifconfig carplay0
                    /lab/pidin -p io-otg-cinemo ar
                    if read -r peer < /dev/shmem/wired-peer && test -n "$peer"; then
                        (
                            browse_carplay carplay0
                            # Resolve the peer before collecting the three numbered replies.
                            n=0
                            while test "$n" -lt 3; do
                                /mnt/app/armle/usr/bin/ping6 -n -c 1 "$peer%carplay0" >/dev/null 2>&1 && break
                                n=$((n + 1))
                            done
                            /mnt/app/armle/usr/bin/ping6 -n -c 3 "$peer%carplay0"
                            echo MHI2Q_OTG_PING_END
                        ) &
                    fi
                    /proc/boot/sloginfo -w | while read -r line; do
                        case "$line" in
                            *usb*|*USB*|*chip_idea*|*otg*|*NCM*|*ncm*|*carplay*|*fault*|*exited*) echo "$line" ;;
                        esac
                    done &
                fi
                break
            fi
            /proc/boot/sleep 1
            tries=$((tries + 1))
        done
    fi
    if test -e /dev/shmem/wired-mc; then
        # The service manager starts the coding/FEC-granted SI from dsistartup.json
        # and SI spawns dio_manager itself (wired_guest.py).
        si=
        n=0
        while test -z "$si" && test "$n" -lt 90; do
            si=$(/proc/boot/slay -p smartphone_integrator 2>/dev/null)
            /proc/boot/sleep 1
            n=$((n + 1))
        done
        si=${si%%[!0-9]*}
    else
        LD_PRELOAD= ./bin/apps/smartphone_integrator -sm-name smartphone_integrator -sm-id 353 -sm-time 1 -sm-restart 0 &
        si=$!
        /proc/boot/sleep 1
    fi
    if test -n "$si" && kill -0 "$si" 2>/dev/null; then
        /lab/pidin -p "$si" ar
        echo MHI2Q_STOCK_SI_STARTED
        if test -e /dev/shmem/wired-mc; then
            (/proc/boot/sleep 5; : > /dev/shmem/si-up) &
            (
                n=0
                while test "$n" -lt 600 && ! test -e /dev/shmem/hmi-up; do /proc/boot/sleep 1; n=$((n + 1)); done
                /proc/boot/sleep 15
                echo MHI2Q_MC_BEGIN
                /proc/boot/ls -l /dev/i2c8 /dev/media-con-ctrl /dev/otg-cinemo
                /mnt/app/armle/sbin/usb -vv
                /lab/pidin -p dio_manager ar
                echo MHI2Q_SI_FD_BEGIN
                /lab/pidin -p smartphone_integrator fd
                echo MHI2Q_SI_FD_END
                echo MHI2Q_ESO_CALLBACKS_BEGIN
                /proc/boot/ls -lR /dev/eso 2>&1
                echo MHI2Q_ESO_CALLBACKS_END
                # SI lists the hub phone as device 1; connect it as CarPlay (method 2),
                # the request the HMI would send (scratchpad/re-si-portfilter.md).
                for f in /dev/eso/*si_connectDevice* /dev/eso/*/*si_connectDevice* \
                         /dev/eso/*/*/*si_connectDevice* /dev/eso/*/*/*/*si_connectDevice*; do
                    if test -e "$f"; then
                        echo "1 2" > "$f"
                        echo "MHI2Q_SI_CONNECT_SENT $f"
                    fi
                done
                # Where the stock AirPlay start sits (diagnostic only).
                (for t in 30; do
                     /proc/boot/sleep $t
                     echo MHI2Q_DIO_STATE_BEGIN
                     /lab/pidin -F "%a %b %N %J %B" -p dio_manager
                     /lab/pidin -F "%a %b %N %J %B" -p mdnsd
                     /lab/pidin -F "%a %N"
                     echo MHI2Q_DIO_REGS_BEGIN
                     /lab/pidin -p dio_manager regs
                     /lab/pidin -p dio_manager mem
                     echo MHI2Q_DIO_REGS_END
                     echo MHI2Q_AIRPLAY_LOG_BEGIN
                     /proc/boot/cat /dev/shmem/airplay.log
                     echo MHI2Q_AIRPLAY_LOG_END
                     echo MHI2Q_ALT_LOG_BEGIN
                     /proc/boot/cat /dev/shmem/altscreen_render.log
                     echo MHI2Q_ALT_LOG_END
                     echo MHI2Q_HOOK_LOG_BEGIN
                     /proc/boot/cat /tmp/carplay_hook.log 2>/dev/null
                     echo MHI2Q_HOOK_LOG_END
                     echo MHI2Q_DIO_STATE_END
                 done) &
                (
                    # Stream carplay_hook.log live into serial.log so A-to-Z tests
                    # observe AppLinks, RGD, APAC cookie/elements/remap and 8ch PCM stats.
                    while ! test -e /tmp/carplay_hook.log; do /proc/boot/sleep 1; done
                    if test -x /mnt/app/armle/usr/bin/tail; then
                        /mnt/app/armle/usr/bin/tail -n +1 -f /tmp/carplay_hook.log | while IFS= read -r hl; do
                            echo "[HOOK] $hl"
                        done
                    fi
                ) &
                (
                    while ! test -e /dev/shmem/airplay.log; do /proc/boot/sleep 1; done
                    if test -x /mnt/app/armle/usr/bin/tail; then
                        /mnt/app/armle/usr/bin/tail -n +1 -f /dev/shmem/airplay.log | while IFS= read -r al; do
                            case "$al" in
                                *"QSA params"*|*"Setup"*|*"Stream"*|*"audio"*|*"APAC"*|*"ERROR"*|*"fail"*) echo "[AIRPLAY] $al" ;;
                            esac
                        done
                    fi
                ) &
                /proc/boot/sloginfo | while read -r line; do
                    case "$line" in
                        *edia*on*|*ridge*|*2530*|*4502*|*uth*|*i2c*|*MFI*|*arPlay*|*pple*|*CSIState*|*evice*etect*|*onnect*|*oding*|*FEC*|*gnored*|*app=*) echo "$line" ;;
                    esac
                done
                echo MHI2Q_MC_END
            ) &
        fi
        if test -c /dev/VideoCore/devmgr; then
            /lab/pidin -p videoCore ar
            echo MHI2Q_VIDEOCORE_DEVMGR_READY
        fi
        if test -e /dev/shmem/wired-otg-probe && read -r probe < /dev/shmem/wired-otg-probe; then
            case "$probe" in
                iap|iap-menu)
                    (
                        /proc/boot/sleep 5
                        while kill -0 "$si"; do
                            echo MHI2Q_IAP_DIO_BEGIN
                            /lab/pidin -p dio_manager fd
                            echo MHI2Q_IAP_DIO_END
                            test "$probe" = iap-menu || break
                            /proc/boot/sleep 10
                        done
                    ) &
                    ;;
            esac
        fi
        if test -e /ramdisk/pps/device/usb_ctrl1; then
            echo MHI2Q_OTG_STATUS_BEGIN
            /proc/boot/cat /ramdisk/pps/device/usb_ctrl1
            echo MHI2Q_OTG_STATUS_END
        fi
        while kill -0 "$si" 2>/dev/null; do
            /proc/boot/sleep 5
            # The service manager restarts a failed SI (wired-mc): follow it.
            if test -e /dev/shmem/wired-mc && ! kill -0 "$si" 2>/dev/null; then
                n=0
                while test "$n" -lt 90; do
                    new=$(/proc/boot/slay -p smartphone_integrator 2>/dev/null)
                    test -n "$new" && test "$new" != "$si" && break
                    /proc/boot/sleep 1
                    n=$((n + 1))
                done
                test -n "$new" && test "$new" != "$si" && si=$new && echo MHI2Q_STOCK_SI_RESTARTED
            fi
        done
    fi
    echo MHI2Q_STOCK_SI_EXITED
    exit 1
fi

# The host supplies the actual link-local vphone address in the payload slot.
cd /dev/shmem || exit 1
# The hook too: SI may spawn dio_manager (which preloads it) before probe.sh
# unpacks the whole payload.
/mnt/app/armle/bin/pax -rf /dev/shmem/patch.tar wired-peer libcarplay_hook.so || exit 1
/mnt/app/armle/bin/pax -rf /dev/shmem/patch.tar libcarplay_apac.so 2>/dev/null || true
/mnt/app/armle/bin/pax -rf /dev/shmem/patch.tar scene_masknet_v2.bin 2>/dev/null || true
: > /dev/shmem/carplay_verbose
{ read -r peer; read -r probe; } < wired-peer
if test "$probe" = display-check; then
    : > /dev/shmem/check-media-plane
fi
if test "$probe" = ncm || test "$probe" = display-check; then
    : > /dev/shmem/wired-ncm
fi
if test "$probe" = host; then
    : > /dev/shmem/wired-otg-host
fi
if test "$probe" = mc; then
    : > /dev/shmem/wired-mc
fi
if test "$probe" = otg || test "$probe" = iap || test "$probe" = iap-menu; then
    echo "$probe" > /dev/shmem/wired-otg-probe
fi
export LD_LIBRARY_PATH=/proc/boot:/mnt/app/armle/lib:/mnt/app/armle/usr/lib:/mnt/app/armle/lib/dll
echo MHI2Q_USB_LIST_BEGIN
/mnt/app/armle/sbin/usb -vv
echo MHI2Q_USB_LIST_END
if ! test -e /dev/shmem/wired-otg-probe && test -n "$peer" && /proc/boot/ifconfig ecm0 up; then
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

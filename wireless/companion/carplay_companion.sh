#!/bin/sh
# Starts carplay-companion from rc.local, which starts it again if it ends.
H=${H:-/mnt/app/root/hooks}
[ -x "$H/carplay-companion" ] || { sleep 60; exit 78; }
export LD_LIBRARY_PATH="${LD_LIBRARY_PATH:-/mnt/app/root/lib-target:/eso/lib:/mnt/app/usr/lib:/mnt/app/armle/lib:/mnt/app/armle/lib/dll:/mnt/app/armle/usr/lib}"
exec "$H/carplay-companion"

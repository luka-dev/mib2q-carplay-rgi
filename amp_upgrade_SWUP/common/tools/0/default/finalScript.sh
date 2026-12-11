#!/bin/ksh

if mkdir -p /HBpersistence/SWDL && touch /HBpersistence/SWDL/amp_512; then
    sync
    echo "amp_512 marker installed"
else
    echo "WARN: amp_512 marker install failed"
fi

touch /dev/shmem/SWDLScript.Result /tmp/SWDLScript.Result 2>/dev/null
exit 0

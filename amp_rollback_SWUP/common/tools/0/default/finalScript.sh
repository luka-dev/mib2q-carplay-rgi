#!/bin/ksh

if rm -f /HBpersistence/SWDL/amp_512; then
    sync
    echo "amp_512 marker removed"
else
    echo "WARN: amp_512 marker remove failed"
fi

touch /dev/shmem/SWDLScript.Result /tmp/SWDLScript.Result 2>/dev/null
exit 0

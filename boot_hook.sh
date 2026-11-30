#!/usr/local/bin/busybox sh
# The Panasonic startup hook runs before /apps_nv is mounted.

data_dir=${1:-/apps_nv/b2g/frequenz}
boot_log=$(/usr/local/bin/busybox mktemp /tmp/satipd-boot.XXXXXX) || boot_log=/dev/null

(
    waited=0
    while [ ! -x "$data_dir/satipd" ]; do
        if [ "$waited" -ge 180 ]; then
            echo "satipd: $data_dir/satipd is unavailable after ${waited}s"
            exit 1
        fi
        /usr/local/bin/busybox sleep 1
        waited=$((waited + 1))
    done
    echo "satipd: starting after ${waited}s"
    exec "$data_dir/satipd" --wait-for-network --log "$data_dir/satipd.log"
) </dev/null >>"$boot_log" 2>&1 &
exit 0

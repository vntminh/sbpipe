#!/usr/bin/env bash
set -euo pipefail
export LC_ALL=C


project_dir=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
if [[ ! -f "$project_dir/sbpipe.ko" || ! -r /sys/module/sbpipe/parameters/capacity ]]; then
    echo 'FAIL: build and load the original sbpipe.ko before running this script' >&2
    exit 1
fi

capacity=$(cat /sys/module/sbpipe/parameters/capacity)
sudo -v
work_dir=$(mktemp -d)
phase=original

cleanup() {
    local result=$?
    trap - EXIT
    set +e

    if [[ $phase == fault && -d /sys/module/sbpipe ]]; then
        sudo rmmod sbpipe || result=1
        sudo udevadm settle || result=1
    fi

    if [[ ! -d /sys/module/sbpipe ]]; then
        if sudo insmod "$project_dir/sbpipe.ko" capacity="$capacity" &&
           sudo udevadm settle; then
            echo 'PASS: original sbpipe.ko restored'
        else
            echo 'FAIL: could not restore the original module' >&2
            result=1
        fi
    elif [[ $phase == fault ]]; then
        echo 'FAIL: fault variant is still loaded' >&2
        result=1
    fi

    rm -rf -- "$work_dir"
    exit "$result"
}

trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

cc -std=c11 -O2 -Wall -Wextra -Werror "$project_dir/test_wait_order.c"    -o "$work_dir/test_wait_order"
cp -- "$project_dir/sbpipe.c" "$project_dir/Makefile" "$work_dir/"
patch -s -d "$work_dir" -p0 < "$project_dir/fault_wait_locked.patch"
make -C "$work_dir" CC="${KBUILD_CC:-x86_64-linux-gnu-gcc-13}" \
    2>&1 | tee "$work_dir/build.log"
if grep -qi 'warning:' "$work_dir/build.log"; then
    echo 'FAIL: fault-variant build produced warnings' >&2
    exit 1
fi

echo '--- original: blocking read and write ---'
sudo timeout -k 2s 8s "$work_dir/test_wait_order"

echo '--- original: unload with an open descriptor ---'
sudo bash -ec '
    exec 3< /dev/sbpipe0
    if message=$(rmmod sbpipe 2>&1); then
        echo "FAIL: rmmod succeeded while the device was open" >&2
        exit 1
    fi
    echo "$message"
    [[ "$message" == *"in use"* && -d /sys/module/sbpipe ]]
'
echo 'PASS: rmmod rejected while a descriptor was open'

sudo rmmod sbpipe
phase=unloaded
sudo udevadm settle
if [[ -e /sys/module/sbpipe || -e /sys/class/sbpipe ||
      -e /dev/sbpipe0 || -e /dev/sbpipe1 ]]; then
    echo 'FAIL: sbpipe left sysfs entries or device nodes behind' >&2
    exit 1
fi
echo 'PASS: both device nodes and sysfs entries removed after unload'

echo '--- fault variant: reader waits while holding the mutex ---'
sudo insmod "$work_dir/sbpipe.ko" capacity="$capacity"
phase=fault
sudo udevadm settle
result=0
sudo timeout -k 2s 8s "$work_dir/test_wait_order" || result=$?
if [[ $result -ne 3 ]]; then
    echo "FAIL: expected the test to report ETIMEDOUT (exit 3), got $result" >&2
    exit 1
fi
echo 'PASS: the same test detected the intentional mutex fault (exit 3)'

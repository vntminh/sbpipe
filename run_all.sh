#!/usr/bin/env bash
set -euo pipefail
export LC_ALL=C
export KBUILD_CC="${KBUILD_CC:-x86_64-linux-gnu-gcc-13}"

project_dir=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
cd "$project_dir"
mkdir -p logs
log_dir=$(mktemp -d "$project_dir/logs/run-XXXXXXXX")
sudo -v
sudo dmesg -x > "$log_dir/dmesg_before.log"

finish() {
    local status=$?
    trap - EXIT

    if ! sudo dmesg -x > "$log_dir/dmesg_after.log" ||
       ! python3 - "$log_dir" <<'PY'
import pathlib
import re
import sys

directory = pathlib.Path(sys.argv[1])
before = (directory / "dmesg_before.log").read_bytes()
after = (directory / "dmesg_after.log").read_bytes()
if not after.startswith(before):
    sys.exit("FAIL: could not isolate new kernel log entries")
new = after[len(before):]
(directory / "dmesg_new.log").write_bytes(new)
warning = re.compile(
    rb":(?:warn|err|crit|alert|emerg)\s*:|\b(?:oops|BUG|WARNING)\b",
    re.IGNORECASE,
)
problems = [line for line in new.splitlines() if warning.search(line)]
if problems:
    sys.stderr.buffer.write(b"\n".join(problems) + b"\n")
    sys.exit("FAIL: new kernel warning or error")
print("PASS: no new kernel warning or error")
PY
    then
        status=1
    fi
    printf 'Logs: %s\n' "$log_dir"
    if [[ $status -eq 0 ]]; then
        echo 'PASS: all sbpipe tests passed'
    fi
    echo "Exit status: $status"
    exit "$status"
}

trap finish EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

printf 'Kernel: %s\nArchitecture: %s\nCPUs: %s\n' "$(uname -r)" "$(uname -m)" "$(nproc)"
"$KBUILD_CC" --version | sed -n '1p'
pahole --version

make CC="$KBUILD_CC" clean
make CC="$KBUILD_CC" 2>&1 | tee "$log_dir/build.log"
if grep -qi 'warning:' "$log_dir/build.log"; then
    echo 'FAIL: original build produced warnings' >&2
    exit 1
fi

for source in test_nonblock_poll test_fault_signal test_stress; do
    cc -std=c11 -O2 -Wall -Wextra -Werror -pthread "$source.c" \
        -o "$log_dir/$source"
done

if [[ -d /sys/module/sbpipe ]]; then
    sudo rmmod sbpipe
fi
sudo insmod ./sbpipe.ko
sudo udevadm settle

echo '--- FIFO and blocking I/O ---'
sudo timeout -k 2s 15s bash test_basic.sh

echo '--- Nonblocking I/O, seek, ring wraparound and poll ---'
sudo timeout -k 2s 10s "$log_dir/test_nonblock_poll"

echo '--- EFAULT and signals ---'
sudo timeout -k 2s 10s "$log_dir/test_fault_signal"

echo '--- Stress test ---'
sudo timeout -k 5s 90s "$log_dir/test_stress" | tee "$log_dir/stress.log"

echo '--- Module lifecycle and intentional fault ---'
bash test_lifecycle_and_fault.sh 2>&1 | tee "$log_dir/lifecycle_fault.log"

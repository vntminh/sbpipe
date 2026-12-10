#!/usr/bin/env bash
set -euo pipefail

dev=/dev/sbpipe0
peer=/dev/sbpipe1
capacity=$(cat /sys/module/sbpipe/parameters/capacity)
work_dir=$(mktemp -d)
trap 'jobs -pr | xargs -r kill; rm -rf -- "$work_dir"' EXIT

test -c "$dev"
test -c "$peer"
printf HELLO > "$dev"
printf WORLD > "$peer"
test "$(head -c 3 "$dev")" = HEL
test "$(cat "$dev")" = LO
test "$(cat "$peer")" = WORLD
test -z "$(cat "$dev")"
echo 'PASS: FIFO consumes bytes, and the two minors are independent'

exec 3>"$dev"
head -c 4 "$dev" > "$work_dir/read" 3>&- &
reader=$!
sleep 0.2
kill -0 "$reader"
test ! -s "$work_dir/read"
printf PING >&3
wait "$reader"
test "$(cat "$work_dir/read")" = PING
exec 3>&-
echo 'PASS: a blocked reader wakes when data arrives'

exec 3>"$dev"
cat "$dev" > "$work_dir/eof" 3>&- &
reader=$!
sleep 0.2
kill -0 "$reader"
exec 3>&-
wait "$reader"
test ! -s "$work_dir/eof"
echo 'PASS: a blocked reader receives EOF when the last writer closes'

head -c "$capacity" /dev/zero > "$dev"
printf X > "$dev" &
writer=$!
sleep 0.2
kill -0 "$writer"
head -c 1 "$dev" > /dev/null
wait "$writer"
head -c "$((capacity - 1))" "$dev" > /dev/null
test "$(cat "$dev")" = X
echo 'PASS: a blocked writer wakes when one byte becomes available'

record=0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef
head -c "$capacity" /dev/zero > "$dev"
printf '%s' "$record" > "$dev" &
writer=$!
sleep 0.2
kill -0 "$writer"
head -c 10 "$dev" > /dev/null
sleep 0.2
kill -0 "$writer"
head -c 54 "$dev" > /dev/null
wait "$writer"
head -c "$((capacity - 64))" "$dev" > /dev/null
test "$(cat "$dev")" = "$record"
echo 'PASS: a blocked 64-byte write waits until all 64 bytes fit'

#!/usr/bin/env bash
set -uo pipefail
cd -- "$(dirname -- "$0")" || exit 1
if [[ $EUID -ne 0 ]]; then echo 'Run with sudo inside the test VM.' >&2; exit 2; fi
if ! systemd-detect-virt --vm >/dev/null || [[ $(nproc) -lt 2 ]]; then echo 'Use a VM with >=2 CPUs.' >&2; exit 2; fi
mkdir -p logs
run="logs/run-$(date -u +%Y%m%dT%H%M%SZ)-$$"
mkdir -p "$run"
# Preserve stdout/stderr and exit status; no editing of captured dmesg.
exec > >(tee "$run/test.log") 2>&1
fail=0
pass=0
mark="sbpipe_test_start_$(date +%s)_$$"
monitor_pid=
finish() {
    local rc=$?
    trap - EXIT
    if [[ -n $monitor_pid ]]; then kill "$monitor_pid" 2>/dev/null || :; wait "$monitor_pid" 2>/dev/null || :; fi
    if ! dmesg > "$run/dmesg-full.log"; then rc=1; fi
    if ! awk -v m="$mark" 'index($0,m){found=1} found{print} END{if(!found)exit 1}' "$run/dmesg-full.log" > "$run/dmesg-test.log"; then
        echo 'FAIL kernel log marker missing'; rc=1
    elif grep -inE '\b(Oops|BUG|WARNING)\b|KASAN:|KCSAN:|UBSAN:|sleeping function called|possible circular locking|hung task|soft lockup|hard LOCKUP' "$run/dmesg-test.log" "$run/dmesg-live.log"; then
        echo 'FAIL kernel log'; rc=1
    else echo 'PASS kernel log'; fi
    echo "Results: $pass passed, $fail failed (excluding kernel log)"
    echo "Logs: $run"
    echo "FINAL EXIT CODE: $rc"
    # The VM user must be able to collect the evidence via scp.
    if [[ -n ${SUDO_UID:-} && -n ${SUDO_GID:-} ]]; then chown -R "$SUDO_UID:$SUDO_GID" "$run"; fi
    exit "$rc"
}
trap finish EXIT
stdbuf -oL dmesg --follow-new > "$run/dmesg-live.log" &
monitor_pid=$!
printf '<6>%s\n' "$mark" > /dev/kmsg || exit 1
printf 'Kernel: %s; CPUs: %s\n' "$(uname -r)" "$(nproc)"
if ! make clean || ! make W=1 CC=x86_64-linux-gnu-gcc 2>&1 | tee "$run/build.log"; then echo 'FAIL build'; exit 1; fi
if grep -inE 'warning:|error:' "$run/build.log"; then echo 'FAIL build warnings'; exit 1; fi
if ! gcc -std=c11 -O2 -Wall -Wextra -Werror -pthread tests/test_sbpipe.c -o tests/test_sbpipe; then echo 'FAIL test compilation'; exit 1; fi
if [[ -d /sys/module/sbpipe ]]; then rmmod sbpipe || exit 1; fi
insmod ./sbpipe.ko || exit 1
udevadm settle
if [[ -c /dev/sbpipe0 && -c /dev/sbpipe1 && $(cat /sys/module/sbpipe/parameters/capacity) == 4096 ]]; then echo 'PASS load/default capacity'; ((pass+=1)); else echo 'FAIL load/default capacity'; exit 1; fi
for c in fifo wrap partial blocking_read eof_wake blocking_write atomic_write nonblock signal_read signal_write fault_read fault_write poll seek independent stress; do
    echo "===== $c ====="
    limit=15; [[ $c == stress ]] && limit=100
    if timeout -k 5 "$limit" ./tests/test_sbpipe "$c"; then ((pass+=1)); else echo "FAIL $c (exit=$?)"; ((fail+=1)); fi
done
# Do not force unload: open file descriptor must prevent removal.
exec 9<>/dev/sbpipe0 || exit 1
if rmmod sbpipe; then echo 'FAIL unload while open'; ((fail+=1)); elif [[ -d /sys/module/sbpipe ]]; then echo 'PASS unload refused while open'; ((pass+=1)); else echo 'FAIL module state'; ((fail+=1)); fi
exec 9>&-
if rmmod sbpipe; then
    udevadm settle
    if [[ ! -e /dev/sbpipe0 && ! -e /dev/sbpipe1 && ! -e /sys/class/sbpipe && ! -e /sys/module/sbpipe ]] && ! grep -qw sbpipe /proc/devices; then echo 'PASS unload cleanup'; ((pass+=1)); else echo 'FAIL unload cleanup'; ((fail+=1)); fi
else echo 'FAIL unload after close'; ((fail+=1)); fi
# Validate configurable capacity separately on a fresh device.
if insmod ./sbpipe.ko capacity=128; then
    udevadm settle
    if [[ $(cat /sys/module/sbpipe/parameters/capacity) == 128 ]] && timeout -k 5 15 ./tests/test_sbpipe custom; then ((pass+=1)); else echo 'FAIL custom capacity'; ((fail+=1)); fi
    rmmod sbpipe || ((fail+=1))
    udevadm settle
else echo 'FAIL custom capacity load'; ((fail+=1)); fi
if ((fail==0)); then exit 0; else exit 1; fi

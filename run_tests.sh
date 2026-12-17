#!/usr/bin/env bash
#
# run_tests.sh - Master test runner for sbpipe character device driver.
#
# Runs all 16 test cases (TC01..TC16), monitors dmesg throughout for any
# kernel oops, BUG, WARNING, Call Trace, KASAN, or lockdep report, and
# returns exit code 0 if and only if every test passes and dmesg is clean.
#
# Optional environment variables:
#   STRESS_SECONDS=62   Duration of the 4W/4R multi-threaded stress test (default: 62)
#   SKIP_BUILD=1        Skip rebuilding sbpipe.ko / test_sbpipe (useful when testing
#                       a pre-built buggy module such as BUG_NO_LOCK=1)

set -u

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
cd "$SCRIPT_DIR"

STRESS_SECONDS="${STRESS_SECONDS:-62}"
SKIP_BUILD="${SKIP_BUILD:-0}"
TEST_BIN="$SCRIPT_DIR/tests/test_sbpipe"

PASS_COUNT=0
FAIL_COUNT=0
DMESG_BEFORE_LINES=0

if [ "$(id -u)" -ne 0 ]; then
    echo "ERROR: run_tests.sh must be run as root (use: sudo ./run_tests.sh)"
    exit 1
fi

log_header() {
    echo "================================================================"
    echo "$1"
    echo "================================================================"
}

record_result() {
    local tc_id="$1"
    local desc="$2"
    local rc="$3"
    if [ "$rc" -eq 0 ]; then
        echo "[PASS] $tc_id - $desc"
        PASS_COUNT=$((PASS_COUNT + 1))
    else
        echo "[FAIL] $tc_id - $desc (exit=$rc)"
        FAIL_COUNT=$((FAIL_COUNT + 1))
    fi
}

unload_if_loaded() {
    if lsmod | awk '{print $1}' | grep -qx sbpipe; then
        rmmod sbpipe 2>/dev/null || true
    fi
}

load_module() {
    local cap_arg="${1:-}"
    unload_if_loaded
    if [ -n "$cap_arg" ]; then
        insmod "$SCRIPT_DIR/sbpipe.ko" "capacity=$cap_arg" || return 1
    else
        insmod "$SCRIPT_DIR/sbpipe.ko" || return 1
    fi
    sleep 0.2
    chmod 666 /dev/sbpipe0 /dev/sbpipe1 2>/dev/null || true
    return 0
}

log_header "sbpipe Automated Test Suite"
echo "Date     : $(date -u '+%Y-%m-%d %H:%M:%S UTC')"
echo "Kernel   : $(uname -r)"
echo "Arch     : $(uname -m)"
echo "CPUs     : $(nproc)"
echo "Stress   : ${STRESS_SECONDS}s (4 writers + 4 readers)"

if [ "$(nproc)" -lt 2 ]; then
    echo "ERROR: Spec requires multi-CPU testing (>= 2 CPUs); detected $(nproc)."
    exit 1
fi

# Capture baseline dmesg line count before loading/testing
DMESG_BEFORE_LINES=$(dmesg | wc -l)

if [ "$SKIP_BUILD" -eq 0 ]; then
    echo "--- Building sbpipe.ko and user-space test harness ---"
    make -C "$SCRIPT_DIR" clean >/dev/null 2>&1 || true
    if ! make -C "$SCRIPT_DIR" all; then
        echo "ERROR: Kernel module build failed."
        exit 1
    fi
fi

if ! make -C "$SCRIPT_DIR/tests" all; then
    echo "ERROR: Test binary build failed."
    exit 1
fi

# ------------------------------------------------------------------
# TC01: Module load & auto device creation (/dev/sbpipe0, /dev/sbpipe1)
# ------------------------------------------------------------------
echo ""
echo "--- Running TC01: Module load & auto device creation ---"
tc01_rc=0
if ! load_module ""; then
    echo "FAIL: insmod sbpipe.ko failed"
    tc01_rc=1
else
    for idx in 0 1; do
        dev="/dev/sbpipe${idx}"
        sysf="/sys/class/sbpipe/sbpipe${idx}/dev"
        if [ ! -c "$dev" ]; then
            echo "FAIL: $dev is not a character device"
            tc01_rc=1
        fi
        if [ ! -f "$sysf" ]; then
            echo "FAIL: $sysf does not exist"
            tc01_rc=1
        else
            sys_mm=$(cat "$sysf")
            dev_maj=$(printf '%d' "0x$(stat -c '%t' "$dev")")
            dev_min=$(printf '%d' "0x$(stat -c '%T' "$dev")")
            if [ "${dev_maj}:${dev_min}" != "$sys_mm" ] || [ "$dev_min" -ne "$idx" ]; then
                echo "FAIL: $dev major:minor (${dev_maj}:${dev_min}) mismatch sysfs ($sys_mm)"
                tc01_rc=1
            fi
        fi
    done
    if ! grep -qw sbpipe /proc/devices; then
        echo "FAIL: sbpipe missing from /proc/devices"
        tc01_rc=1
    fi
    if [ "$tc01_rc" -eq 0 ]; then
        ls -l /dev/sbpipe0 /dev/sbpipe1
        echo "PASS: /dev/sbpipe0 and /dev/sbpipe1 created automatically with dynamic major"
    fi
fi
record_result "TC01" "Auto-create /dev/sbpipe0 and /dev/sbpipe1 (dynamic major, cdev, class, device)" "$tc01_rc"

# ------------------------------------------------------------------
# TC02: Independent devices & module parameter capacity (256 & default 4096)
# ------------------------------------------------------------------
echo ""
echo "--- Running TC02: Device independence & capacity module parameter ---"
tc02_rc=0
if ! "$TEST_BIN" tc02_isolation; then
    tc02_rc=1
fi
if [ "$tc02_rc" -eq 0 ]; then
    if ! load_module 256 || ! "$TEST_BIN" tc02_capacity 256; then
        tc02_rc=1
    fi
fi
if [ "$tc02_rc" -eq 0 ]; then
    if ! load_module "" || ! "$TEST_BIN" tc02_capacity 4096; then
        tc02_rc=1
    fi
fi
record_result "TC02" "Independent device states and capacity parameter (256 and default 4096)" "$tc02_rc"

# Ensure default capacity=4096 is loaded for remaining tests
load_module "" >/dev/null 2>&1 || true

# ------------------------------------------------------------------
# TC03 .. TC13: Core stream, read/write, blocking, atomic, nonblock, signal, EFAULT, poll
# ------------------------------------------------------------------
run_c_tc() {
    local id="$1"
    local desc="$2"
    shift 2
    echo ""
    echo "--- Running $id: $desc ---"
    "$TEST_BIN" "$@"
    local rc=$?
    record_result "$id" "$desc" "$rc"
}

run_c_tc "TC03" "stream_open(): lseek() returns -ESPIPE" tc03
run_c_tc "TC04" "read() FIFO order, deletion on read, ring-buffer wrap-around" tc04 4096
run_c_tc "TC05" "read() sleeps when empty with open writer until data arrives" tc05
run_c_tc "TC06" "read() returns 0 (EOF) when empty and no writer open" tc06
run_c_tc "TC07" "write() stores as many bytes as fit when free space available" tc07 4096
run_c_tc "TC08" "write() sleeps when buffer full until reader frees space" tc08 4096
run_c_tc "TC09" "write() <= 64 bytes is atomic and never interleaved" tc09 4096
run_c_tc "TC10" "O_NONBLOCK read()/write() returns -EAGAIN instead of sleeping" tc10 4096
run_c_tc "TC11" "Sleeping read()/write() interrupted by signal (-ERESTARTSYS -> EINTR)" tc11 4096
run_c_tc "TC12" "Invalid user pointers return -EFAULT without changing buffer" tc12 4096
run_c_tc "TC13" "poll() reports readable/writable/HUP accurately and wakes waiters" tc13 4096

# ------------------------------------------------------------------
# TC14: rmmod refused while open; clean removal after close
# ------------------------------------------------------------------
echo ""
echo "--- Running TC14: rmmod busy rejection & clean module unload ---"
tc14_rc=0
# Hold /dev/sbpipe0 open in a background subshell
( exec 3<>/dev/sbpipe0; sleep 30 ) &
HOLDER_PID=$!
sleep 0.3

if rmmod sbpipe 2>/dev/null; then
    echo "FAIL: rmmod succeeded while /dev/sbpipe0 was still open!"
    tc14_rc=1
else
    echo "PASS: rmmod correctly refused while /dev/sbpipe0 is open"
fi

kill "$HOLDER_PID" 2>/dev/null || true
wait "$HOLDER_PID" 2>/dev/null || true
sleep 0.2

if [ "$tc14_rc" -eq 0 ]; then
    if ! rmmod sbpipe; then
        echo "FAIL: rmmod failed after all file descriptors were closed"
        tc14_rc=1
    else
        sleep 0.2
        if [ -e /dev/sbpipe0 ] || [ -e /dev/sbpipe1 ] || [ -d /sys/class/sbpipe ] || \
           lsmod | awk '{print $1}' | grep -qx sbpipe || \
           grep -qw sbpipe /proc/devices; then
            echo "FAIL: leftover device nodes, sysfs class, or /proc/devices entries after rmmod"
            tc14_rc=1
        else
            echo "PASS: module unloaded cleanly with zero leftover resources"
        fi
    fi
fi
record_result "TC14" "rmmod refused while file open; clean teardown after closing" "$tc14_rc"

# Reload cleanly for TC15 stress test
load_module "" >/dev/null 2>&1 || true

# ------------------------------------------------------------------
# TC15: Multi-threaded Stress Test (4W + 4R, >= 60s)
# ------------------------------------------------------------------
run_c_tc "TC15" "4-writer / 4-reader self-verifying stress test (${STRESS_SECONDS}s)" tc15 "$STRESS_SECONDS"

# Unload cleanly at the end so final teardown is also logged in dmesg
unload_if_loaded

# ------------------------------------------------------------------
# TC16: Kernel dmesg check (zero oops, BUG, WARNING, Call Trace, debug alerts)
# ------------------------------------------------------------------
echo ""
echo "--- Running TC16: Kernel dmesg health check ---"
DMESG_NEW=$(dmesg | tail -n +"$((DMESG_BEFORE_LINES + 1))")
BAD_DMESG=$(printf '%s\n' "$DMESG_NEW" | grep -E \
    'BUG:|Oops:|WARNING:|Call Trace:|sleeping function called from invalid context|possible deadlock|KASAN:|lockdep|general protection fault|Unable to handle kernel|Internal error:|kernel BUG at' \
    || true)

if [ -n "$BAD_DMESG" ]; then
    echo "FAIL: Critical kernel warnings/errors detected in dmesg:"
    echo "$BAD_DMESG"
    tc16_rc=1
else
    echo "PASS: No oops, BUG, WARNING, Call Trace, or debug alerts in dmesg"
    tc16_rc=0
fi
record_result "TC16" "dmesg clean (zero oops/BUG/WARNING/kernel debug alerts)" "$tc16_rc"

echo ""
log_header "Test Summary: PASS=${PASS_COUNT}  FAIL=${FAIL_COUNT}  TOTAL=$((PASS_COUNT + FAIL_COUNT))"

if [ "$FAIL_COUNT" -ne 0 ]; then
    exit 1
fi
exit 0

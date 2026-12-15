#!/usr/bin/env bash
set -u

STRESS_SECONDS="${1:-60}"
LOG_FILE="test_run.log"
DMESG_FILE="dmesg_run.log"
OVERALL_FAIL=0

run_all() {
	echo "============================================================"
	echo "  SBPIPE AUTOMATED TEST SUITE (TC01 - TC16)"
	echo "  Kernel: $(uname -r) | CPUs: $(nproc) | Date: $(date)"
	echo "============================================================"

	sudo dmesg -C
	sudo rmmod sbpipe 2>/dev/null || true

	TC01_OK=1
	if sudo insmod sbpipe.ko capacity=0 2>/dev/null; then
		echo "[TC01] FAIL - capacity=0 was unexpectedly accepted"
		sudo rmmod sbpipe 2>/dev/null || true
		TC01_OK=0
	fi
	if [ "$TC01_OK" -eq 1 ]; then
		sudo insmod sbpipe.ko || TC01_OK=0
		CAP_DEF=$(cat /sys/module/sbpipe/parameters/capacity 2>/dev/null || echo "err")
		[ "$CAP_DEF" = "4096" ] || TC01_OK=0
		[ -c /dev/sbpipe0 ] && [ -c /dev/sbpipe1 ] || TC01_OK=0
		[ -d /sys/class/sbpipe/sbpipe0 ] && [ -d /sys/class/sbpipe/sbpipe1 ] || TC01_OK=0
		grep -q "sbpipe" /proc/devices || TC01_OK=0
		sudo rmmod sbpipe || TC01_OK=0
	fi
	if [ "$TC01_OK" -eq 1 ]; then
		sudo insmod sbpipe.ko capacity=1024 || TC01_OK=0
		CAP_CUST=$(cat /sys/module/sbpipe/parameters/capacity 2>/dev/null || echo "err")
		[ "$CAP_CUST" = "1024" ] || TC01_OK=0
		sudo rmmod sbpipe || TC01_OK=0
	fi
	if [ "$TC01_OK" -eq 1 ]; then
		echo "[TC01] PASS - Module params (default=4096, custom=1024, reject=0) and auto /dev/sbpipe0,1"
	else
		echo "[TC01] FAIL - Module load/device creation check failed"
		OVERALL_FAIL=1
	fi

	sudo insmod sbpipe.ko capacity=64
	sudo chmod 666 /dev/sbpipe0 /dev/sbpipe1
	if ! ./test_suite; then
		OVERALL_FAIL=1
	fi

	TC14_OK=1
	exec 3< /dev/sbpipe0
	if sudo rmmod sbpipe 2>/dev/null; then
		echo "[TC14] FAIL - rmmod succeeded while file was still open"
		TC14_OK=0
	fi
	exec 3<&-
	if ! sudo rmmod sbpipe; then
		echo "[TC14] FAIL - rmmod failed after closing all files"
		TC14_OK=0
	fi
	if [ -e /dev/sbpipe0 ] || [ -e /dev/sbpipe1 ] || [ -d /sys/class/sbpipe ] || grep -q "sbpipe" /proc/devices; then
		echo "[TC14] FAIL - leftover device/class/proc entries after rmmod"
		TC14_OK=0
	fi
	if [ "$TC14_OK" -eq 1 ]; then
		echo "[TC14] PASS - rmmod refused while open; cleanly removed devices/class/major after close"
	else
		OVERALL_FAIL=1
	fi

	sudo insmod sbpipe.ko capacity=4096
	sudo chmod 666 /dev/sbpipe0 /dev/sbpipe1
	if ! ./test_stress "$STRESS_SECONDS"; then
		OVERALL_FAIL=1
	fi
	if ! sudo rmmod sbpipe; then
		echo "[TC15] FAIL - rmmod failed after stress test"
		OVERALL_FAIL=1
	fi

	sudo dmesg > "$DMESG_FILE"
	BAD_LOGS=$(grep -Ei 'Oops:|BUG:|WARNING:|Call Trace:|scheduling while atomic|KASAN:' "$DMESG_FILE" || true)
	if [ -z "$BAD_LOGS" ]; then
		echo "[TC16] PASS - dmesg clean (no Oops, BUG, WARNING, KASAN or lock/sleep warnings)"
	else
		echo "[TC16] FAIL - Kernel warnings/errors found in dmesg:"
		echo "$BAD_LOGS"
		OVERALL_FAIL=1
	fi

	echo "============================================================"
	if [ "$OVERALL_FAIL" -eq 0 ]; then
		echo "  FINAL RESULT: ALL TESTS PASSED (exit code 0)"
	else
		echo "  FINAL RESULT: ONE OR MORE TESTS FAILED (exit code 1)"
	fi
	echo "  Logs saved: $LOG_FILE, $DMESG_FILE"
	echo "============================================================"
	return "$OVERALL_FAIL"
}

run_all 2>&1 | tee "$LOG_FILE"
exit "${PIPESTATUS[0]}"
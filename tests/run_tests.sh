#!/usr/bin/env bash
set -euo pipefail

STRESS_SEC="${1:-60}"
CAPACITY="${2:-4096}"
KO_PATH="$HOME/sbpipe.ko"
FAIL=0

verify_unloaded_clean() {
    local ok=1
    if lsmod | grep -q '^sbpipe '; then
        echo "  [FAIL] Module sbpipe still listed in lsmod!"
        ok=0
    fi
    if [ -e /dev/sbpipe0 ] || [ -e /dev/sbpipe1 ]; then
        echo "  [FAIL] Device node(s) /dev/sbpipe* still exist after rmmod!"
        ok=0
    fi
    if [ -d /sys/class/sbpipe_class ]; then
        echo "  [FAIL] /sys/class/sbpipe_class still exists after rmmod!"
        ok=0
    fi
    if grep -qw 'sbpipe' /proc/devices; then
        echo "  [FAIL] sbpipe major still registered in /proc/devices after rmmod!"
        ok=0
    fi

    if [ "${ok}" -eq 1 ]; then
        echo "  [PASS] Module unloaded cleanly (no /dev/sbpipe*, /sys/class/sbpipe_class, or /proc/devices leftovers)."
        return 0
    fi
    return 1
}

echo "  sbpipe Automated Verification Suite"
echo "  Kernel: $(uname -rm) | CPUs: $(nproc) | Stress: ${STRESS_SEC}s | Capacity: ${CAPACITY}"

# 0. Clean state & clear kernel ring buffer for pristine dmesg capture
if lsmod | grep -q '^sbpipe '; then
    sudo rmmod sbpipe
fi
sudo dmesg -C

# 1. Verify capacity module parameter (invalid <64, custom 256, and default/target)
echo "[STEP 1] Verifying module parameter capacity & loading sbpipe.ko..."
if sudo insmod "${KO_PATH}" capacity=32 2>/dev/null; then
    echo "  [FAIL] insmod unexpectedly accepted capacity=32 (< 64)!"
    sudo rmmod sbpipe || true
    FAIL=1
else
    echo "  [PASS] insmod correctly rejected capacity=32 (< 64)."
fi

sudo insmod "${KO_PATH}" capacity=256
sudo chmod 666 /dev/sbpipe0 /dev/sbpipe1
if ! timeout 15s "$HOME/test_sbpipe" --check-cap 256; then
    FAIL=1
fi
if ! sudo rmmod sbpipe; then
    echo "  [FAIL] rmmod failed after capacity=256 check!"
    FAIL=1
elif ! verify_unloaded_clean; then
    FAIL=1
fi

if [ "${CAPACITY}" -eq 4096 ]; then
    echo "  Loading sbpipe.ko with default capacity (no param -> expected 4096)..."
    sudo insmod "${KO_PATH}"
else
    echo "  Loading sbpipe.ko with capacity=${CAPACITY}..."
    sudo insmod "${KO_PATH}" capacity="${CAPACITY}"
fi
sudo chmod 666 /dev/sbpipe0 /dev/sbpipe1
ls -l /dev/sbpipe0 /dev/sbpipe1

# 2. Functional & edge-case tests
echo "[STEP 2] Running functional & edge-case tests..."
if ! timeout 30s "$HOME/test_sbpipe" "${CAPACITY}"; then
    FAIL=1
fi

# 3. Verify rmmod refuses to unload while a file is open, and leaves nothing behind after close
echo "[STEP 3] Verifying rmmod safety while file descriptor is open..."
exec 3< /dev/sbpipe0
if sudo rmmod sbpipe 2>/dev/null; then
    echo "  [FAIL] rmmod unexpectedly succeeded while /dev/sbpipe0 was open!"
    FAIL=1
else
    echo "  [PASS] rmmod correctly refused while /dev/sbpipe0 is open."
fi
exec 3<&-

if ! sudo rmmod sbpipe; then
    echo "  [FAIL] rmmod failed after closing file descriptor!"
    FAIL=1
elif ! verify_unloaded_clean; then
    FAIL=1
fi

# 4. Reload module and run multi-threaded stress tests (aligned & unaligned ring capacity)
echo "[STEP 4a] Reloading sbpipe.ko (capacity=${CAPACITY}) and running ${STRESS_SEC}s stress test (4R + 4W)..."
sudo insmod "${KO_PATH}" capacity="${CAPACITY}"
sudo chmod 666 /dev/sbpipe0 /dev/sbpipe1

if ! "$HOME/stress_sbpipe" /dev/sbpipe0 "${STRESS_SEC}"; then
    FAIL=1
fi

if ! sudo rmmod sbpipe; then
    echo "  [FAIL] rmmod failed after STEP 4a!"
    FAIL=1
elif ! verify_unloaded_clean; then
    FAIL=1
fi

UNALIGNED_SEC=$(( STRESS_SEC < 15 ? STRESS_SEC : 15 ))
echo "[STEP 4b] Reloading sbpipe.ko with unaligned capacity=1000 (1000 % 64 = 40) for ${UNALIGNED_SEC}s stress test..."
sudo insmod "${KO_PATH}" capacity=1000
sudo chmod 666 /dev/sbpipe0 /dev/sbpipe1

if ! "$HOME/stress_sbpipe" /dev/sbpipe0 "${UNALIGNED_SEC}"; then
    FAIL=1
fi

# 5. Unload module cleanly and verify zero leftovers
echo "[STEP 5] Unloading sbpipe.ko..."
if ! sudo rmmod sbpipe; then
    echo "  [FAIL] rmmod failed at STEP 5!"
    FAIL=1
elif ! verify_unloaded_clean; then
    FAIL=1
fi

# 6. Inspect dmesg for kernel errors, lockdep warnings, atomic sleep bugs
echo "[STEP 6] Inspecting kernel dmesg..."
DMESG_OUT="$(dmesg)"
echo "${DMESG_OUT}"

if echo "${DMESG_OUT}" | grep -iE "BUG:|WARNING:|Oops:|Call Trace:|lockdep|sleeping function|INFO: possible|panic|general protection"; then
    echo "  [FAIL] Kernel warning/bug detected in dmesg!"
    FAIL=1
else
    echo "  [PASS] Kernel dmesg is completely clean (0 BUG/WARNING/lockdep)."
fi

echo "============================================================"
if [ "${FAIL}" -eq 0 ]; then
    echo "  ALL TESTS PASSED SUCCESSFULLY"
    exit 0
else
    echo "  SOME TESTS FAILED"
    exit 1
fi

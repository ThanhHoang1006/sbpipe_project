#!/usr/bin/env bash
set -euo pipefail

STRESS_SEC="${1:-60}"
CAPACITY="${2:-4096}"
KO_PATH="$HOME/sbpipe.ko"
FAIL=0

echo "  sbpipe Automated Verification Suite"
echo "  Kernel: $(uname -rm) | CPUs: $(nproc) | Stress: ${STRESS_SEC}s"

# 0. Clean state & clear kernel ring buffer for pristine dmesg capture
if lsmod | grep -q '^sbpipe '; then
    sudo rmmod sbpipe
fi
sudo dmesg -C

# 1. Load module
echo "[STEP 1] Loading sbpipe.ko (capacity=${CAPACITY})..."
sudo insmod "${KO_PATH}" capacity="${CAPACITY}"
sudo chmod 666 /dev/sbpipe0 /dev/sbpipe1
ls -l /dev/sbpipe0 /dev/sbpipe1

# 2. Functional & edge-case tests
echo "[STEP 2] Running functional & edge-case tests..."
if ! "$HOME/test_sbpipe"; then
    FAIL=1
fi

# 3. Verify rmmod refuses to unload while a file is open
echo "[STEP 3] Verifying rmmod safety while file descriptor is open..."
exec 3< /dev/sbpipe0
if sudo rmmod sbpipe 2>/dev/null; then
    echo "  [FAIL] rmmod unexpectedly succeeded while /dev/sbpipe0 was open!"
    FAIL=1
else
    echo "  [PASS] rmmod correctly refused while /dev/sbpipe0 is open."
fi
exec 3<&-

sudo rmmod sbpipe
echo "  [PASS] rmmod succeeded after closing all file descriptors."

# 4. Reload module and run multi-threaded stress test
echo "[STEP 4] Reloading sbpipe.ko and running ${STRESS_SEC}s stress test (4R + 4W)..."
sudo insmod "${KO_PATH}" capacity="${CAPACITY}"
sudo chmod 666 /dev/sbpipe0 /dev/sbpipe1

if ! "$HOME/stress_sbpipe" /dev/sbpipe0 "${STRESS_SEC}"; then
    FAIL=1
fi

# 5. Unload module cleanly
echo "[STEP 5] Unloading sbpipe.ko..."
sudo rmmod sbpipe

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

#!/bin/sh
# Boot test.iso in QEMU without a window, let the kernel run
# /tests/selftest.sh, and report whether it passed. Used by `make test`.
#   tests/run-selftest.sh LOGFILE QEMU-ARGUMENTS...
# QEMU's isa-debug-exit device turns the kernel's verdict into QEMU's exit
# code: 1 means every line passed, 3 means one failed. Anything else
# (124 from timeout, 0 from a crash or reboot) is a failure too.
# A run takes 220 to 290 s on GitHub's machines (2026-12-30), more with KVM than without.
log=$1
shift
timeout "${SELFTEST_TIMEOUT:-420}" qemu-system-x86_64 "$@" > "$log" 2>&1
code=$?
cat "$log"
echo
if [ "$code" -eq 1 ] && grep -q "selftest: PASS" "$log"; then
    echo "Self-test passed."
    exit 0
fi
case $code in
    3)   if grep -q "INOS KERNEL PANIC" "$log"; then
             echo "Self-test FAILED: the kernel panicked:"
             sed -n '/INOS KERNEL PANIC/,$p' "$log"
             exit 1
         fi
         echo "Self-test FAILED: these lines did not succeed:"
         grep "selftest: FAILED" "$log" ;;
    124) echo "Self-test FAILED: QEMU did not finish in ${SELFTEST_TIMEOUT:-420} s (hang?)" ;;
    *)   echo "Self-test FAILED: QEMU exited with code $code (crash or reboot?)" ;;
esac
exit 1

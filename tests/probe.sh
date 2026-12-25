#!/bin/bash
# temporary: self-test under KVM; where does the guest triple fault, if it does?
T=/sys/kernel/tracing
sudo sh -c "echo 2048 > $T/buffer_size_kb; echo 1 > $T/events/kvm/kvm_exit/enable; echo 1 > $T/events/kvm/kvm_inj_virq/enable; echo 1 > $T/events/kvm/kvm_msr/enable; echo 'traceoff if exit_reason == 0x7f' > $T/events/kvm/kvm_exit/trigger; echo 1 > $T/tracing_on"
SELFTEST_TIMEOUT=200 make MKE2FS=$MKE2FS TESTCPUS=$SMP KVM=1 TESTCPU="$CPU -accel kvm" selftest > /tmp/out.txt 2>&1
sudo sh -c "echo 0 > $T/tracing_on"
grep -E "Local APIC timer|selftest: |PANIC|\[kernel\]" build/test.log
tail -3 /tmp/out.txt
echo "==== tail"; tail -12 build/test.log
echo "==== before failures"; grep -B12 "selftest: FAILED" build/test.log
sudo cat $T/trace > /tmp/trace.txt
echo "==== deadline"; grep -c "msr_write 6e0" /tmp/trace.txt; grep -A6 "msr_write 6e0" /tmp/trace.txt | head -20 | cut -c1-150
echo "==== shutdown"
L=$(grep -n "reason shutdown" /tmp/trace.txt | head -1 | cut -d: -f1)
head -n ${L:-0} /tmp/trace.txt | tail -40 | cut -c40-190 | tee /tmp/last.txt
grep -oE "0xffffffff[0-9a-f]{8}" /tmp/last.txt | sort -u | addr2line -f -a -e build/kernel | paste - - - | head -40
true

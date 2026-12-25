#!/bin/bash
# temporary: where does the guest triple fault?
ELF=$1
T=/sys/kernel/tracing
sudo sh -c "echo 8192 > $T/buffer_size_kb; echo 1 > $T/events/kvm/kvm_exit/enable; echo 1 > $T/events/kvm/kvm_inj_virq/enable; echo 1 > $T/events/kvm/kvm_msr/enable; echo 1 > $T/events/kvm/kvm_inj_exception/enable; echo 1 > $T/tracing_on"
make MKE2FS=$MKE2FS TESTCPUS=$SMP KVM=1 TESTCPU="qemu64,+smep,+smap,+rdrand,+fsgsbase,$CPU -accel kvm -monitor unix:/tmp/mon,server,nowait -no-shutdown" selftest > /tmp/out.txt 2>&1 &
for i in $(seq 60); do sleep 0.5; grep -q "selftest> " build/test.log 2>/dev/null && break; done
sleep 6
sudo sh -c "echo 0 > $T/tracing_on"
tail -5 build/test.log
echo "==== status"
mon() { python3 - "$1" <<'P'
import socket,sys,time
s=socket.socket(socket.AF_UNIX); s.connect("/tmp/mon"); s.settimeout(1.5)
def rd():
    o=b""
    try:
        while True:
            d=s.recv(65536)
            if not d: break
            o+=d
    except Exception: pass
    return o.decode(errors="replace")
rd()
for c in sys.argv[1].split(";"):
    s.sendall(c.encode()+b"\n"); print(rd().replace("\r",""))
P
}
mon "info status;info registers -a" | grep -vE "XMM|FPR|DR[0-9]"
echo "==== last exits"
sudo cat $T/trace > /tmp/trace.txt; wc -l /tmp/trace.txt
grep -n -i "shutdown" /tmp/trace.txt | head
L=$(grep -n -i "reason shutdown" /tmp/trace.txt | head -1 | cut -d: -f1)
head -n ${L:-0} /tmp/trace.txt | tail -60 | cut -c1-230 > /tmp/last.txt; cat /tmp/last.txt
echo "==== symbols"
grep -oE "0xffffffff[0-9a-f]{8}" /tmp/last.txt | sort -u | addr2line -f -a -e $ELF | paste - - - | head -60
kill %1; pkill qemu; true

# Succeeds if this machine has only one CPU (some of selftest.sh needs two).
[ "$(grep -c "timer irqs" /proc/cpuinfo)" = 1 ]

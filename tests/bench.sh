# What make bench runs in the machine, in place of root/tests/selftest.sh;
# tests/benchmark.py reads the numbers. Only commands that main has had for a
# while: the same lines run on the version it is compared with.
bench
bench alloc
bench pages
run sysbench
run libctest bench
run mmaptest
run spawnbench
run pipebench
run diskbench /tmp 4
run diskbench /home 4
run diskbench /fat 2
run diskbench /mnt/vda1 2

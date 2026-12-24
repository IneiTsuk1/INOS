# /dev/volume, for selftest.sh: the kernel's shell cannot write to a device.
echo 40 > /dev/volume
cat /dev/volume
echo 101 > /dev/volume || echo refused
echo loud > /dev/volume || echo refused
cat /dev/volume

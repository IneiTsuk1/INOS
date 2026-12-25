# What tests/usbtest.py (make usbtest) runs while it pulls sticks out:
#   usb.sh hold FILE     keep FILE open, and read it once its disk is gone
#   usb.sh busy DIR      write, map and delete files in DIR until its disk is gone
#   usb.sh ids DIR       who a set-user-id program of root's in DIR runs as for guest
# The last line begins with "usb: ".
case $1 in
hold)
    (
        while [ -e "$2" ]; do sleep 1; done
        if cat > /dev/null 2>&1; then echo "usb: read a disk that is not there"; else echo "usb: an open file fails"; fi
    ) < "$2"
    ;;
busy)
    filestress "$2" 1000 4 > /dev/null 2>&1 &
    jobs=$!
    (while [ -d "$2" ]; do mmaptest file "$2"; done) > /dev/null 2>&1 &
    jobs="$jobs $!"
    (while [ -d "$2" ]; do diskbench "$2" 1; done) > /dev/null 2>&1 &
    jobs="$jobs $!"
    echo "usb: busy"
    for j in $jobs; do wait $j; done
    echo "usb: all have ended"
    ;;
ids)
    cp /bin/id "$2/id-test" && chmod 4755 "$2/id-test"
    echo "usb: runs as $(su -c "$2/id-test -un" guest)"
    rm "$2/id-test"
    ;;
esac

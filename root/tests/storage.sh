# Loads the disks for tests/storagetest.py (make storagetest):
#   storage.sh together    fattest and diskbench on every disk at once, then
#                          fattest's files are read back
#   storage.sh keep        files that must survive a crash, then sync
#   storage.sh kept        are they still there, as they were?
#   storage.sh churn       write, rename and delete until the end
#   storage.sh clean       remove what churn left
# With -h in front, only two of the disks.
# The last line says "storage: all well" or "storage: something is wrong".
disks="/home /fat /mnt/vda1 /mnt/sda1 /mnt/nvme0 /mnt/usb0p1 /mnt/nvme1p1 /mnt/vdb"
if [ "$1" = -h ]; then disks="/home /mnt/sda1"; shift; fi
what=$1
wrong=0

case $what in
together)
    jobs=
    for d in $disks; do
        fattest "$d" > /dev/null &
        jobs="$jobs $!"
        diskbench "$d" 1 > /dev/null &
        jobs="$jobs $!"
    done
    for j in $jobs; do
        wait $j || wrong=$((wrong + 1))
    done
    sync || wrong=1
    for d in $disks; do
        fattest verify "$d" > /dev/null || wrong=$((wrong + 1))
    done
    ;;
keep)
    for d in $disks; do
        mkdir "$d/kept" || wrong=1
        seq 1 5000 > "$d/kept/numbers.txt" || wrong=1
        echo "still here" > "$d/kept/a small file.txt" || wrong=1
    done
    sync || wrong=1
    ;;
kept)
    for d in $disks; do
        [ "$(cat "$d/kept/a small file.txt")" = "still here" ] || wrong=1
        [ "$(wc -l < "$d/kept/numbers.txt")" -eq 5000 ] || wrong=1
        [ "$(tail -n 1 "$d/kept/numbers.txt")" = 5000 ] || wrong=1
    done
    ;;
churn)
    n=0
    for d in $disks; do mkdir "$d/churn"; done
    for d in $disks; do                         # and a big file that grows, over and over
        (while true; do diskbench "$d/churn" 1 > /dev/null; done) &
    done
    echo "storage: churning"
    while true; do
        for d in $disks; do
            seq 1 $((n % 7 * 300 + 1)) > "$d/churn/new.txt"
            mv "$d/churn/new.txt" "$d/churn/file$((n % 20)).txt"
            rm -f "$d/churn/file$(((n + 9) % 20)).txt"
            mkdir "$d/churn/d$n"
            rmdir "$d/churn/d$n"
        done
        n=$((n + 1))
    done
    ;;
clean)
    for d in $disks; do                         # not there: the crash came before the first commit
        if [ -e "$d/churn" ]; then rm -r "$d/churn" || wrong=1; fi
    done
    ;;
*)
    wrong=1
    ;;
esac

if [ $wrong = 0 ]; then echo "storage: all well"; else echo "storage: something is wrong"; fi
exit $wrong

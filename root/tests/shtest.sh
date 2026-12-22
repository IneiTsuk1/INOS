# The shell's own test (run by the self-test as "run sh /tests/shtest.sh"):
# its language, and the tools in /bin working together through real
# pipes. Prints each failure; exits with how many there were.
pass=0
fail=0
check() {
    if [ "$1" = "$2" ]; then
        pass=$((pass + 1))
    else
        echo "  FAILED: $3: got [$1], want [$2]"
        fail=$((fail + 1))
    fi
}

# Words, quotes and parameters
x=5
y="a  b"
check "$x [$y]" "5 [a  b]" "quoted variables"
check "$(echo $y)" "a b" "unquoted ones are split"
check 'single $x' 'single $x' "single quotes"
check "a\"b\$x" 'a"b$x' "backslashes in double quotes"
check "${nothing:-fallback}/${x:+yes}/${#y}" "fallback/yes/4" "\${:-} \${:+} \${#}"
path=/usr/lib/libc.tar.gz
check "${path##*/} ${path%.gz} ${path%%.*}" "libc.tar.gz /usr/lib/libc.tar /usr/lib/libc" "\${##} \${%} \${%%}"
check "$((x * 3 + 1)) $(( (7 + 1) / 2 )) $((x > 3 && x < 9))" "16 4 1" "arithmetic"
i=0
i=$((i += 5))
check "$i" "5" "arithmetic assignment"
check "$(echo outer $(echo inner))" "outer inner" "nested \$(...)"
check "`echo old style`" "old style" "backquotes"
set -- one "two three" four
check "$#|$1|$2" "3|one|two three" "set --"
n=0
for word in "$@"; do n=$((n + 1)); done
check "$n" "3" "\"\$@\" keeps the words"
shift 2
check "$*" "four" "shift"

# Control flow
if [ $x -eq 5 ]; then r=eq; elif [ $x -gt 5 ]; then r=gt; else r=lt; fi
check "$r" "eq" "if/elif/else"
r=""
for i in 1 2 3 4 5; do
    [ $i = 2 ] && continue
    [ $i = 4 ] && break
    r="$r$i"
done
check "$r" "13" "for with continue and break"
n=0
while [ $n -lt 10 ]; do n=$((n + 1)); done
check "$n" "10" "while"
n=0
until [ $n -ge 3 ]; do n=$((n + 1)); done
check "$n" "3" "until"
kind() {
    case "$1" in
    *.c|*.h) echo source ;;
    [0-9]*) echo number ;;
    *) echo other ;;
    esac
}
check "$(kind main.c) $(kind 42x) $(kind README)" "source number other" "case with patterns"
fact() {
    if [ $1 -le 1 ]; then echo 1; else echo $(($1 * $(fact $(($1 - 1))))); fi
}
check "$(fact 6)" "720" "a recursive function"
early() { return 4; echo never; }
early
check "$?" "4" "return gives the status"
true && r=and || r=or
check "$r" "and" "&& and ||"
! false
check "$?" "0" "! inverts"
v=$(exit 3)
check "$?" "3" "\$? of a command substitution"
check "$(sh -c 'echo $0 $1' name arg)" "name arg" "sh -c with \$0 and \$1"
check "$(sh -e -c 'false; echo no' ; echo $?)" "1" "set -e stops at a failure"

# Redirections and here-documents
dir=/tmp/shtest-dir
rm -rf $dir
mkdir -p $dir/sub/deeper
echo first > $dir/f.txt
echo second >> $dir/f.txt
check "$(cat < $dir/f.txt | wc -l)" "2" "> >> <"
check "$(ls /nonexistent 2>&1 >/dev/null | wc -l)" "1" "2>&1 then >/dev/null"
{ echo one; echo two; } > $dir/g.txt
check "$(cat $dir/g.txt)" "one
two" "a group's output"
count=0
while read line; do count=$((count + 1)); done < $dir/f.txt
check "$count" "2" "while read < file"
name=world
cat > $dir/h.txt <<END
hello $name
  \$kept
END
check "$(cat $dir/h.txt)" "hello world
  \$kept" "a here-document"
check "$(cat <<'END'
no $expansion
END
)" 'no $expansion' "a quoted here-document"

# The tools, joined by pipes
check "$(seq 1 100 | grep 5 | wc -l)" "19" "seq | grep | wc"
check "$(seq 10 | sort -rn | head -n 3 | MARK=1 cat)" "10
9
8" "sort -rn | head"
check "$(MARK=2 echo 'b
a
b
c
a' | sort | uniq -c | wc -l)" "3" "sort | uniq -c"
check "$(seq 5 | tail -n 2)" "4
5" "tail"
check "$(echo hello world | wc -w)" "2" "wc -w"
check "$(grep -c line $dir/f.txt; grep -n sec $dir/f.txt)" "0
2:second" "grep -c and -n"
check "$(echo Hello | grep -i hello)" "Hello" "grep -i"
check "$(MARK=3 echo 'ab
abc
xyz' | grep -E 'c$|^x')" "abc
xyz" "grep -E with | ^ \$"
check "$(echo abc | grep -v b; echo $?)" "1" "grep -v: no line, status 1"
cp $dir/f.txt $dir/sub/copy.txt
check "$(cat $dir/sub/copy.txt | head -n 1)" "first" "cp"
mv $dir/sub/copy.txt $dir/sub/deeper/moved.txt
check "$(ls $dir/sub/deeper)" "moved.txt" "mv and ls"
touch $dir/t1 $dir/t2
check "$(ls $dir | wc -l)" "6" "touch"
check "$(basename $dir/sub/deeper/moved.txt .txt) $(dirname $dir/sub/deeper/moved.txt)" \
      "moved $dir/sub/deeper" "basename, dirname"
echo tee-text | tee $dir/tee.txt > /dev/null
check "$(cat $dir/tee.txt)" "tee-text" "tee"
check "$(cat -n $dir/f.txt | head -n 1)" "     1	first" "cat -n"
cd $dir
check "$(echo *.txt)" "f.txt g.txt h.txt tee.txt" "wildcards, sorted"
check "$(echo s*/d*)" "sub/deeper" "wildcards in two parts"
check "$(echo nomatch*)" "nomatch*" "a wildcard that fits nothing"
cd /
[ -d $dir/sub ] && [ -f $dir/f.txt ] && [ ! -e $dir/missing ]
check "$?" "0" "test -d -f -e"
rm -r $dir
check "$(ls $dir > /dev/null 2>&1 || echo gone)" "gone" "rm -r"

# Pipes really run at once: head ends after 3 lines, and seq (which
# would count for ever) gets SIGPIPE.
check "$(seq 1 1000000000 | head -n 3)" "1
2
3" "an endless pipe stops"
sleep 0.1 &
bg=$!
wait $bg
check "$?" "0" "& and wait"

echo "shtest: $pass passed, $fail failed"
exit $fail

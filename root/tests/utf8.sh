# For tests/hwtest.py: a toolkit window with a text that is not ASCII.
# With "show": what a terminal makes of UTF-8.
if [ "$1" = show ]; then
    echo '┌──────────────────────────┐'
    echo '│ Grüße, señor! Çà et là   │'
    echo '│ Привет, мир  ½ € « » ±   │'
    echo '└──────────────────────────┘'
    sleep 30
else
    wintest ui 60 naïve
fi

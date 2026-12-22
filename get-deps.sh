#!/bin/sh
# Download the four things inos needs but does not keep in the repository:
#   limine-binary/        the Limine bootloader (built tool + boot files)
#   src/limine.h          the Limine boot protocol header
#   src/font8x16.h        the Spleen 8x16 font (BSD 2-clause, by Frederic
#                         Cambus), turned into C by tools/bdf_to_c.py
#   third_party/lua/      Lua 5.4's source (MIT licence, PUC-Rio), for /bin/lua
# Run it once from the repository's top folder: ./get-deps.sh
set -e
cd "$(dirname "$0")"

if [ ! -d limine-binary ]; then
    curl -L https://github.com/Limine-Bootloader/Limine/releases/latest/download/limine-binary.tar.gz | tar -xz
fi
make -C limine-binary

[ -f src/limine.h ] || curl -L -o src/limine.h \
    https://raw.githubusercontent.com/Limine-Bootloader/limine-protocol/trunk/include/limine.h
[ -f src/font8x16.h ] || make src/font8x16.h      # the Makefile knows where it comes from
[ -f third_party/lua/.fetched ] || make third_party/lua/.fetched

echo "Done. Now run: make run"

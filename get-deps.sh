#!/bin/sh
# Download the seven things inos needs but does not keep in the repository:
#   limine-binary/               the Limine bootloader (built tool + boot files)
#   kernel/core/limine.h         the Limine boot protocol header
#   kernel/drivers/console/font8x16.h
#                                the Spleen 8x16 font (BSD 2-clause, by Frederic
#                                Cambus), turned into C by tools/bdf_to_c.py
#   kernel/drivers/console/font8x16_more.h
#                                the same font's characters beyond ASCII
#   third_party/dejavu/          the DejaVu Sans font (free licence, by the DejaVu
#                                authors and Bitstream), for the desktop
#   third_party/lua/             Lua 5.4's source (MIT licence, PUC-Rio), for /bin/lua
#   third_party/mbedtls-*/       Mbed TLS (Apache 2.0, or GPL 2.0 or later), for https
#   third_party/certificates-*/  Mozilla's list of web authorities (MPL 2.0)
# Run it once from the repository's top folder: ./get-deps.sh
set -e
cd "$(dirname "$0")"

if [ ! -d limine-binary ]; then
    curl -L https://github.com/Limine-Bootloader/Limine/releases/latest/download/limine-binary.tar.gz | tar -xz
fi
make -C limine-binary

# The Makefile knows where the headers come from.
for header in kernel/core/limine.h kernel/drivers/console/font8x16.h kernel/drivers/console/font8x16_more.h; do
    [ -f "$header" ] || make "$header"
done
[ -f third_party/dejavu/DejaVuSans.ttf ] || make third_party/dejavu/DejaVuSans.ttf
[ -f third_party/lua/.fetched ] || make third_party/lua/.fetched
make tls-sources

echo "Done. Now run: make run"

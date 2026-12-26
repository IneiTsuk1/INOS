#!/bin/sh
# Make the keys that inos is signed with (docs/secure-boot.md).
#   tools/make_keys.sh DIR module       DIR/module.key: signs kernel modules
#   tools/make_keys.sh DIR secureboot   DIR/{PK,KEK,db}.{key,crt,cer}: for the firmware
# The .key files are private: they stay on this computer, and .gitignore keeps
# them out of git. A key that is there already is never replaced.
set -eu
dir=$1
umask 077
mkdir -p "$dir"

case $2 in
module)
    [ ! -e "$dir/module.key" ] || { echo "$dir/module.key is there already" >&2; exit 1; }
    openssl genpkey -quiet -algorithm RSA -pkeyopt rsa_keygen_bits:3072 -out "$dir/module.key.new"
    mv "$dir/module.key.new" "$dir/module.key"
    echo "Made $dir/module.key, which signs kernel modules. Keep it to yourself."
    ;;
secureboot)
    for name in PK KEK db; do
        [ ! -e "$dir/$name.key" ] || { echo "$dir/$name.key is there already" >&2; exit 1; }
    done
    # RSA-2048 with SHA-256 is what every UEFI firmware can check.
    for name in PK KEK db; do
        openssl req -new -x509 -newkey rsa:2048 -noenc -sha256 -days 3650 \
            -subj "/CN=inos Secure Boot $name/" -keyout "$dir/$name.key.new" -out "$dir/$name.crt" 2> /dev/null
        openssl x509 -in "$dir/$name.crt" -outform DER -out "$dir/$name.cer"
        mv "$dir/$name.key.new" "$dir/$name.key"
    done
    echo "Made the Secure Boot keys PK, KEK and db in $dir. Keep the .key files to yourself."
    ;;
*)
    echo "Usage: $0 DIR module|secureboot" >&2
    exit 2
    ;;
esac

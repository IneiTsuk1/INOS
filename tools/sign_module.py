#!/usr/bin/env python3
"""Sign a kernel module, or show the kernel the key (docs/modules.md).

    tools/sign_module.py sign KEY MODULE.o OUT.ko
    tools/sign_module.py header KEY         the public key as C, for kernel/module/module_key.h

A signed module is the ELF file, the signature, and a trailer of 16 bytes
(struct modsig_trailer in kernel/module/modsig.h). The signature is over the ELF file and
the trailer: RSA, PKCS #1 v1.5, SHA-256. OpenSSL does the signing.
Python's standard library only."""
import re, struct, subprocess, sys

MAGIC = b"INOSMOD1"


def openssl(*arguments, data=b""):
    return subprocess.run(["openssl", *arguments], input=data, stdout=subprocess.PIPE, check=True).stdout


def modulus(key):
    text = openssl("rsa", "-in", key, "-noout", "-modulus").decode()
    return bytes.fromhex(re.fullmatch(r"Modulus=([0-9A-F]+)\s*", text)[1])


def sign(key, source, out):
    with open(source, "rb") as f:
        elf = f.read()
    trailer = MAGIC + struct.pack("<II", len(modulus(key)), 0)
    signature = openssl("dgst", "-sha256", "-sign", key, data=elf + trailer)
    with open(out, "wb") as f:
        f.write(elf + signature + trailer)


def header(key):
    if "65537" not in openssl("rsa", "-in", key, "-noout", "-text").decode():
        sys.exit("sign_module: the key's exponent has to be 65537")
    n = modulus(key)
    print("/* The public half of the key that signs kernel modules. Made by\n"
          "   tools/sign_module.py from the private one, which is not in git. */\n"
          "#pragma once\n#include <stdint.h>\n\nstatic const uint8_t module_key_modulus[%d] = {" % len(n))
    for i in range(0, len(n), 16):
        print("    " + " ".join("0x%02x," % b for b in n[i:i + 16]))
    print("};")


if __name__ == "__main__":
    if len(sys.argv) == 5 and sys.argv[1] == "sign":
        sign(*sys.argv[2:])
    elif len(sys.argv) == 3 and sys.argv[1] == "header":
        header(sys.argv[2])
    else:
        sys.exit(__doc__)

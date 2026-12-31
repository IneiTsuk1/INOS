#!/usr/bin/env python3
"""Sign apps and make catalogues of them (docs/packages.md).

    tools/app_repository.py public KEY                the public key, for /etc/app-keys/NAME.pub
    tools/app_repository.py id KEY                    its id: an installed app's .signer
    tools/app_repository.py sign KEY IN.app OUT.app   sign a package
    tools/app_repository.py index KEY FOLDER [--serial N] [--expires YYYY-MM-DD]
                                                      write FOLDER/index, about the packages there

What is signed gets the signature and a trailer (struct appsign_trailer in
user/lib/system/appsign.h) behind it. The signature is over all that is before it, and
the trailer: RSA, PKCS #1 v1.5, SHA-256. OpenSSL does the signing.
Python's standard library only."""
import hashlib, io, os, struct, sys, tarfile, time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from sign_module import modulus, openssl

PACKAGE, INDEX = b"INOSAPP1", b"INOSREP1"
TRAILER = "<8s8sII"
# What the index says of an app: these lines of its manifest.
KEYS = ("id", "name", "version", "about", "permissions", "opens", "needs")


def signed(key, magic, data):
    n = modulus(key)
    trailer = struct.pack(TRAILER, magic, hashlib.sha256(n).digest()[:8], len(n), 0)
    return data + openssl("dgst", "-sha256", "-sign", key, data=data + trailer) + trailer


def is_signed(data):
    return data[-struct.calcsize(TRAILER):][:8] == PACKAGE


def write(path, data):
    """All of it or nothing: a web server may be reading the old one."""
    with open(path + ".new", "wb") as f:
        f.write(data)
    os.replace(path + ".new", path)


def public(key):
    if "65537" not in openssl("rsa", "-in", key, "-noout", "-text").decode():
        sys.exit("app_repository: the key's exponent has to be 65537")
    digits = modulus(key).hex()
    print("# The public half of a key that signs apps (docs/packages.md): RSA, the modulus.")
    for i in range(0, len(digits), 64):
        print(digits[i:i + 64])


def key_id(key):
    print(hashlib.sha256(modulus(key)).hexdigest())


def sign(key, source, out):
    with open(source, "rb") as f:
        data = f.read()
    if is_signed(data):
        sys.exit(f"app_repository: {source} is signed already")
    write(out, signed(key, PACKAGE, data))


def about(path):
    """A package's short name, and the lines of its manifest."""
    with open(path, "rb") as f:
        data = f.read()
    if not is_signed(data):
        sys.exit(f"app_repository: {path} is not signed")
    with tarfile.open(fileobj=io.BytesIO(data)) as tar:
        folder = tar.getnames()[0].split("/")[0]
        lines = tar.extractfile(folder + "/manifest").read().decode().splitlines()
    manifest = {}
    for line in lines:
        name, equals, value = line.partition("=")
        if equals and not line.lstrip().startswith("#"):
            manifest[name.strip()] = value.strip()
    return data, folder, manifest


def index(key, folder, *options):
    options = dict(zip(options[::2], options[1::2]))
    serial = int(options.pop("--serial", time.time()))
    expires = options.pop("--expires", None)
    if options:
        sys.exit(__doc__)
    out = ["# A catalogue of apps (docs/packages.md). Made by tools/app_repository.py.", f"serial = {serial}"]
    if expires:
        time.strptime(expires, "%Y-%m-%d")
        out.append(f"expires = {expires}")
    for name in sorted(os.listdir(folder)):
        if not name.endswith(".app"):
            continue
        data, app, manifest = about(os.path.join(folder, name))
        out += ["", f"package = {name}", f"app = {app}", f"size = {len(data)}", f"sha256 = {hashlib.sha256(data).hexdigest()}"]
        out += [f"{k} = {manifest[k]}" for k in KEYS if manifest.get(k)]
    write(os.path.join(folder, "index"), signed(key, INDEX, ("\n".join(out) + "\n").encode()))


if __name__ == "__main__":
    commands = {"public": (public, 1), "id": (key_id, 1), "sign": (sign, 3), "index": (index, 2)}
    command, least = commands.get(sys.argv[1] if len(sys.argv) > 1 else "", (None, 0))
    arguments = sys.argv[2:]
    if command is None or len(arguments) < least or (command is not index and len(arguments) != least) or \
            (command is index and len(arguments) % 2):
        sys.exit(__doc__)
    command(*arguments)

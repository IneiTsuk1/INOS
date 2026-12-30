#!/usr/bin/env python3
"""The packages and catalogues that packagetest (user/tests/packagetest.c) and
tests/upgradecrash.py install.

    make_packages.py OUT KEYS PROGRAM

OUT gets the folders v1 and v2 (catalogues, the second one newer), old (the
first one's apps with a lower serial number), expired, and single packages.
KEYS gets the key that signs them, and a stranger's. Every app is PROGRAM."""
import os
import shutil
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
TOOLS = os.path.join(HERE, "..", "tools")


def tool(*arguments, **more):
    return subprocess.run([os.path.join(TOOLS, arguments[0]), *arguments[1:]], check=True, **more)


def package(out, key, program, name, version, needs="", app_id=None):
    """OUT/NAME.app, signed if there is a key."""
    folder = f"{out}/{name}"
    os.makedirs(folder)
    with open(f"{folder}/manifest", "w") as f:
        f.write(f"id = {app_id or 'org.inos.test.' + name}\nname = {name.capitalize()}\nversion = {version}\n"
                f"about = Only a test\nprogram = app.elf\npermissions = files-read\n")
        if needs:
            f.write(f"needs = {needs}\n")
    shutil.copyfile(program, f"{folder}/app.elf")
    os.chmod(f"{folder}/app.elf", 0o755)
    plain = f"{out}/{name}.plain"
    subprocess.run(["tar", "--format=ustar", "--owner=0", "--group=0", "-C", out, "-cf", plain, name], check=True)
    shutil.rmtree(folder)
    if key:
        tool("app_repository.py", "sign", key, plain, f"{out}/{name}.app")
        os.remove(plain)
    else:
        os.rename(plain, f"{out}/{name}.app")


def main():
    out, keys, program = sys.argv[1:]
    for name in ("ours", "stranger"):
        tool("make_keys.sh", f"{keys}/{name}", "apps", stdout=subprocess.DEVNULL)
    ours, stranger = f"{keys}/ours/apps.key", f"{keys}/stranger/apps.key"

    def catalogue(name, *options):
        tool("app_repository.py", "index", ours, f"{out}/{name}", *options)

    base, both = "org.inos.test.testbase", "org.inos.test.testbase %s, inos 1.0"
    package(f"{out}/v1", ours, program, "testbase", "1.9")
    package(f"{out}/v1", ours, program, "testtool", "1.0", both % "1.5")
    package(f"{out}/v1", ours, program, "testlonely", "1.0", f"{base} 1.0, org.inos.test.nowhere")
    package(f"{out}/v1", ours, program, "testfuture", "1.0", "inos 99.0")
    catalogue("v1", "--serial", "100")
    package(f"{out}/v2", ours, program, "testbase", "1.10")
    package(f"{out}/v2", ours, program, "testtool", "2.0", both % "1.10")
    catalogue("v2", "--serial", "200")
    for name, options in (("old", ("--serial", "50")), ("expired", ("--serial", "300", "--expires", "2020-01-31"))):
        os.makedirs(f"{out}/{name}")
        shutil.copyfile(f"{out}/v1/testbase.app", f"{out}/{name}/testbase.app")
        catalogue(name, *options)
    package(f"{out}/unsigned", None, program, "testbase", "3.0")
    package(f"{out}/stranger", stranger, program, "testbase", "3.0")
    with open(f"{out}/test.pub", "wb") as f:
        tool("app_repository.py", "public", ours, stdout=f)


main()

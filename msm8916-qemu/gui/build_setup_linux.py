#!/usr/bin/env python3
"""Make redmi2-setup.run, one file that installs the phone on Linux.

Usage (in WSL/Linux): build_setup_linux.py [output folder]

Needs arm-none-eabi-gcc for the boot ROM substitute, so that the computer the
phone is installed on does not.
"""
import gzip, io, os, subprocess, sys, tarfile, tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
FILES = ["build.sh", "overlay", "patches", "gui/phone_app.pyw",
         "gui/linux.py", "gui/phone_gui.py", "gui/usb_link.py",
         "gui/connection.py", "gui/phones.py", "gui/index.html",
         "gui/setup_linux.py", "tests/phone.py", "tests/mkemmc.py"]


def clean(info):
    """The same files give the same setup, whoever makes it"""
    info.uid = info.gid = info.mtime = 0
    info.uname = info.gname = ""
    info.mode = 0o755 if info.isdir() else 0o644
    return info


def main():
    out = os.path.join(os.path.abspath(sys.argv[1] if len(sys.argv) > 1
                                       else ROOT), "redmi2-setup.run")
    data = io.BytesIO()
    with tempfile.TemporaryDirectory() as tmp:
        pbl = os.path.join(tmp, "pbl.elf")
        subprocess.check_call(
            ["bash", os.path.join(ROOT, "firmware/pbl/build.sh"), pbl])
        # The symbols contain random names of temporary files
        subprocess.check_call(["arm-none-eabi-strip", pbl])
        with gzip.GzipFile(fileobj=data, mode="wb", mtime=0) as z, \
                tarfile.open(fileobj=z, mode="w") as t:
            for name in FILES:
                t.add(os.path.join(ROOT, name), name, filter=clean)
            t.add(pbl, "firmware/pbl/pbl.elf", filter=clean)
    with open(os.path.join(HERE, "setup_linux.sh"), "rb") as f:
        head = f.read()
    if b"\r" in head:
        sys.exit("setup_linux.sh has Windows line ends")
    with open(out, "wb") as f:
        f.write(head + data.getvalue())
    os.chmod(out, 0o755)
    print(out, len(head) + len(data.getvalue()))


if __name__ == "__main__":
    main()

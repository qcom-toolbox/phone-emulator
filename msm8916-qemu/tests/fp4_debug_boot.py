#!/usr/bin/env python3
"""Makes a start image for the Fairphone 4 that lets ADB in as root.

Usage: fp4_debug_boot.py <boot.img> <lun0.img> <new image>

Android has a way to test systems that are not made for debugging: a file in
the start image, "force_debuggable", which only counts while the bootloader is
unlocked. Next to it are settings and a policy that lets ADB be root. This adds
the three to the phone's own start image; the policy is the one of the system in
lun0.img, with a few lines more. "fastboot boot" starts the result without
writing it to the phone.
"""
import gzip
import struct
import subprocess
import sys
from pathlib import Path

SECTOR = 512
BLOCK = 4096
SUPER_MAGIC = 0x616c4467
POLICY = "/system/etc/selinux/plat_sepolicy.cil"
SETTINGS = b"""ro.adb.secure=0
ro.debuggable=1
service.adb.root=1
persist.vendor.usb.config=adb
persist.sys.usb.config=adb
"""
ROOT_POLICY = b"""
(type su)
(roletype object_r su)
(roletype r su)
(typeattributeset domain (su))
(typeattributeset coredomain (su))
(typeattributeset mlstrustedsubject (su))
(typepermissive su)
(allow adbd su (process (dyntransition)))
(allow adbd self (process (setcurrent)))
(allow adbd su (unix_stream_socket (connectto)))
(allow domain su (fd (use)))
(allow domain su (process (sigchld)))
(allow domain su (fifo_file (read write getattr append ioctl)))
(allow domain su (unix_stream_socket (read write getattr connectto)))
(allow domain su (binder (call transfer)))
"""


def partition(disk, name):
    """Start in bytes of a partition of the phone"""
    disk.seek(BLOCK)
    header = disk.read(92)
    first, count, size = struct.unpack_from("<QII", header, 72)
    disk.seek(first * BLOCK)
    table = disk.read(count * size)
    for i in range(count):
        entry = table[i * size:(i + 1) * size]
        if entry[56:128].decode("utf-16-le").rstrip("\0") == name:
            return struct.unpack_from("<Q", entry, 32)[0] * BLOCK
    sys.exit(f"no partition {name}")


def logical_partition(disk, name):
    """The same for one in "super", which has to be in one piece"""
    start = partition(disk, "super")
    disk.seek(start + 4096)
    geometry = disk.read(52)
    magic, _ = struct.unpack_from("<II", geometry)
    size = struct.unpack_from("<I", geometry, 40)[0]
    if magic != SUPER_MAGIC:
        sys.exit("the system is not on the disk: fp4_disks.py --system")
    disk.seek(start + 3 * 4096)
    data = disk.read(size)
    header = struct.unpack_from("<I", data, 8)[0]
    tables = [struct.unpack_from("<III", data, 80 + 12 * i) for i in range(2)]
    offset, count, step = tables[0]
    for i in range(count):
        text, _, first, extents, _ = struct.unpack_from(
            "<36s4I", data, header + offset + i * step)
        if text.rstrip(b"\0").decode() == name:
            if extents != 1:
                sys.exit(f"{name} is in {extents} pieces")
            _, _, sector, _ = struct.unpack_from(
                "<QIQI", data, header + tables[1][0] + first * tables[1][2])
            return start + sector * SECTOR
    sys.exit(f"no partition {name}")


def read_file(image, offset, path):
    data = subprocess.run(["debugfs", "-R", f"cat {path}",
                           f"{image}?offset={offset}"], check=True,
                          stdout=subprocess.PIPE,
                          stderr=subprocess.DEVNULL).stdout
    if not data:
        sys.exit(f"cannot read {path}")
    return data


def cpio(files):
    out = b""
    for i, (name, data) in enumerate(files + [("TRAILER!!!", b"")]):
        name = name.encode() + b"\0"
        out += b"070701" + b"".join(b"%08x" % n for n in (
            i + 1, 0o100644, 0, 0, 1, 0, len(data), 0, 0, 0, 0, len(name), 0))
        out += name
        out += bytes(-len(out) % 4)
        out += data + bytes(-len(data) % 4)
    return out


def make(boot, lun0, out):
    data = boot.read_bytes()
    if data[:8] != b"ANDROID!" or struct.unpack_from("<I", data, 40)[0] != 2:
        sys.exit("not a start image of version 2")
    kernel, _, ramdisk, _, second = struct.unpack_from("<5I", data, 8)
    page = struct.unpack_from("<I", data, 36)[0]
    recovery = struct.unpack_from("<I", data, 1632)[0]
    dtb = struct.unpack_from("<I", data, 1648)[0]
    if second or recovery:
        sys.exit("this start image has parts that are not expected")

    parts, at = [], page
    for size in (kernel, ramdisk, dtb):
        parts.append(data[at:at + size])
        at += -(-size // page) * page
    with open(lun0, "rb") as disk:
        system = logical_partition(disk, "system_a")
    # The kernel unpacks one archive after the other
    parts[1] += gzip.compress(cpio([
        ("force_debuggable", b""),
        ("adb_debug.prop", SETTINGS),
        ("userdebug_plat_sepolicy.cil",
         read_file(lun0, system, POLICY) + ROOT_POLICY)]), mtime=0)
    header = bytearray(data[:page])
    struct.pack_into("<I", header, 16, len(parts[1]))
    with open(out, "wb") as f:
        f.write(header)
        for part in parts:
            f.write(part + bytes(-len(part) % page))


if __name__ == "__main__":
    if len(sys.argv) != 4:
        sys.exit(__doc__)
    make(*map(Path, sys.argv[1:]))

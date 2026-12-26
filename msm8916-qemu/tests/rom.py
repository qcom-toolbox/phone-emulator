#!/usr/bin/env python3
"""Work out what a block-based ROM ZIP must leave on the phone, and check it.

Usage: rom.py <rom.zip> <factory.img> <disk>

Follows system.transfer.list the way the updater does and compares every
block it writes with the disk, and boot.img with the boot partition.

The ZIP's own script mounts the system partition for writing afterwards. That
changes the superblock, group descriptors and journal, and nothing else, so
differences there are counted apart. Needs debugfs from e2fsprogs.
"""
import hashlib, os, re, struct, subprocess, sys, tempfile, zipfile
from phone import QEMU

BLOCK = 4096


def ranges(text):
    n = [int(x) for x in text.split(",")]
    assert n[0] == len(n) - 1
    return list(zip(n[1::2], n[2::2]))


def expected_system(z):
    """Map from block number to the hash of its contents"""
    want = {}
    lines = z.read("system.transfer.list").decode().split("\n")
    version, total = int(lines[0]), int(lines[1])
    with z.open("system.new.dat") as new:
        for line in lines[4 if version >= 2 else 2:]:
            cmd, _, args = line.partition(" ")
            if cmd == "new":
                for a, b in ranges(args):
                    for n in range(a, b):
                        want[n] = hashlib.sha1(new.read(BLOCK)).digest()
            elif cmd == "zero":
                for a, b in ranges(args):
                    for n in range(a, b):
                        want[n] = hashlib.sha1(bytes(BLOCK)).digest()
            elif cmd not in ("erase", ""):
                raise ValueError(f"{cmd}: not a full ROM")
        assert not new.read(1), "data left over"
    return want, total


def mount_blocks(raw, start):
    """Blocks of an ext4 file system that mounting it may change"""
    with open(raw, "rb") as f:
        f.seek(start + 1024)
        sb = f.read(1024)
    assert sb[56:58] == b"\x53\xef", "no ext4 file system"
    count, _, _, _, first = struct.unpack_from("<5I", sb, 4)
    per_group = struct.unpack_from("<I", sb, 32)[0]
    groups = -(-(count - first) // per_group)
    out = subprocess.check_output(
        ["/sbin/debugfs", "-R", "blocks <8>", f"{raw}?offset={start}"],
        stderr=subprocess.DEVNULL, text=True)
    return {*range(1 + -(-groups * 32 // BLOCK)),
            *map(int, re.findall(r"\d+", out))}


def compare(rom, disk, parts):
    """Returns (system blocks checked, wrong ones, those due to mounting,
    boot.img is right)"""
    z = zipfile.ZipFile(rom)
    want, _ = expected_system(z)
    boot = z.read("boot.img")
    with tempfile.TemporaryDirectory(dir=os.path.dirname(
            os.path.abspath(disk))) as tmp:
        raw = f"{tmp}/raw"
        # Sparse, so it takes no more room than the data
        subprocess.check_call([QEMU.replace("qemu-system-aarch64",
                                            "qemu-img"),
                               "convert", "-O", "raw", disk, raw])
        start = parts["system"][0]
        wrong = set()
        with open(raw, "rb") as f:
            for n in sorted(want):
                f.seek(start + n * BLOCK)
                if hashlib.sha1(f.read(BLOCK)).digest() != want[n]:
                    wrong.add(n)
            f.seek(parts["boot"][0])
            boot_ok = f.read(len(boot)) == boot
        mounted = wrong & mount_blocks(raw, start)
    return len(want), len(wrong - mounted), len(mounted), boot_ok


if __name__ == "__main__":
    from mkemmc import partitions
    if len(sys.argv) != 4:
        raise SystemExit(__doc__)
    n, wrong, mounted, boot = compare(sys.argv[1], sys.argv[3], partitions(sys.argv[2]))
    print(f"system: {n} blocks, {wrong} wrong, "
          f"{mounted} changed by mounting it; boot.img "
          f"{'right' if boot else 'WRONG'}")
    sys.exit(bool(wrong or not boot))

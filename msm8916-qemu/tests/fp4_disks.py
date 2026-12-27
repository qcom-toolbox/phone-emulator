#!/usr/bin/env python3
"""Lays out the Fairphone 4's six logical units from a folder of firmware.

Usage: fp4_disks.py [--system] <firmware folder> <new folder>
                    [size of the first in GiB]

The folder has the original images, rawprogram0.xml to rawprogram5.xml, which
say where each belongs, and patch0.xml to patch5.xml, which adapt the partition
tables to the size of the storage. Images that are missing are left out, and
named. So is Android itself without --system: it takes gigabytes. The rest
takes little space.
"""
import re
import shutil
import struct
import sys
import zlib
from pathlib import Path
from xml.etree import ElementTree

BLOCK = 4096
LUNS = 6
SPARSE_MAGIC = b"\x3a\xff\x26\xed"
MiB = 1 << 20
SYSTEM = "super.img", "userdata.img"


def blocks_of(text, disk_blocks):
    """The start of a partition: a number, or one counted from the end."""
    match = re.fullmatch(r"NUM_DISK_SECTORS-(\d+)\.?", text)
    return disk_blocks - int(match[1]) if match else int(text)


def write_sparse(file, disk, room):
    """Android's sparse format: chunks of data, of one word, or of nothing"""
    magic, _, _, header, chunk_header, block, blocks, chunks, _ = \
        struct.unpack("<I4H4I", file.read(28))
    if room and blocks * block > room:
        sys.exit(f"{file.name} is larger than its partition")
    file.seek(header)
    start = disk.tell()
    for _ in range(chunks):
        kind, _, count, total = struct.unpack("<2H2I", file.read(12))
        file.seek(chunk_header - 12, 1)
        size, left = count * block, total - chunk_header
        if kind == 0xcac1:
            while left:
                data = file.read(min(left, 16 * MiB))
                if not data:
                    sys.exit(f"{file.name} is damaged")
                # Blocks of zeroes stay holes
                if data.count(0) == len(data):
                    disk.seek(len(data), 1)
                else:
                    disk.write(data)
                left -= len(data)
            continue
        value = file.read(left)
        if kind == 0xcac2 and any(value):
            disk.write(value * (size // 4))
        elif kind in (0xcac2, 0xcac3):
            disk.seek(size, 1)
        elif kind != 0xcac4:
            sys.exit(f"{file.name} is damaged")
    if disk.tell() - start != blocks * block:
        sys.exit(f"{file.name} is damaged")


def patch(disk, element, disk_blocks):
    start = blocks_of(element.get("start_sector"), disk_blocks)
    size = int(element.get("size_in_bytes"))
    value = element.get("value")
    match = re.fullmatch(r"CRC32\(([^,]+),([^)]+)\)", value)
    if match:
        disk.seek(blocks_of(match[1], disk_blocks) * BLOCK)
        number = zlib.crc32(disk.read(int(match[2])))
    else:
        number = blocks_of(value, disk_blocks)
    disk.seek(start * BLOCK + int(element.get("byte_offset")))
    disk.write(number.to_bytes(size, "little"))


def make(folder, out, lun, first_size, system):
    programs = ElementTree.parse(folder / f"rawprogram{lun}.xml").getroot()
    end = max(int(p.get("start_sector")) + int(p.get("num_partition_sectors"))
              for p in programs.iter("program")
              if p.get("start_sector").isdigit())
    if lun == 0:
        size = first_size
        if size < (end + 64) * BLOCK:
            sys.exit("too small for the partitions")
    else:
        # The real sizes are not known; room for all partitions
        size = max(8 * MiB, -(-(end + 64) * BLOCK // MiB) * MiB)
    disk_blocks = size // BLOCK

    missing = []
    with open(out / f"lun{lun}.img", "wb+") as disk:
        disk.truncate(size)
        for p in programs.iter("program"):
            name = p.get("filename")
            if not name:
                continue
            file = folder / name
            if not file.is_file() or (name in SYSTEM and not system):
                missing.append(name)
                continue
            room = int(p.get("num_partition_sectors")) * BLOCK
            disk.seek(blocks_of(p.get("start_sector"), disk_blocks) * BLOCK)
            with open(file, "rb") as image:
                if image.read(4) == SPARSE_MAGIC:
                    image.seek(0)
                    write_sparse(image, disk, room)
                    continue
                if room and file.stat().st_size > room:
                    sys.exit(f"{name} is larger than its partition")
                image.seek(0)
                shutil.copyfileobj(image, disk, MiB)
        for p in ElementTree.parse(folder / f"patch{lun}.xml").iter("patch"):
            if p.get("filename") == "DISK":
                patch(disk, p, disk_blocks)

        disk.seek(BLOCK)
        header = bytearray(disk.read(92))
        crc = struct.unpack_from("<I", header, 16)[0]
        header[16:20] = bytes(4)
        if header[:8] != b"EFI PART" or zlib.crc32(header) != crc:
            sys.exit(f"the partition table of unit {lun} is damaged")
    return missing


def make_all(folder, out, first_size=16 << 30, system=False):
    out.mkdir(parents=True, exist_ok=True)
    missing = set()
    for lun in range(LUNS):
        missing.update(make(folder, out, lun, first_size, system))
    return sorted(missing)


def main():
    args = [arg for arg in sys.argv[1:] if arg != "--system"]
    if len(args) not in (2, 3):
        sys.exit(__doc__)
    size = int(args[2]) << 30 if len(args) == 3 else 16 << 30
    missing = make_all(Path(args[0]), Path(args[1]), size,
                       "--system" in sys.argv)
    print("left out: " + (", ".join(missing) or "nothing"))


if __name__ == "__main__":
    main()

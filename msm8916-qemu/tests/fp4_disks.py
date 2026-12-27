#!/usr/bin/env python3
"""Lays out the Fairphone 4's six logical units from a folder of firmware.

Usage: fp4_disks.py <firmware folder> <new folder> [size of the first in GiB]

The folder has the original images, rawprogram0.xml to rawprogram5.xml, which
say where each belongs, and patch0.xml to patch5.xml, which adapt the partition
tables to the size of the storage. Images that are missing or in Android's
sparse format are left out, and named. The results take little space.
"""
import re
import struct
import sys
import zlib
from pathlib import Path
from xml.etree import ElementTree

BLOCK = 4096
LUNS = 6
SPARSE_MAGIC = b"\x3a\xff\x26\xed"
MiB = 1 << 20


def blocks_of(text, disk_blocks):
    """The start of a partition: a number, or one counted from the end."""
    match = re.fullmatch(r"NUM_DISK_SECTORS-(\d+)\.?", text)
    return disk_blocks - int(match[1]) if match else int(text)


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


def make(folder, out, lun, first_size):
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
            if not file.is_file():
                missing.append(name)
                continue
            data = file.read_bytes()
            if data[:4] == SPARSE_MAGIC:
                missing.append(name)
                continue
            room = int(p.get("num_partition_sectors")) * BLOCK
            if room and len(data) > room:
                sys.exit(f"{name} is larger than its partition")
            disk.seek(blocks_of(p.get("start_sector"), disk_blocks) * BLOCK)
            disk.write(data)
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


def make_all(folder, out, first_size=16 << 30):
    out.mkdir(parents=True, exist_ok=True)
    missing = set()
    for lun in range(LUNS):
        missing.update(make(folder, out, lun, first_size))
    return sorted(missing)


def main():
    if len(sys.argv) not in (3, 4):
        sys.exit(__doc__)
    size = int(sys.argv[3]) << 30 if len(sys.argv) == 4 else 16 << 30
    missing = make_all(Path(sys.argv[1]), Path(sys.argv[2]), size)
    print("left out: " + (", ".join(missing) or "nothing"))


if __name__ == "__main__":
    main()

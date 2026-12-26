#!/usr/bin/env python3
"""Build an eMMC image from an original fastboot/EDL firmware package.

Usage: mkemmc.py <images-dir> <output.img> [size-in-GiB] [--no LABEL]...

Follows rawprogram0.xml and patch0.xml like Qualcomm's factory tool does, so
the partitions, their positions and their contents are the original ones.
"--no" leaves a partition empty. The size defaults to 8 GiB. The image starts
with the eMMC's two boot partitions and its RPMB, which are empty.
"""
import argparse, os, re, struct, zlib

SECTOR = 512
SPARSE = 0xed26ff3a
HW_PARTITIONS = 12 << 20


class UserArea:
    """The part of the image behind the hardware partitions"""

    def __init__(self, f):
        self.f, self.read, self.write = f, f.read, f.write

    def seek(self, pos):
        self.f.seek(HW_PARTITIONS + pos)


def tags(path, name):
    with open(path, errors="replace") as f:
        for tag in re.findall(rf"<{name}\s[^>]*>", f.read()):
            yield dict(re.findall(r'(\w+)="([^"]*)"', tag))


def expr(text, sectors):
    """Evaluate "NUM_DISK_SECTORS-34." and plain numbers."""
    m = re.fullmatch(r"\s*NUM_DISK_SECTORS\s*(?:-\s*(\d+))?\.?\s*", text)
    if m:
        return sectors - int(m[1] or 0)
    return int(text.strip().rstrip("."), 0)


def write_image(out, offset, path, limit):
    """Copy a raw or Android sparse image without storing its holes."""
    with open(path, "rb") as f:
        head = f.read(28)
        if len(head) < 28 or struct.unpack("<I", head[:4])[0] != SPARSE:
            f.seek(0)
            pos = offset
            while buf := f.read(1 << 20):
                if buf.count(0) != len(buf):
                    out.seek(pos)
                    out.write(buf)
                pos += len(buf)
        else:
            hdr, chdr, block, _, chunks = struct.unpack("<HHIII", head[8:24])
            f.seek(hdr)
            pos = offset
            for _ in range(chunks):
                kind, _, blocks, total = struct.unpack("<HHII", f.read(12))
                f.seek(chdr - 12, 1)
                size = blocks * block
                out.seek(pos)
                if kind == 0xcac1:              # Raw
                    left = size
                    while left:
                        buf = f.read(min(left, 1 << 20))
                        out.write(buf)
                        left -= len(buf)
                elif kind == 0xcac2:            # Fill
                    fill = f.read(4)
                    if fill != bytes(4):
                        out.write(fill * (size // 4))
                elif kind == 0xcac4:            # Checksum
                    f.seek(total - chdr, 1)
                elif kind != 0xcac3:
                    raise SystemExit(f"{path}: bad sparse chunk {kind:#x}")
                pos += size
    if limit and pos > offset + limit:
        raise SystemExit(f"{path} does not fit its partition")


def missing(images):
    """The files that should be in the folder and are not"""
    lists = [f for f in ("rawprogram0.xml", "patch0.xml")
             if not os.path.exists(f"{images}/{f}")]
    return lists or sorted(
        {p["filename"] for p in tags(f"{images}/rawprogram0.xml", "program")
         if p.get("filename") and p.get("physical_partition_number",
                                        "0") == "0" and
         not os.path.exists(f"{images}/{p['filename']}")})


def build(images, output, gib=8, skip=()):
    sectors = gib * (1 << 30) // SECTOR
    with open(output, "w+b") as f:
        f.truncate(HW_PARTITIONS + sectors * SECTOR)
        out = UserArea(f)
        for p in tags(f"{images}/rawprogram0.xml", "program"):
            if (not p["filename"] or p["label"] in skip or
                    p.get("physical_partition_number", "0") != "0"):
                continue
            start = expr(p["start_sector"], sectors)
            count = expr(p["num_partition_sectors"], sectors)
            write_image(out, start * SECTOR, f"{images}/{p['filename']}",
                        count * SECTOR)
        for p in tags(f"{images}/patch0.xml", "patch"):
            if p["filename"] != "DISK":
                continue
            at = (expr(p["start_sector"], sectors) * SECTOR +
                  int(p["byte_offset"]))
            size = int(p["size_in_bytes"])
            m = re.fullmatch(r"CRC32\((.+),\s*(\d+)\)", p["value"])
            if m:
                out.seek(expr(m[1], sectors) * SECTOR)
                value = zlib.crc32(out.read(int(m[2])))
            else:
                value = expr(p["value"], sectors)
            out.seek(at)
            out.write(value.to_bytes(size, "little"))


def partitions(path):
    """Return {name: (first byte in the image, size)} from the GPT."""
    with open(path, "rb") as f:
        for base in HW_PARTITIONS, 0:
            f.seek(base + SECTOR)
            hdr = f.read(92)
            if hdr[:8] == b"EFI PART":
                break
        else:
            raise SystemExit(f"{path}: no partition table")
        lba, count, size = struct.unpack("<QII", hdr[72:88])
        f.seek(base + lba * SECTOR)
        res = {}
        for _ in range(count):
            e = f.read(size)
            first, last = struct.unpack("<QQ", e[32:48])
            if first:
                name = e[56:128].decode("utf-16-le").rstrip("\0")
                res[name] = (base + first * SECTOR,
                             (last - first + 1) * SECTOR)
        return res


if __name__ == "__main__":
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("images")
    ap.add_argument("output")
    ap.add_argument("gib", type=int, nargs="?", default=8)
    ap.add_argument("--no", action="append", default=[])
    a = ap.parse_args()
    build(a.images, a.output, a.gib, a.no)

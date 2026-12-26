#!/usr/bin/env python3
"""Start mainline Linux on the Fairphone 4 machine and use its storage.

Usage: fp4_linux.py <linux build folder> [qemu]

The kernel is an unmodified one with the drivers of the phone built in and its
own device tree, sm7225-fairphone-fp4.dtb. tests/fp4_linux.config has the
options. No firmware of the phone is needed.
"""
import binascii, os, struct, subprocess, sys, tempfile, time, uuid

HERE = os.path.dirname(os.path.abspath(__file__))
LINUX = sys.argv[1]
QEMU = sys.argv[2] if len(sys.argv) > 2 else os.path.expanduser(
    "~/msm8916-qemu/qemu/build/qemu-system-aarch64")
CROSS = "aarch64-linux-gnu-"
BLOCK = 4096
MIB = 1 << 20


def cpio(files):
    """An initramfs: [(name, mode, data)]"""
    out = b""
    for i, (name, mode, data) in enumerate(files + [("TRAILER!!!", 0, b"")]):
        name = name.encode() + b"\0"
        head = [i + 1, mode, 0, 0, 1, 0, len(data), 0, 0, 0, 0, len(name), 0]
        out += b"070701" + b"".join(b"%08X" % v for v in head) + name
        out += bytes(-len(out) % 4) + data
        out += bytes(-len(out) % 4)
    return out


def gpt(blocks):
    """The first 6 blocks of a disk with one partition, "frp", at block 256"""
    kind = uuid.UUID("0fc63daf-8483-4772-8e79-3d69d8477de4").bytes_le
    entry = kind + uuid.UUID(int=1).bytes_le + struct.pack(
        "<QQQ", 256, 383, 0) + "frp".encode("utf-16le").ljust(72, b"\0")
    table = entry.ljust(BLOCK * 4, b"\0")

    def header(crc):
        return struct.pack("<8sIIIIQQQQ16sQIII", b"EFI PART", 0x10000, 92, crc,
                           0, 1, blocks - 1, 6, blocks - 6,
                           uuid.UUID(int=2).bytes_le, 2, 128, 128,
                           binascii.crc32(table))
    head = header(binascii.crc32(header(0)))
    mbr = bytes(446) + struct.pack("<B3sB3sII", 0, b"\0\2\0", 0xee, b"\xff" * 3,
                                   1, blocks - 1)
    mbr = mbr.ljust(510, b"\0") + b"\x55\xaa"
    return mbr.ljust(BLOCK, b"\0") + head.ljust(BLOCK, b"\0") + table


def tool(name, *args):
    subprocess.check_call([CROSS + name, *args])


with tempfile.TemporaryDirectory() as tmp:
    tool("gcc", "-nostdlib", "-static", "-Wl,-Ttext=0x80080000,--build-id=none",
         "-o", f"{tmp}/boot.elf", f"{HERE}/fp4_boot.S")
    tool("objcopy", "-O", "binary", f"{tmp}/boot.elf", f"{tmp}/boot")
    tool("gcc", "-static", "-O2", "-Wall", "-Werror", "-o", f"{tmp}/init",
         f"{HERE}/fp4_init.c")
    with open(f"{tmp}/init", "rb") as f:
        files = [(d, 0o40755, b"") for d in ("proc", "sys", "dev")]
        initrd = cpio(files + [("init", 0o100755, f.read())])
    with open(f"{tmp}/initrd", "wb") as f:
        f.write(initrd)

    # What the bootloader adds to the device tree
    boot = f"{LINUX}/arch/arm64/boot"
    dts = subprocess.check_output(
        ["dtc", "-q", "-O", "dts", f"{boot}/dts/qcom/sm7225-fairphone-fp4.dtb"],
        text=True)
    dts += """
/ {
    memory@80000000 { reg = <0 0x80000000 0 0x80000000>; };
    chosen {
        bootargs = "earlycon console=ttyMSM0";
        linux,initrd-start = <0 0xb9000000>;
        linux,initrd-end = <0 %#x>;
    };
};
""" % (0xb9000000 + len(initrd))
    subprocess.run(["dtc", "-q", "-I", "dts", "-O", "dtb", "-o", f"{tmp}/dtb"],
                   input=dts, text=True, check=True)

    with open(f"{tmp}/0", "wb") as f:
        f.write(struct.pack(f"<{MIB}I", *range(0xa0000000, 0xa0000000 + MIB)))
    with open(f"{tmp}/1", "wb") as f:
        f.write(gpt(2048).ljust(8 * MIB, b"\0"))
    cmd = [QEMU, "-M", "fairphone4", "-m", "2G", "-display", "none",
           "-monitor", "none", "-serial", "stdio", "-no-reboot",
           "-kernel", f"{tmp}/boot"]
    for name, addr in ((f"{boot}/Image", 0xa8000000), (f"{tmp}/dtb", 0xb8000000),
                       (f"{tmp}/initrd", 0xb9000000)):
        cmd += ["-device", f"loader,file={name},addr={addr:#x},force-raw=on"]
    for lun in range(2):
        cmd += ["-drive", f"if=none,id=u{lun},format=raw,file={tmp}/{lun}",
                "-device", f"ufs-lu,drive=u{lun},lun={lun}"]
    cmd += os.environ.get("QEMU_ARGS", "").split()
    p = subprocess.Popen(cmd, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                         stderr=subprocess.STDOUT)
    os.set_blocking(p.stdout.fileno(), False)
    out, start = b"", time.time()
    limit = float(os.environ.get("SECONDS_LIMIT", 90))
    while (time.time() < start + limit and b"RESULT:" not in out and
           b"end Kernel panic" not in out and
           p.poll() is None):
        new = p.stdout.read() or b""
        sys.stdout.write(new.decode(errors="replace"))
        out += new
        time.sleep(0.05)
    if p.poll() is not None:
        print(f"\nFAIL QEMU ended by itself: {p.returncode}")
    p.terminate()
    p.wait()
    with open(f"{tmp}/0", "rb") as f:
        f.seek(2 * MIB)
        written = f.read(MIB) == struct.pack(
            f"<{MIB // 4}I", *range(0xb0000000, 0xb0000000 + MIB // 4))
    sys.stdout.write("\n")
    print("PASS" if written else "FAIL", "host: finds what Linux wrote")
    # Linux complains this way if a clock, power domain or translation fails
    quiet = not any(w in out for w in (b"WARNING:", b"translation fault",
                                       b"Unhandled context fault"))
    print("PASS" if quiet else "FAIL", "linux: no warnings")
    ok = written and quiet and b"RESULT: PASS" in out and b"FAIL linux" not in out
    print(f"{'PASS' if ok else 'FAIL'} after {time.time() - start:.0f} s")
    sys.exit(not ok)

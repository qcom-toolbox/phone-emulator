#!/usr/bin/env python3
"""Boot an unmodified DragonBoard 410c U-Boot and use its prompt.

Usage: uboot.py <u-boot-dtb.bin> [qemu-binary]

Also reads a partitioned eMMC through U-Boot's own drivers.

U-Boot is linked for 0x8f600000 and expects to be entered in EL2 or EL1. A
two-instruction trampoline, started by QEMU's EL2 boot protocol, jumps there.
"""
import os, struct, subprocess, sys, tempfile, time

uboot = sys.argv[1]
qemu = sys.argv[2] if len(sys.argv) > 2 else os.path.expanduser(
    "~/msm8916-qemu/qemu/build/qemu-system-aarch64")
# ldr x4, .+8 ; br x4 ; .quad 0x8f600000
TRAMPOLINE = struct.pack("<IIQ", 0x58000044, 0xd61f0080, 0x8f600000)

with tempfile.TemporaryDirectory() as tmp, \
        tempfile.NamedTemporaryFile(suffix=".bin") as t:
    emmc = f"{tmp}/emmc.img"
    with open(emmc, "wb") as f:
        f.truncate(8 << 30)
    subprocess.check_call(["sgdisk", "-n1:131072:+64M", "-c1:modem",
                           "-n2:0:0", "-c2:userdata", emmc],
                          stdout=subprocess.DEVNULL)
    t.write(TRAMPOLINE)
    t.flush()
    p = subprocess.Popen(
        [qemu, "-M", "dragonboard410c", "-display", "none", "-monitor", "none",
         "-serial", "stdio", "-drive", f"if=sd,format=raw,file={emmc}",
         "-kernel", t.name, "-device",
         f"loader,file={uboot},addr=0x8f600000"],
        stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    os.set_blocking(p.stdout.fileno(), False)
    out, end = b"", time.time() + 45

    def wait_for(text, start=0):
        global out
        while time.time() < end and p.poll() is None:
            out += p.stdout.read() or b""
            if text in out[start:]:
                return True
            time.sleep(0.02)
        return False

    ok = wait_for(b"stop autoboot")
    p.stdin.write(b" ")
    p.stdin.flush()
    ok = ok and wait_for(b"=> ")
    mark = len(out)
    # The echoed command does not contain the product, so only a real
    # evaluation by U-Boot can satisfy this
    p.stdin.write(b"setexpr v 0x1234 * 0x10; echo result=$v\r")
    p.stdin.flush()
    ok = ok and wait_for(b"result=12340", mark)
    mark = len(out)
    # Write through U-Boot and look for the bytes in the image afterwards
    p.stdin.write(b"mmc dev 0; mw.l 90000000 cafef00d 1000; "
                  b"mmc write 90000000 1000 20; mmc part\r")
    p.stdin.flush()
    ok = ok and wait_for(b'"userdata"', mark)
    p.kill()
    p.wait()
    with open(emmc, "rb") as f:
        f.seek(0x1000 * 512)
        ok = ok and f.read(0x20 * 512) == b"\x0d\xf0\xfe\xca" * 0x1000
print(out.decode(errors="replace").replace("\r", ""))
print("\nRESULT:", "PASS" if ok else "FAIL")
sys.exit(not ok)

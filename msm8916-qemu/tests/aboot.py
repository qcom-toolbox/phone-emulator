#!/usr/bin/env python3
"""Boot Xiaomi's unmodified aboot and flash through its Fastboot.

Usage: aboot.py [--chain] <emmc.img> [screenshot.png]

The image comes from mkemmc.py and is not changed. By default aboot is taken
from its own partition, and SBL1 and TZ are replaced by the stub in
../firmware. With --chain only the boot ROM is a substitute: it loads the
original SBL1 from the eMMC, which starts the original TZ, HYP, RPM and aboot.
"""
import os, re, struct, subprocess, sys, tempfile
import usbip
from mkemmc import partitions
from phone import Phone, overlay, pbl_args, read_disk

CHAIN = "--chain" in sys.argv
argv = [a for a in sys.argv if a != "--chain"]
EMMC = argv[1]
HERE = os.path.dirname(os.path.abspath(__file__))
bad = 0


def check(name, ok, detail=""):
    global bad
    bad += not ok
    print(f"{'PASS' if ok else 'FAIL'} {name}" + ("" if ok else f": {detail}"))


def flatten(elf):
    """The loaded bytes of a 32-bit ELF, and their address"""
    off, num = struct.unpack_from("<I", elf, 28)[0], elf[44]
    seg = [struct.unpack_from("<8I", elf, off + i * 32) for i in range(num)]
    seg = [s for s in seg if s[0] == 1 and s[4]]
    base = min(s[3] for s in seg)
    out = bytearray(max(s[3] + s[4] for s in seg) - base)
    for s in seg:
        out[s[3] - base:s[3] - base + s[4]] = elf[s[1]:s[1] + s[4]]
    return base, bytes(out)


parts = partitions(EMMC)
with tempfile.TemporaryDirectory() as tmp:
    if CHAIN:
        subprocess.check_call(["bash", f"{HERE}/../firmware/pbl/build.sh",
                               f"{tmp}/pbl.elf"])
        args = pbl_args(f"{tmp}/pbl.elf")
    else:
        with open(EMMC, "rb") as f:
            f.seek(parts["aboot"][0])
            base, flat = flatten(f.read(parts["aboot"][1]))
        with open(f"{tmp}/aboot.bin", "wb") as f:
            f.write(flat)
        subprocess.check_call(["bash", f"{HERE}/../firmware/build.sh",
                               f"{tmp}/stub.elf"],
                              env={**os.environ, "BOARD": "wt88047"})
        args = ["-kernel", f"{tmp}/stub.elf", "-device",
                f"loader,file={tmp}/aboot.bin,addr={base:#x}"]
    disk = overlay(EMMC, f"{tmp}/emmc.qcow2")
    small, big = os.urandom(4096), os.urandom((20 << 20) + 5)
    with Phone(tmp, disk, args, snapshot=False, fmt="qcow2") as p:
        p.wait("booting linux")
        if CHAIN:
            text = p.console()
            for stage in ("QSEE Image Loaded", "QHEE Image Loaded",
                          "RPM Image Loaded", "APPSBL Image Loaded",
                          "QSEE Execution, Delta", "SBL1, End",
                          "welcome to lk"):
                check(f"SBL1 console: {stage}", stage in text)
            # The RPM must be alive on its own stack, not in its error loop
            regs = p.monitor("info registers -a").split("CPU#4")[1]
            pc, sp = (int(re.search(rf"R{n}=(\w+)", regs)[1], 16)
                      for n in (15, 13))
            check("RPM runs its firmware", pc < 0x24000 and pc != 0xd4 and
                  0x90000 < sp <= 0xa0000, f"pc {pc:#x} sp {sp:#x}")
        check("boots Android by default", True)
        w, h, px = p.screen()
        check("boot logo", (w, h) == (720, 1280) and
              px.count(b"\xff\xff\xff") > 1000, (w, h))
        n = len(p.console())
        p.reset("volumedown")
        p.wait("udc_start", start=n)
        p.key("volumedown", False)
        text = p.console()[n:]
        check("identifies the panel", "runin NT35521_720P" in text and
              "Turn on MIPI_VIDEO_PANEL" in text and
              "Unknown panel" not in text, text)
        w, h, px = p.screen(*argv[2:3])
        green = sum(px[i + 1] > px[i] + 40 for i in range(0, len(px), 3))
        check("Fastboot screen", green > 5000, green)
        f = usbip.Fastboot(p.port)
        got = f.cmd("getvar:product")[0]
        check("getvar product", got == "WT88047", got)
        f.flash("oem", small)
        f.flash("cache", big)
        p.quit()
    for name, data in (("oem", small), ("cache", big)):
        check(f"{name} on disk",
              read_disk(disk, parts[name][0] // 512, len(data)) == data)
sys.exit(bad != 0)

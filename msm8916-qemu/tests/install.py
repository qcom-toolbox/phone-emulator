#!/usr/bin/env python3
"""Install an unmodified ROM ZIP with TWRP, then check the partitions.

Usage: install.py <emmc.img> <twrp.img> <rom.zip> <result.qcow2>

The image comes from mkemmc.py and is not changed: everything is written to
the new layer <result.qcow2>, which can be booted afterwards. TWRP is driven
over ADB. Takes 15 to 40 minutes, most of it to send the ZIP.
"""
import os, subprocess, sys, tempfile, time
import usbip
from mkemmc import partitions
from phone import Phone, overlay, pbl_args
from rom import compare

EMMC, TWRP, ROM, DISK = sys.argv[1:5]
HERE = os.path.dirname(os.path.abspath(__file__))
KEYS = "volumeup", "volumedown", "power"
bad = 0


def check(name, ok, detail=""):
    global bad
    bad += not ok
    print(f"{'PASS' if ok else 'FAIL'} {name}" + ("" if ok else f": {detail}"),
          flush=True)
    return ok


if os.path.exists(DISK):
    raise SystemExit(f"{DISK} exists")
with tempfile.TemporaryDirectory() as tmp:
    subprocess.check_call(["bash", f"{HERE}/../firmware/pbl/build.sh",
                           f"{tmp}/pbl.elf"])
    overlay(EMMC, DISK)
    with Phone(tmp, DISK, pbl_args(f"{tmp}/pbl.elf"), snapshot=False,
               fmt="qcow2") as p:
        p.key("volumedown", True)
        n = p.wait("udc_start", 60)
        p.key("volumedown", False)
        with open(TWRP, "rb") as f:
            usbip.Fastboot(p.port).flash("recovery", f.read())
        p.reset(*KEYS)
        p.wait("booting linux", 60, start=n)
        for k in KEYS:
            p.key(k, False)
        a = usbip.twrp(p.port)
        check("TWRP starts", True)
        # TWRP recreates its command pipe after each command, and one sent
        # meanwhile gets lost
        got = ""
        for what in "data", "cache":
            got += a.shell(f"twrp wipe {what}", 300)
            time.sleep(20)
        check("factory reset", "Failed" not in got and "rror" not in got, got)
        with open(ROM, "rb") as f:
            a.push(f.read(), "/sdcard/rom.zip")
        got = a.shell("twrp install /sdcard/rom.zip; echo; "
                      "tail -30 /tmp/recovery.log", 1800)
        check("ZIP installs", "script succeeded" in got and
              "Error installing" not in got, got[-3000:])
        a.shell("sync")
        a.s.close()
        p.quit()
    total, wrong, mounted, boot = compare(ROM, DISK, partitions(EMMC))
    check("boot partition is the ROM's", boot)
    check(f"system partition is the ROM's ({total} blocks, "
          f"{mounted} changed by mounting it)", wrong == 0,
          f"{wrong} blocks differ")
sys.exit(bad != 0)

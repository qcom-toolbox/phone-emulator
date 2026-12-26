#!/usr/bin/env python3
"""Start the original Android system and use "adb shell" on it.

Usage: android.py [--full] <emmc.img> <twrp.img> [result.qcow2]

The image comes from mkemmc.py and is not changed. A factory system does not
offer ADB until its owner switches on "USB debugging" and accepts the
computer's key on the screen. To need no hand, TWRP makes the same two settings
in the data partition; the boot and system partitions stay as they are, which
is checked.

--full also waits until Android has started completely and shows its first
screen, which takes many minutes the first time. With <result.qcow2>, the
phone's state is kept there.
"""
import hashlib, os, subprocess, sys, tempfile, time
import usbip
from mkemmc import partitions
from phone import Phone, overlay, pbl_args, read_disk

ARGS = [a for a in sys.argv[1:] if a != "--full"]
FULL = "--full" in sys.argv
EMMC, TWRP = ARGS[:2]
HERE = os.path.dirname(os.path.abspath(__file__))
KEYS = "volumeup", "volumedown", "power"
bad = 0


def check(name, ok, detail=""):
    global bad
    bad += not ok
    print(f"{'PASS' if ok else 'FAIL'} {name}" + ("" if ok else f": {detail}"),
          flush=True)
    return ok


def connect(p, key, secs):
    end = time.time() + secs
    while True:
        try:
            return usbip.Adb(p.port, 5, key)
        except (OSError, usbip.UsbError):
            if time.time() > end or p.proc.poll() is not None:
                raise
            time.sleep(1)


def shell(p, key, command):
    """In a connection of its own: Android restarts USB while it starts"""
    for last in False, False, True:
        try:
            a = connect(p, key, 60)
            try:
                return a.shell(command, 60).replace("\r", "").strip()
            finally:
                a.s.close()
        except (OSError, usbip.UsbError):
            if last:
                raise


def lit(p):
    """How much of the screen is not dark"""
    w, h, rgb = p.screen()
    return sum(v > 64 for v in rgb[1::3]) / (w * h)


def digest(path, name):
    """Of a small partition of the factory image, or of an overlay on it"""
    start, size = partitions(EMMC)[name]
    # The bootloader keeps its own state in the last sector of its partition
    size -= 512
    if path == EMMC:
        with open(path, "rb") as f:
            f.seek(start)
            return hashlib.sha256(f.read(size)).hexdigest()
    return hashlib.sha256(read_disk(path, start // 512, size)).hexdigest()


with tempfile.TemporaryDirectory() as tmp:
    subprocess.check_call(["bash", f"{HERE}/../firmware/pbl/build.sh",
                           f"{tmp}/pbl.elf"])
    subprocess.check_call(["openssl", "genrsa", "-out", f"{tmp}/key", "2048"],
                          stderr=subprocess.DEVNULL)
    key = usbip.AdbKey(f"{tmp}/key")
    disk = ARGS[2] if len(ARGS) > 2 else f"{tmp}/emmc.qcow2"
    if os.path.exists(disk):
        raise SystemExit(f"{disk} exists")
    overlay(EMMC, disk)
    args = pbl_args(f"{tmp}/pbl.elf")
    with Phone(tmp, disk, args, snapshot=False, fmt="qcow2") as p:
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
        a.push(key.public(), "/tmp/adb_keys")
        got = a.shell(usbip.ENABLE_ADB, 60)
        check("USB debugging enabled from TWRP", "enabled" in got, got)
        a.s.close()
        p.quit()

    os.unlink(f"{tmp}/uart")
    with Phone(tmp, disk, args, snapshot=False, fmt="qcow2") as p:
        start = time.time()
        got = shell(p, key, "id")
        check(f"adb shell ({time.time() - start:.0f} s after power-on)",
              got.startswith("uid=2000(shell)"), got)
        try:
            usbip.Adb(p.port, 5).s.close()
            check("ADB refuses a computer without the key", False)
        except (OSError, usbip.UsbError):
            check("ADB refuses a computer without the key", True)
        got = shell(p, key, "getprop ro.build.fingerprint")
        check("Xiaomi's user build", got.startswith("Xiaomi/") and
              got.endswith(":user/release-keys"), got)
        got = shell(p, key, "cat /proc/version; getprop ro.boot.hardware; "
                            "cat /sys/devices/system/cpu/online")
        check("on the original kernel, with four cores",
              "3.10.28" in got and "qcom" in got and "0-3" in got, got)
        # Not keystore: it starts again every 5 seconds, see the README
        end = time.time() + 180
        while True:
            got = shell(p, key, "for s in zygote surfaceflinger "
                                "media drm vold netd; do "
                                "echo $s=$(getprop init.svc.$s); done")
            if got.count("=running") == 6 or time.time() > end:
                break
            time.sleep(5)
        check("Android's services run", got.count("=running") == 6, got)
        pids = []
        for i in range(2):
            time.sleep(10 * i)
            got = shell(p, key, "ps | grep -E 'surfacefl|vold|netd'")
            pids.append({line.split()[1] for line in got.splitlines()})
        # netmgrd is found too and may start meanwhile
        check("and do not restart", len(pids[0]) >= 3 and pids[0] <= pids[1],
              f"{pids}\n{got}")
        got = shell(p, key, "ls /sys/class/sensors").split()
        want = {"accelerometer", "gyroscope", "akm09911-mag", "light",
                "proximity"}
        check("sensors found", want <= set(got), got)
        counts = []
        for i in range(2):
            time.sleep(5 * i)
            got = shell(p, key, "grep ltr553 /proc/interrupts").split()
            counts.append(sum(int(n) for n in got[1:] if n.isdigit()))
        check("the light sensor does not interrupt all the time",
              counts[1] - counts[0] < 60, counts)
        p.cmd("qom-set", path="/machine", property="battery-percent", value=37)
        p.cmd("qom-set", path="/machine", property="usb-cable", value=False)
        time.sleep(1)
        try:
            usbip.Adb(p.port, 5, key).s.close()
            check("no USB without a cable", False)
        except (OSError, usbip.UsbError):
            check("no USB without a cable", True)
        p.cmd("qom-set", path="/machine", property="usb-cable", value=True)
        got = shell(p, key, "cd /sys/class/power_supply/battery; "
                            "cat capacity status").split()
        check("and charging at another level with it",
              got == ["37", "Charging"], got)
        if FULL:
            end = time.time() + 2400
            while time.time() < end and shell(
                    p, key, "getprop sys.boot_completed") != "1":
                time.sleep(10)
            check(f"Android has started ({time.time() - start:.0f} s)",
                  time.time() < end)
            got = shell(p, key, "pm path android")
            check("package manager answers", got.startswith("package:"), got)
            end = time.time() + 600
            while time.time() < end:
                shown = lit(p)
                if shown > 0.5:
                    break
                time.sleep(5)
            # Only the logo, on black, until the graphics processor has drawn
            # the white first page of the setup assistant
            check("setup assistant on the screen", shown > 0.5,
                  f"{shown:.0%} of the pixels are lit")
            got = shell(p, key, "logcat -d -s Adreno-GSL:W | grep failed")
            check("graphics driver saw no failure", not got, got[-600:])
            shell(p, key, "sync")
        p.quit()
    for name in "aboot", "boot":
        check(f"{name} partition is still the original",
              digest(EMMC, name) == digest(disk, name))
sys.exit(bad != 0)

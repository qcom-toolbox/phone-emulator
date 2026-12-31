#!/usr/bin/env python3
"""Start the Fairphone 4's original Android and use "adb shell" on it.

Usage: fp4_android.py <firmware folder> <prepared folder> [qemu]

The firmware folder is described in fp4_disks.py; it is only read, and needs
super.img, userdata.img and frp_for_factory.img too. If the prepared folder is
not there, it is made, which takes a quarter of an hour and about 10 GB: what
Android compiles at its first start is kept in it. Later runs start from there
and do not change it.

A factory system does not offer ADB until its owner switches on "USB debugging"
and accepts the computer's key on the screen, which needs the graphics
processor. So the same two settings are made in another way, for which the
phone has to be unlocked as its maker intends: the frp partition is the maker's
own that allows it, and "fastboot flashing unlock" is confirmed with the keys.
Then "fastboot boot" starts the image of fp4_debug_boot.py once, without
writing it. After that the phone starts from its own partitions alone, and the
test compares them with the originals.
"""
import os
import socket
import struct
import subprocess
import sys
import tempfile
import time
from pathlib import Path
from xml.etree import ElementTree

from PIL import Image

import fp4_debug_boot
from fp4_disks import LUNS, SPARSE_MAGIC, make_all
from fp4_xbl import HERE, Monitor
from usbip import Adb, AdbKey, Fastboot, UsbError

QEMU = sys.argv[3] if len(sys.argv) > 3 else os.path.expanduser(
    "~/msm8916-qemu/qemu/build/qemu-system-aarch64")
FIRST_SIZE = 64 << 30
RPMB_SIZE = (4 << 20) + 4096
FASTBOOT_TIMEOUT = 90
FIRST_START_TIMEOUT = 1800
START_TIMEOUT = 600
MiB = 1 << 20
# Partitions that nothing writes, and their unit
ORIGINALS = ("boot_a", 4), ("dtbo_a", 4), ("vbmeta_a", 4), ("abl_a", 4), \
    ("tz_a", 4), ("recovery_a", 4), ("super", 0)
ENABLE_ADB = """
setprop persist.vendor.usb.config adb
setprop persist.sys.usb.config adb
mkdir -p /data/misc/adb
cp /data/local/tmp/key /data/misc/adb/adb_keys
rm /data/local/tmp/key
chown system:shell /data/misc/adb /data/misc/adb/adb_keys
chmod 2750 /data/misc/adb; chmod 640 /data/misc/adb/adb_keys
restorecon -R /data/misc/adb
vdc checkpoint commitChanges
sleep 2; sync
[ -s /data/misc/adb/adb_keys ] && getprop persist.sys.usb.config
"""
failed = 0


def check(name, good, detail=""):
    global failed
    failed += not good
    print("PASS" if good else "FAIL", name,
          "" if good else f"({detail})", flush=True)
    return good


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


class Phone:
    """The phone with the disks of a folder, until the end of "with" """

    def __init__(self, folder, tmp, keep, volume_down=False, more=()):
        self.port, self.tmp = free_port(), Path(tmp)
        snapshot = "off" if keep else "on"
        for name in "qmp", "uart":
            (self.tmp / name).unlink(missing_ok=True)
        command = [QEMU, "-M", "fairphone4", "-display", "none", "-monitor",
                   "none", "-serial", f"file:{tmp}/uart", "-bios",
                   f"{tmp}/rom.elf", "-qmp",
                   f"unix:{tmp}/qmp,server=on,wait=off", "-drive",
                   f"if=none,id=rpmb,format=raw,file={folder}/rpmb.img,"
                   f"snapshot={snapshot}", "-global", "qcom-ufs.rpmb=rpmb",
                   "-global", "qcom-dwc3-udc.chardev=usb", "-chardev",
                   f"socket,id=usb,host=127.0.0.1,port={self.port},"
                   "server=on,wait=off"]
        if volume_down:
            command += ["-global", "qcom-pmic-arb.volume-down=on"]
        if not any("qcom-wcn3990.netdev" in str(a) or "id=wifi0" in str(a)
                   for a in more):
            command += ["-netdev", "user,id=wifi0",
                        "-global", "qcom-wcn3990.netdev=wifi0"]
        for lun in range(LUNS):
            command += ["-drive", f"if=none,id=lun{lun},format=raw,file="
                        f"{folder}/lun{lun}.img,discard=unmap,"
                        f"snapshot={snapshot}", "-device",
                        f"ufs-lu,drive=lun{lun},lun={lun},"
                        f"boot-lun-id={lun if lun in (1, 2) else 0}"]
        self.process = subprocess.Popen([*command, *more])
        self.monitor = Monitor(f"{tmp}/qmp")

    def __enter__(self):
        return self

    def __exit__(self, *_):
        if self.process.poll() is None:
            self.monitor.command("quit")
            try:
                self.process.wait(30)
            except subprocess.TimeoutExpired:
                self.process.kill()

    def uart(self):
        return (self.tmp / "uart").read_text(errors="replace")

    def key(self, name, held):
        self.monitor.command("qom-set", path="/machine/pmic-arb",
                             property=name, value=held)

    def connect(self, kind, timeout, **options):
        end = time.monotonic() + timeout
        while True:
            try:
                return kind(self.port, 10, **options)
            except (OSError, UsbError) as error:
                if time.monotonic() > end or self.process.poll() is not None:
                    raise UsbError(f"no {kind.__name__}: {error}") from error
                time.sleep(1)

    def fastboot(self):
        fastboot = self.connect(Fastboot, FASTBOOT_TIMEOUT)
        self.key("volume-down", False)
        return fastboot

    def shell(self, command, timeout=START_TIMEOUT, **options):
        """In a connection of its own: Android may restart USB meanwhile"""
        for last in False, False, True:
            try:
                adb = self.connect(Adb, timeout, **options)
                try:
                    return adb.shell(command, 90).strip()
                finally:
                    adb.s.close()
            except (OSError, UsbError):
                if last:
                    raise

    def bar(self):
        """Which entry of the bootloader's question is marked, or None"""
        path = self.tmp / "screen.png"
        self.monitor.command("screendump", filename=str(path), format="png")
        image = Image.open(path).convert("RGB")
        x = image.width - 20
        for i, y in enumerate((360, 389)):
            red, _, blue = image.getpixel((x, y * image.height // 585))
            if blue > 200 and red < 50:
                return i
        return None


def unlock(phone):
    fastboot = phone.fastboot()
    fastboot.cmd("flashing unlock")
    end = time.monotonic() + 60
    marked = time.monotonic()
    while time.monotonic() < end:
        bar = phone.bar()
        if bar is not None:
            marked = time.monotonic()
        elif time.monotonic() > marked + 5:
            # On a busy computer the question can come without a marked entry.
            # The keys work all the same, and the first one shows it.
            phone.key("volume-down", True)
            time.sleep(0.3)
            phone.key("volume-down", False)
            marked = time.monotonic()
        if bar == 1:
            time.sleep(0.5)
            if phone.bar() != 1:
                continue
            phone.key("power", True)
            time.sleep(0.3)
            phone.key("power", False)
            break
        if bar == 0:
            # A key that is held for longer moves the bar again
            phone.key("volume-down", True)
            changed = time.monotonic() + 0.25
            while phone.bar() == 0 and time.monotonic() < changed:
                time.sleep(0.05)
            phone.key("volume-down", False)
        time.sleep(0.5)
    # It then erases the data and wants to restart, which is not modelled
    time.sleep(20)


def prepare(firmware, folder, tmp, key):
    print("Preparing the phone. This takes about 15 minutes.", flush=True)
    folder.mkdir(parents=True)
    missing = make_all(firmware, folder, FIRST_SIZE, True)
    if {"super.img", "userdata.img"} & set(missing):
        sys.exit("super.img and userdata.img are needed")
    with open(folder / "lun0.img", "rb+") as disk:
        start = fp4_debug_boot.partition(disk, "frp")
        disk.seek(start)
        disk.write((firmware / "frp_for_factory.img").read_bytes())
    with open(folder / "rpmb.img", "wb") as f:
        f.truncate(RPMB_SIZE)
    fp4_debug_boot.make(firmware / "boot.img", folder / "lun0.img",
                        tmp / "debug.img")

    with Phone(folder, tmp, True, True) as phone:
        unlock(phone)
    with Phone(folder, tmp, True, True) as phone:
        fastboot = phone.fastboot()
        if not check("the phone's own menu unlocks it",
                     fastboot.cmd("getvar:unlocked")[0] == "yes"):
            return False
        image = (tmp / "debug.img").read_bytes()
        fastboot.cmd(f"download:{len(image):08x}", image)
        try:
            fastboot.cmd("boot")
        except (OSError, UsbError):
            pass                # It may start before it answers
        fastboot.s.close()
        adb = phone.connect(Adb, FIRST_START_TIMEOUT)
        adb.push(key.public(), "/data/local/tmp/key")
        adb.s.close()
        answer = phone.shell(ENABLE_ADB)
        return check("USB debugging enabled, for this computer's key",
                     answer.splitlines()[-1:] == ["adb"], answer)


def pieces(image):
    """Offset and data of all that a flash image writes"""
    header = image.read(28)
    if header[:4] != SPARSE_MAGIC:
        image.seek(0)
        at = 0
        while data := image.read(16 * MiB):
            yield at, data
            at += len(data)
        return
    _, _, _, size, chunk_size, block, _, chunks, _ = \
        struct.unpack("<I4H4I", header)
    image.seek(size)
    at = 0
    for _ in range(chunks):
        kind, _, count, total = struct.unpack("<2H2I", image.read(12))
        image.seek(chunk_size - 12, 1)
        left, place = total - chunk_size, at
        while kind == 0xcac1 and left:
            data = image.read(min(left, 16 * MiB))
            yield place, data
            left -= len(data)
            place += len(data)
        if kind == 0xcac2:
            word, left = image.read(left), count * block
            while left:
                part = min(left, 16 * MiB)
                yield place, word * (part // 4)
                left -= part
                place += part
        at += count * block


def same(folder, firmware, name, lun):
    """Whether a partition still has the image that belongs there"""
    for program in ElementTree.parse(
            firmware / f"rawprogram{lun}.xml").iter("program"):
        if program.get("label") == name:
            break
    with open(folder / f"lun{lun}.img", "rb") as disk, \
            open(firmware / program.get("filename"), "rb") as image:
        start = fp4_debug_boot.partition(disk, name)
        for at, data in pieces(image):
            disk.seek(start + at)
            if disk.read(len(data)) != data:
                return False
    return True


def without_key(phone):
    """The answer to a computer that has no key"""
    for _ in range(20):
        try:
            Adb(phone.port, 10).s.close()
            return "it lets it in"
        except (OSError, UsbError) as error:
            answer = str(error)
            if "authorization" in answer:
                break
        # The connection before may not be gone yet
        time.sleep(1)
    return answer


def use(phone, key):
    start = time.monotonic()
    answer = phone.shell("id", key=key)
    check(f"adb shell ({time.monotonic() - start:.0f} s after power-on)",
          answer.startswith("uid=2000(shell)"), answer)
    answer = without_key(phone)
    check("ADB refuses a computer without the key",
          "authorization" in answer, answer)

    def get(name):
        return phone.shell(f"getprop {name}", key=key)

    answer = get("ro.build.fingerprint")
    check("Fairphone's user build", answer.startswith("Fairphone/FP4") and
          answer.endswith(":user/release-keys"), answer)
    answer = [get(name) for name in ("ro.debuggable", "ro.secure")]
    check("which is not open for debugging", answer == ["0", "1"], answer)
    answer = phone.shell("getenforce", key=key)
    check("and enforces its security policy", answer == "Enforcing", answer)
    answer = get("ro.boot.verifiedbootstate")
    check("the bootloader says that it is unlocked", answer == "orange",
          answer)
    answer = phone.shell("cat /proc/version /sys/devices/system/cpu/online",
                         key=key)
    check("on its own kernel, with all eight processors",
          "4.19." in answer and answer.endswith("0-7"), answer)
    answer = [get(name) for name in ("ro.crypto.state", "ro.crypto.type")]
    check("the data is encrypted", answer == ["encrypted", "file"], answer)
    services = "servicemanager", "hwservicemanager", "vold", "keystore2", \
        "netd", "ueventd", "logd"
    answer = phone.shell("for s in " + " ".join(services) +
                         "; do echo $s=$(getprop init.svc.$s); done", key=key)
    check("its services run", answer.count("=running") == len(services),
          answer)


def main():
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    firmware, folder = map(Path, sys.argv[1:3])
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        subprocess.check_call(["bash", str(
            HERE.parent / "firmware/pbl-fp4/build.sh"), f"{tmp}/rom.elf"])
        ready = folder / "ready"
        if folder.exists() and not ready.exists():
            sys.exit(f"{folder} is not finished: delete it, and start again")
        if not ready.exists():
            folder.parent.mkdir(parents=True, exist_ok=True)
            good = prepare(firmware, folder, tmp, AdbKey(f"{tmp}/key"))
            if not good:
                sys.exit(1)
            (folder / "key").write_bytes((tmp / "key").read_bytes())
            ready.touch()
        with Phone(folder, tmp, False) as phone:
            try:
                use(phone, AdbKey(str(folder / "key")))
            except (OSError, UsbError) as error:
                check("ADB goes on answering", False, error)
                print(phone.uart()[-3000:])
        for name, lun in ORIGINALS:
            check(f"{name} is still the original",
                  same(folder, firmware, name, lun))
    sys.exit(bool(failed))


if __name__ == "__main__":
    main()

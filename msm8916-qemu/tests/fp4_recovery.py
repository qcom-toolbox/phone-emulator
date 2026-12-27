#!/usr/bin/env python3
"""Start the Fairphone 4's own Recovery and use its screen, keys and touch.

Usage: fp4_recovery.py <firmware folder> [qemu]

The folder is described in fp4_disks.py. It is only read. Volume-up is held as
the phone starts. The Recovery ignores fingers, so the test looks for them in
the log of the kernel. This one is only in the phone's memory, which is
therefore in a file. Needs Pillow. With SHOTS=<folder>, screens are kept there.
"""
import mmap
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

from PIL import Image

from fp4_xbl import Monitor, prepare

TIMEOUT = 120
WIDTH, HEIGHT = 1080, 2340
failed = 0


def check(name, good, detail=""):
    global failed
    failed += not good
    print("PASS" if good else "FAIL", name,
          "" if good else f"({detail})", flush=True)


class Phone:
    def __init__(self, tmp):
        self.tmp = tmp
        self.monitor = Monitor(f"{tmp}/qmp")

    def uart(self):
        return (self.tmp / "uart").read_text(errors="replace")

    def screen(self, name):
        path = self.tmp / f"{name}.png"
        self.monitor.command("screendump", filename=str(path), format="png")
        if os.environ.get("SHOTS"):
            shutil.copy(path, os.environ["SHOTS"])
        return Image.open(path).convert("RGB")

    def key(self, name, held):
        self.monitor.command("qom-set", path="/machine/pmic-arb",
                             property=name, value=held)
        time.sleep(0.3)

    def finger(self, x, y, down):
        def axis(name, value, size):
            return {"type": "abs", "data": {
                "axis": name, "value": round(value * 0x7fff / (size - 1))}}
        self.monitor.command("input-send-event", events=[
            axis("x", x, WIDTH), axis("y", y, HEIGHT),
            {"type": "btn", "data": {"down": down, "button": "left"}}])
        time.sleep(0.3)

    def kernel_says(self, pattern):
        with open(self.tmp / "ram", "rb") as f, \
                mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ) as ram:
            return [match[0].decode() for match in re.finditer(pattern, ram)]


def wait(test, seconds):
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        result = test()
        if result:
            return result
        time.sleep(0.5)
    return None


def is_logo(image):
    """The maker's name in the middle, and nothing above it"""
    box = image.getbbox()
    return box and box[1] > 1000


def is_robot(image):
    """The lying robot of a Recovery that has nothing to do"""
    box = image.getbbox()
    return box and 600 < box[1] < 1000


def selected(image):
    """Where the bar is that marks an entry of the menu, or None"""
    rows = [y for y in range(HEIGHT)
            if image.getpixel((WIDTH - 20, y))[2] > 180]
    return rows[len(rows) // 2] if len(rows) > 20 else None


def use(phone):
    good = wait(lambda: is_logo(phone.screen("logo")), TIMEOUT)
    check("the bootloader shows its logo",
          good and "UEFI End" not in phone.uart())
    good = wait(lambda: "boot state: green" in phone.uart(), TIMEOUT)
    check("the bootloader finds the Recovery's signature good", good)
    phone.key("volume-up", False)

    good = wait(lambda: is_robot(phone.screen("recovery")), TIMEOUT)
    check("the Recovery shows its screen", good)
    if not good:
        return
    phone.key("power", True)
    phone.key("volume-up", True)
    phone.key("volume-up", False)
    phone.key("power", False)
    first = wait(lambda: selected(phone.screen("menu")), 10)
    check("power and volume-up open its menu", first)
    if not first:
        return
    phone.key("volume-down", True)
    phone.key("volume-down", False)
    second = wait(lambda: (selected(phone.screen("down")) or 0) > first, 5)
    check("volume-down goes to the next entry", second)
    phone.key("volume-up", True)
    phone.key("volume-up", False)
    good = wait(lambda: selected(phone.screen("up")) == first, 5)
    check("volume-up goes back", good)

    # Linux only logs the first finger since the screen was switched on
    x, y = 800, 2000
    phone.finger(x, y, True)
    phone.finger(x, y, False)
    found = phone.kernel_says(rb"\[HXTP\] [SE]1@\d+, \d+")
    places = {word[7]: tuple(map(int, re.findall(r"\d+", word[9:])))
              for word in found}
    good = all(abs(places.get(event, (0, 0))[0] - x) < 3 and
               abs(places.get(event, (0, 0))[1] - y) < 3 for event in "SE")
    check("the kernel sees a finger come and go, at the right place", good,
          found)


def main():
    start = time.monotonic()
    # Memory that is a file is slow on a disk
    shm = "/dev/shm" if os.path.isdir("/dev/shm") else None
    with tempfile.TemporaryDirectory() as tmp, \
            tempfile.TemporaryDirectory(dir=shm) as memory:
        tmp = Path(tmp)
        command = prepare(Path(sys.argv[1]), tmp)
        (tmp / "ram").symlink_to(f"{memory}/ram")
        command[command.index("fairphone4")] += ",memory-backend=ram"
        command += ["-object", "memory-backend-file,id=ram,size=6G,share=on,"
                    f"mem-path={memory}/ram",
                    "-global", "qcom-pmic-arb.volume-up=on"]
        with subprocess.Popen(command) as qemu:
            try:
                phone = Phone(tmp)
                use(phone)
            finally:
                qemu.kill()
        if failed:
            print(phone.uart()[-4000:])
    print(f"{time.monotonic() - start:.0f} seconds")
    sys.exit(bool(failed))


if __name__ == "__main__":
    main()

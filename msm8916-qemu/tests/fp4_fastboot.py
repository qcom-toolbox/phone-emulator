#!/usr/bin/env python3
"""Talk to the Fairphone 4's own Fastboot, and check that it is locked.

Usage: fp4_fastboot.py <firmware folder> [qemu]

The folder is described in fp4_disks.py. It is only read. The phone starts
twice with volume-down held: first as it comes out of the factory, when its own
TrustZone puts a key into the protected memory of the storage (RPMB), and then
with what is in that memory by now.
"""
import socket
import subprocess
import sys
import tempfile
import time
from pathlib import Path

from fp4_xbl import Monitor, prepare
from usbip import Fastboot, UsbError

TIMEOUT = 90
RPMB_DATA = 4 << 20
failed = 0


def check(name, good, detail=""):
    global failed
    failed += not good
    print("PASS" if good else "FAIL", name,
          "" if good else f"({detail})", flush=True)


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def connect(port, timeout):
    """Fastboot, once it answers"""
    end = time.monotonic() + timeout
    while True:
        try:
            return Fastboot(port, 5)
        except (OSError, UsbError) as error:
            if time.monotonic() > end:
                raise UsbError(f"no Fastboot: {error}") from error
            time.sleep(0.5)


def refusal(fastboot, *command):
    """What Fastboot says as it refuses, or None if it does not"""
    try:
        if len(command) == 2:
            fastboot.flash(*command)
        else:
            fastboot.cmd(command[0])
    except UsbError as error:
        text = str(error)
        return text if text.startswith("FAIL") else None
    return None


def rpmb_state(image):
    """Counter of the writes, and the key if there is one"""
    with open(image, "rb") as f:
        f.seek(RPMB_DATA)
        state = f.read(48)
    return (int.from_bytes(state[8:12], "big"),
            state[16:48] if state[12] else None)


def is_locked(fastboot):
    info = fastboot.cmd("oem device-info")[1]
    return (fastboot.cmd("getvar:unlocked")[0] == "no" and
            "Device unlocked: false" in info and
            "Device critical unlocked: false" in info)


def first_start(monitor, port):
    fastboot = connect(port, TIMEOUT)
    check("the phone's own Fastboot answers on USB",
          (fastboot.vid, fastboot.pid) == (0x18d1, 0xd00d),
          f"{fastboot.vid:04x}:{fastboot.pid:04x}")
    product = fastboot.cmd("getvar:product")[0]
    check("it says that this is a Fairphone 4", product == "FP4", product)
    secure = fastboot.cmd("getvar:secure")[0]
    check("it only starts signed programs", secure == "yes", secure)
    check("it says that it is locked", is_locked(fastboot))
    answer = refusal(fastboot, "erase:userdata")
    check("it refuses to erase", answer and "Lock State" in answer, answer)
    answer = refusal(fastboot, "flash:boot_a")
    check("it refuses to write", answer and "Lock State" in answer, answer)
    answer = refusal(fastboot, "flashing unlock")
    check("it refuses to be unlocked, as Android did not allow it",
          answer and is_locked(fastboot), answer)

    monitor.command("qom-set", path="/machine/usb-device",
                    property="usb-cable", value=False)
    try:
        connect(port, 2)
        gone = False
    except UsbError:
        gone = True
    check("it is gone when the cable is pulled", gone)
    monitor.command("qom-set", path="/machine/usb-device",
                    property="usb-cable", value=True)
    try:
        good = connect(port, 15).cmd("getvar:product")[0] == "FP4"
    except UsbError:
        good = False
    check("it is back with the cable", good)


def main():
    start = time.monotonic()
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        command = prepare(Path(sys.argv[1]), tmp)
        rpmb = tmp / "rpmb.img"
        with open(rpmb, "wb") as f:
            f.truncate(RPMB_DATA + 4096)
        port = free_port()
        command += ["-drive", f"if=none,id=rpmb,format=raw,file={rpmb}",
                    "-global", "qcom-ufs.rpmb=rpmb",
                    "-global", "qcom-pmic-arb.volume-down=on",
                    "-global", "qcom-dwc3-udc.chardev=usb", "-chardev",
                    f"socket,id=usb,host=127.0.0.1,port={port},server=on,"
                    "wait=off"]
        try:
            with subprocess.Popen(command) as qemu:
                try:
                    first_start(Monitor(f"{tmp}/qmp"), port)
                finally:
                    qemu.kill()
            count, key = rpmb_state(rpmb)
            check("TrustZone has put a key into the protected memory, and "
                  "written to it", key and count, count)
            with subprocess.Popen(command) as qemu:
                try:
                    check("it is still locked at the next start",
                          is_locked(connect(port, TIMEOUT)))
                finally:
                    qemu.kill()
            check("with the same key", rpmb_state(rpmb)[1] == key)
        except UsbError as error:
            check("Fastboot goes on answering", False, error)
        if failed:
            print((tmp / "uart").read_text(errors="replace")[-6000:])
    print(f"{time.monotonic() - start:.0f} seconds")
    sys.exit(bool(failed))


if __name__ == "__main__":
    main()

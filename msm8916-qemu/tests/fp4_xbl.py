#!/usr/bin/env python3
"""Start the Fairphone 4's own firmware on the emulated phone, up to ABL.

Usage: fp4_xbl.py <firmware folder> [qemu]

The folder is described in fp4_disks.py. It is only read. XBL keeps its log in
memory; the test looks there, as the phone does not print it anywhere. UEFI and
ABL, which come after it, write to the debug UART.
"""
import json
import os
import re
import socket
import subprocess
import sys
import tempfile
import time
from pathlib import Path

from fp4_disks import LUNS, make_all

HERE = Path(__file__).resolve().parent
QEMU = sys.argv[2] if len(sys.argv) > 2 else os.path.expanduser(
    "~/msm8916-qemu/qemu/build/qemu-system-aarch64")
TIMEOUT = 150
# Memory inside the chip, and RAM that belongs to the bootloader
LOG_PLACES = [(0x14680000, 0x2e000), (0x14800000, 0x200000),
              (0x80700000, 0x200000)]
STEPS = [
    ("the boot ROM substitute starts XBL", "CDT"),
    ("XBL finds a charged battery", r"EntryVbatt: 3\d\d\d"),
    ("RAM: two ranks of 3 GiB",
     r"Rank 0 size = 3072 MB, Rank 1 size = 3072 MB"),
    ("RAM is trained", r"do_ddr_training, Delta"),
    ("no emergency mode", r"cable_dload_check, End"),
    ("loads the power processor's program", r"AOP Image Loaded"),
    ("loads TrustZone's settings", r"QSEE Dev Config Image Loaded"),
    ("loads TrustZone", r"QSEE Image Loaded"),
    ("loads the hypervisor", r"QHEE Image Loaded"),
    ("loads UEFI", r"APPSBL Image Loaded"),
    ("XBL is done", r"SBL1, End"),
]
# TrustZone and the hypervisor print nothing, but UEFI only starts after them
UART_STEPS = [
    ("TrustZone and the hypervisor start UEFI", r"UEFI Start"),
    ("UEFI finds the storage", r"UFS Boot LUN: 1"),
    ("UEFI runs its drivers and gets to its last phase", r"Platform Init .*BDS"),
    ("ABL, which TrustZone has checked, starts", r"Loader Build Info"),
]
# What UEFI says if TrustZone refuses one of its programs or ABL
REFUSED = r"failed to load!|Failed to start \w+ TA|pil-abl .*"


class Monitor:
    def __init__(self, path):
        self.socket = socket.socket(socket.AF_UNIX)
        for _ in range(100):
            try:
                self.socket.connect(path)
                break
            except OSError:
                time.sleep(0.1)
        self.file = self.socket.makefile("r")
        self.file.readline()
        self.command("qmp_capabilities")

    def command(self, name, **arguments):
        self.socket.sendall(json.dumps(
            {"execute": name, "arguments": arguments}).encode())
        while True:
            answer = json.loads(self.file.readline())
            if "error" in answer:
                sys.exit(f"{name}: {answer['error']['desc']}")
            if "return" in answer:
                return answer["return"]


def read_log(monitor, file):
    """The lines with a time; without, they are texts of XBL's program"""
    found = b""
    for addr, size in LOG_PLACES:
        monitor.command("pmemsave", val=addr, size=size, filename=str(file))
        lines = re.findall(rb"[BDS] - +\d+ - [\x20-\x7e]+", file.read_bytes())
        found = max(found, b"\n".join(lines), key=len)
    return found.decode()


def prepare(firmware, tmp):
    """Make the disks and the boot ROM substitute; return QEMU's command"""
    make_all(firmware, tmp / "disks")
    rom = tmp / "rom.elf"
    subprocess.check_call(
        ["bash", str(HERE.parent / "firmware/pbl-fp4/build.sh"), str(rom)])
    command = [QEMU, "-M", "fairphone4", "-display", "none", "-serial",
               f"file:{tmp}/uart", "-monitor", "none", "-bios", str(rom),
               "-qmp", f"unix:{tmp}/qmp,server=on,wait=off"]
    for lun in range(LUNS):
        command += ["-drive", f"if=none,id=lun{lun},format=raw,"
                    f"file={tmp}/disks/lun{lun}.img", "-device",
                    f"ufs-lu,drive=lun{lun},lun={lun},"
                    f"boot-lun-id={lun if lun in (1, 2) else 0}"]
    return command


def main():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        command = prepare(Path(sys.argv[1]), tmp)
        with subprocess.Popen(command) as qemu:
            try:
                monitor = Monitor(f"{tmp}/qmp")
                start = time.monotonic()
                log = uart = ""
                while time.monotonic() < start + TIMEOUT:
                    time.sleep(1)
                    if not re.search(STEPS[-1][1], log):
                        log = max(log, read_log(monitor, tmp / "memory"),
                                  key=len)
                    uart = (tmp / "uart").read_text(errors="replace")
                    if re.search(UART_STEPS[-1][1], uart):
                        break
                seconds = time.monotonic() - start
            finally:
                qemu.kill()
    failed = 0
    results = [(name, re.search(pattern, log)) for name, pattern in STEPS]
    results += [(name, re.search(pattern, uart))
                for name, pattern in UART_STEPS]
    refused = re.search(REFUSED, uart)
    results.append(("TrustZone refuses no program", uart and not refused))
    for name, good in results:
        failed += not good
        print("PASS" if good else "FAIL", name)
    print(f"{seconds:.0f} seconds")
    if failed or os.environ.get("SHOW_LOG"):
        print(log)
        print(uart)
    sys.exit(bool(failed))


if __name__ == "__main__":
    main()

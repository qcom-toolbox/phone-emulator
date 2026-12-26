#!/usr/bin/env python3
"""Boot Little Kernel (aboot) from source and check it reaches Fastboot.

Usage: lk.py <lk.bin> [qemu-binary]

Needs sgdisk and aarch64-linux-gnu-gcc. LK runs unmodified; SBL1 and TZ are
replaced by the stub in ../firmware. Cases:
  empty-boot   nothing to boot, so LK falls back to Fastboot by itself
  volume-down  the button selects Fastboot directly
  volume-up    the button selects recovery (absent from this eMMC)
"""
import json, os, socket, subprocess, sys, tempfile, time
from concurrent.futures import ThreadPoolExecutor

LK = sys.argv[1]
QEMU = sys.argv[2] if len(sys.argv) > 2 else os.path.expanduser(
    "~/msm8916-qemu/qemu/build/qemu-system-aarch64")
HERE = os.path.dirname(os.path.abspath(__file__))
FALLBACK = "Reverting to fastboot mode"
LOOP = "udc_start()"
# LK creates this record on the first boot: it checks eMMC writes
DEVINFO_LBA, DEVINFO_MAGIC = 266240, b"ANDROID-BOOT!"


def run(name, stub, key, expect, reject):
    with tempfile.TemporaryDirectory() as tmp:
        emmc, log, qmp = f"{tmp}/emmc.img", f"{tmp}/uart", f"{tmp}/qmp"
        with open(emmc, "wb") as f:
            f.truncate(8 << 30)
        subprocess.check_call(
            ["sgdisk", "-n1:131072:+64M", "-c1:modem",
             f"-n2:{DEVINFO_LBA}:+1M", "-c2:devinfo", "-n3:0:+1M", "-c3:aboot",
             "-n4:0:+16M", "-c4:boot", "-n5:0:+1M", "-c5:misc",
             "-n6:0:0", "-c6:userdata", emmc], stdout=subprocess.DEVNULL)
        p = subprocess.Popen(
            [QEMU, "-M", "dragonboard410c", "-display", "none", "-monitor",
             "none", "-serial", f"file:{log}", "-qmp",
             f"unix:{qmp},server=on,wait=off", "-drive",
             f"if=sd,format=raw,file={emmc}", "-kernel", stub, "-device",
             f"loader,file={LK},addr=0x8f600000"])
        end = time.time() + 40

        def console():
            try:
                with open(log, "rb") as f:
                    return f.read().decode(errors="replace").replace("\r", "")
            except FileNotFoundError:
                return ""

        def wait(count):
            while time.time() < end and p.poll() is None:
                if console().count(LOOP) >= count:
                    return
                time.sleep(0.05)

        wait(1)
        text = console()
        if key:
            # Hold the button through a reset, like a person would
            s = socket.socket(socket.AF_UNIX)
            s.connect(qmp)
            io = s.makefile("rw")
            io.readline()
            for cmd, args in (
                    ("qmp_capabilities", {}),
                    ("input-send-event", {"events": [{"type": "key", "data": {
                        "down": True,
                        "key": {"type": "qcode", "data": key}}}]}),
                    ("system_reset", {})):
                io.write(json.dumps({"execute": cmd, "arguments": args}))
                io.flush()
                while not {"return", "error"} & (
                        reply := json.loads(io.readline())).keys():
                    pass
                assert "return" in reply, reply
            first = len(text)
            wait(2)
            text = console()[first:]
        # Still alive in the loop, not crashed right after
        time.sleep(0.5)
        crashed = "panic" in console() or "ASSERT" in console()
        p.kill()
        p.wait()
        with open(emmc, "rb") as f:
            f.seek(DEVINFO_LBA * 512)
            written = f.read(13) == DEVINFO_MAGIC
        ok = (all(e in text for e in expect + [LOOP]) and written and
              not crashed and not any(r in text for r in reject))
        return ok, text + ("" if written else "\nMISSING: devinfo record")


with tempfile.TemporaryDirectory() as tmp:
    stub = f"{tmp}/stub.elf"
    subprocess.check_call(["bash", f"{HERE}/../firmware/build.sh", stub])
    cases = {
        "empty-boot": (None, ["Invalid boot image header", FALLBACK], []),
        "volume-down": ("volumedown", [], [FALLBACK]),
        "volume-up": ("volumeup", ["No recovery partition found"], []),
    }
    with ThreadPoolExecutor() as ex:
        res = {n: ex.submit(run, n, stub, *c) for n, c in cases.items()}
    bad = 0
    for n, f in res.items():
        ok, text = f.result()
        bad += not ok
        print(f"=== {n}: {'PASS' if ok else 'FAIL'}\n{text.strip()}\n")
sys.exit(bad != 0)

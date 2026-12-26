#!/usr/bin/env python3
"""Flash and query Little Kernel over the emulated USB controller.

Usage: fastboot.py <lk.bin> [--kernel] [qemu-binary]

By default a USB/IP client in Python plays the host, without privileges.
With --kernel the phone is plugged into the running Linux kernel (vhci-hcd)
and driven by the real "fastboot" program; this needs passwordless sudo.
"""
import os, re, socket, subprocess, sys, tempfile, time
import usbip

args = [a for a in sys.argv[1:] if a != "--kernel"]
KERNEL = "--kernel" in sys.argv
LK = args[0]
QEMU = args[1] if len(args) > 1 else os.path.expanduser(
    "~/msm8916-qemu/qemu/build/qemu-system-aarch64")
HERE = os.path.dirname(os.path.abspath(__file__))
SYSTEM_LBA = 300 * 2048
bad = 0


def check(name, ok, detail=""):
    global bad
    bad += not ok
    print(f"{'PASS' if ok else 'FAIL'} {name}" + ("" if ok else f": {detail}"))


def on_disk(emmc, data):
    with open(emmc, "rb") as f:
        f.seek(SYSTEM_LBA * 512)
        return f.read(len(data)) == data


def python_host(port, emmc, uart):
    f = usbip.Fastboot(port)
    check("enumeration", (f.vid, f.pid) == (0x18d1, 0xd00d) and
          f.string(1) == "Google" and f.string(2) == "Android")
    check("getvar version", f.cmd("getvar:version")[0] == "0.5")
    try:
        f.control(0x80, 6, 0x0900, length=10)
        check("unknown descriptor stalls", False)
    except usbip.UsbError as e:
        check("unknown descriptor stalls", e.args[0] == -32, e)
    # Sizes around the packet, descriptor and page boundaries
    for size in (512, 513, 4096, 16384, 16385, (1 << 20) + 3, 24 << 20):
        data = os.urandom(size)
        t = time.time()
        f.flash("system", data)
        check(f"flash {size} bytes ({time.time() - t:.2f} s)",
              on_disk(emmc, data))
    try:
        f.flash("nosuch", b"x" * 512)
        check("flash to a missing partition fails", False)
    except usbip.UsbError as e:
        check("flash to a missing partition fails", "FAIL" in str(e), e)
    f.s.close()
    f = usbip.Fastboot(port)
    check("reconnect", f.cmd("getvar:version")[0] == "0.5")
    f.cmd("reboot-bootloader")
    f.s.close()
    f = usbip.Fastboot(port)
    with open(uart, errors="replace") as log:
        boots = log.read().count("welcome to lk")
    check("reboot-bootloader comes back", boots == 2 and
          f.cmd("getvar:version")[0] == "0.5", boots)


def kernel_host(port, emmc, uart):
    subprocess.check_call(["sudo", "-n", "modprobe", "vhci-hcd"])
    out = subprocess.check_output(["sudo", "-n", sys.executable,
                                   f"{HERE}/usbip.py", "attach", str(port)],
                                  text=True)
    vport = re.search(r"on port (\d+)", out)[1]
    fb = ["sudo", "-n", "timeout", "20", "fastboot", "-s", "deadbeef"]

    def fastboot(*a):
        r = subprocess.run(fb + list(a), text=True, stdout=subprocess.PIPE,
                           stderr=subprocess.STDOUT)
        return r.returncode, r.stdout

    try:
        end = time.time() + 10
        while time.time() < end:
            r = subprocess.check_output(["sudo", "-n", "fastboot", "devices"],
                                        text=True)
            if "deadbeef" in r:
                break
            time.sleep(0.3)
        check("fastboot devices", "deadbeef" in r, r)
        rc, r = fastboot("getvar", "all")
        check("fastboot getvar all", rc == 0, r)
        print(r.strip())
        with tempfile.NamedTemporaryFile() as img:
            data = os.urandom(48 << 20)
            img.write(data)
            img.flush()
            rc, r = fastboot("flash", "system", img.name)
            check("fastboot flash system (48 MiB)",
                  rc == 0 and on_disk(emmc, data), r)
            print(r.strip())
        rc, r = fastboot("erase", "system")
        check("fastboot erase system", rc == 0 and
              not on_disk(emmc, data), r)
    finally:
        subprocess.run(["sudo", "-n", "tee",
                        "/sys/devices/platform/vhci_hcd.0/detach"],
                       input=vport, text=True, stdout=subprocess.DEVNULL)


with tempfile.TemporaryDirectory() as tmp:
    emmc, stub, uart = f"{tmp}/emmc.img", f"{tmp}/stub.elf", f"{tmp}/uart"
    subprocess.check_call(["bash", f"{HERE}/../firmware/build.sh", stub])
    with open(emmc, "wb") as f:
        f.truncate(8 << 30)
    subprocess.check_call(
        ["sgdisk", "-n1:131072:+64M", "-c1:modem", "-n2:266240:+1M",
         "-c2:devinfo", "-n3:0:+16M", "-c3:boot", "-n4:0:+1M", "-c4:misc",
         f"-n5:{SYSTEM_LBA}:+1G", "-c5:system", "-n6:0:0", "-c6:userdata",
         emmc], stdout=subprocess.DEVNULL)
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        port = s.getsockname()[1]
    p = subprocess.Popen(
        [QEMU, "-M", "dragonboard410c", "-display", "none", "-monitor",
         "none", "-serial", f"file:{uart}", "-drive",
         f"if=sd,format=raw,file={emmc}", "-kernel", stub, "-device",
         f"loader,file={LK},addr=0x8f600000", "-chardev",
         f"socket,id=usb,host=127.0.0.1,port={port},server=on,wait=off",
         "-global", "msm-ci-udc.chardev=usb"])
    try:
        (kernel_host if KERNEL else python_host)(port, emmc, uart)
    except Exception as e:
        check("run", False, repr(e))
    finally:
        p.kill()
        p.wait()
    if bad:
        with open(uart, errors="replace") as f:
            print("--- console\n" + f.read()[-2500:])
print("RESULT:", "FAIL" if bad else "PASS")
sys.exit(bad != 0)

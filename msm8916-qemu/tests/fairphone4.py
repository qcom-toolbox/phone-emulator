#!/usr/bin/env python3
"""Bare-metal test of the Fairphone 4 machine. Usage: fairphone4.py [qemu]"""
import os, struct, subprocess, sys, tempfile, time

HERE = os.path.dirname(os.path.abspath(__file__))
QEMU = sys.argv[1] if len(sys.argv) > 1 else os.path.expanduser(
    "~/msm8916-qemu/qemu/build/qemu-system-aarch64")
BLOCK = 4096

with tempfile.TemporaryDirectory() as tmp:
    elf, raw = f"{tmp}/test.elf", f"{tmp}/test.bin"
    subprocess.check_call([
        "aarch64-linux-gnu-gcc", "-ffreestanding", "-nostdlib", "-static",
        "-no-pie", "-fno-pic", "-O2", "-Wall", "-Werror",
        "-mgeneral-regs-only", "-mstrict-align", "-mno-outline-atomics",
        "-Wl,--build-id=none,--no-warn-rwx-segments", "-T", f"{HERE}/test.ld",
        "-o", elf, f"{HERE}/startfp4.S", f"{HERE}/testfp4.c"])
    subprocess.check_call(["aarch64-linux-gnu-objcopy", "-O", "binary", elf,
                           raw])
    cmd = [QEMU, "-M", "fairphone4", "-m", "2G", "-display", "none",
           "-monitor", "none", "-serial", "stdio", "-kernel", raw]
    for lun in range(2):
        # Every 32-bit word of a block is its number, plus 0x10000 in unit 1
        with open(f"{tmp}/{lun}", "wb") as f:
            for i in range(1024):
                f.write(struct.pack("<I", lun << 16 | i) * (BLOCK // 4))
        cmd += ["-drive", f"if=none,id=u{lun},format=raw,file={tmp}/{lun}",
                "-device", f"ufs-lu,drive=u{lun},lun={lun}"]
    p = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                         stderr=subprocess.STDOUT)
    os.set_blocking(p.stdout.fileno(), False)
    out, sent, end = b"", False, time.time() + 40
    while time.time() < end and b"RESULT:" not in out and p.poll() is None:
        out += p.stdout.read() or b""
        if not sent and b"READY" in out:
            p.stdin.write(b"abcdefg")
            p.stdin.flush()
            sent = True
        time.sleep(0.02)
    try:
        off = p.wait(5) == 0
    except subprocess.TimeoutExpired:
        off = False
    out += p.stdout.read() or b""
    p.kill()
    p.wait()
    print(out.decode(errors="replace").strip())
    print("PASS" if off else "FAIL", "power: goes off")
    sys.exit(b"RESULT: PASS" not in out or b"FAIL" in out or not off)

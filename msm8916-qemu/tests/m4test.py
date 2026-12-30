#!/usr/bin/env python3
"""64-bit EL1 code of the Fairphone 4 machine on a Mac's own processor.

Usage: m4test.py <qemu> [seconds]. Set FP4_M4=1 for that; without it TCG does it.
"""
import os, subprocess, sys, tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
with tempfile.TemporaryDirectory() as tmp:
    subprocess.check_call([
        "aarch64-linux-gnu-gcc", "-ffreestanding", "-nostdlib", "-static",
        "-no-pie", "-fno-pic", "-O2", "-Wall", "-mno-outline-atomics",
        "-mstrict-align", "-Wl,--build-id=none,--no-warn-rwx-segments", "-T",
        f"{HERE}/test.ld", "-o", f"{tmp}/t.elf", f"{HERE}/m4test.S",
        f"{HERE}/m4test.c"])
    subprocess.check_call(["aarch64-linux-gnu-objcopy", "-O", "binary",
                           f"{tmp}/t.elf", f"{tmp}/t.bin"])
    p = subprocess.Popen([sys.argv[1], "-M", "fairphone4", "-m", "2G",
                          "-display", "none", "-monitor", "none", "-serial",
                          "stdio", "-kernel", f"{tmp}/t.bin"],
                         stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                         text=True, errors="replace")
    try:
        out = p.communicate(timeout=float(sys.argv[2])
                            if len(sys.argv) > 2 else 40)[0]
    except subprocess.TimeoutExpired:
        p.kill()
        out = p.communicate()[0] + "FAIL timeout"
    print(out.strip())
    sys.exit("RESULT: PASS" not in out or "FAIL" in out or p.returncode != 0)

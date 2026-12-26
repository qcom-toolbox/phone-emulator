#!/usr/bin/env python3
"""Build and run the bare-metal tests. Usage: run.py [qemu-binary]"""
import os, socket, subprocess, sys, tempfile, time
from concurrent.futures import ThreadPoolExecutor

HERE = os.path.dirname(os.path.abspath(__file__))
QEMU = sys.argv[1] if len(sys.argv) > 1 else os.path.expanduser(
    "~/msm8916-qemu/qemu/build/qemu-system-aarch64")
CF = ["-ffreestanding", "-nostdlib", "-static", "-no-pie", "-O2", "-Wall",
      "-Werror", "-Wl,--build-id=none,--no-warn-rwx-segments", "-T", f"{HERE}/test.ld"]


def build(tmp):
    a64 = f"{tmp}/test64.elf"
    subprocess.check_call(["aarch64-linux-gnu-gcc", *CF, "-mgeneral-regs-only",
                           "-mstrict-align", "-fno-pic",
                           "-mno-outline-atomics", "-o", a64,
                           f"{HERE}/start64.S", f"{HERE}/test64.c"])
    a32 = f"{tmp}/test32.elf"
    subprocess.check_call(["arm-linux-gnueabihf-gcc", *CF, "-marm",
                           "-march=armv7-a", "-mfloat-abi=soft", "-o", a32, f"{HERE}/start32.S"])
    # QEMU enters ELF kernels at EL3. A raw image gets the Linux boot protocol,
    # i.e. EL2 with PSCI, and lands at the same address (RAM + 0x80000).
    raw = f"{tmp}/test64.bin"
    subprocess.check_call(["aarch64-linux-gnu-objcopy", "-O", "binary", a64,
                           raw])
    return a64, raw, a32


def run(name, args, tmp, expect, uart1=False, timeout=30):
    """Return (ok, console output)."""
    cmd = [QEMU, "-M", "dragonboard410c", "-display", "none", "-monitor",
           "none", "-serial", "stdio", *args]
    srv = None
    if uart1:
        path = f"{tmp}/{name}.sock"
        srv = socket.socket(socket.AF_UNIX)
        srv.bind(path)
        srv.listen(1)
        cmd += ["-serial", f"unix:{path}"]
    p = subprocess.Popen(cmd, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                         stderr=subprocess.STDOUT)
    conn = srv.accept()[0] if srv else None
    os.set_blocking(p.stdout.fileno(), False)
    out, sent, end = b"", False, time.time() + timeout
    while time.time() < end and b"RESULT:" not in out:
        out += p.stdout.read() or b""
        if conn and not sent and b"READY" in out:
            conn.sendall(b"abcde")
            sent = True
        if p.poll() is not None:
            break
        time.sleep(0.02)
    time.sleep(0.1)
    out += p.stdout.read() or b""
    p.kill()
    p.wait()
    text = out.decode(errors="replace")
    missing = [e for e in expect + ["RESULT: PASS"] if e not in text]
    text += "".join(f"\nMISSING: {e}" for e in missing)
    return not missing and "FAIL" not in text, text


with tempfile.TemporaryDirectory() as tmp:
    a64, raw, a32 = build(tmp)
    cases = {
        "el2-smp4": (["-kernel", raw],
                     ["test, EL2", "PASS smp: 3 secondary",
                      "PASS smp: no core uses a page"], True),
        "el3-aarch64": (["-device", f"loader,file={a64},cpu-num=0"],
                        ["test, EL3"], True),
        "el3-aarch32": (["-global", "cortex-a53-arm-cpu.aarch64=off",
                         "-device", f"loader,file={a32},cpu-num=0"],
                        ["PASS secure SVC"], False),
    }
    with ThreadPoolExecutor() as ex:
        res = {n: ex.submit(run, n, a, tmp, e, u)
               for n, (a, e, u) in cases.items()}
    bad = 0
    for n, f in res.items():
        ok, text = f.result()
        bad += not ok
        print(f"=== {n}: {'PASS' if ok else 'FAIL'}\n{text.strip()}\n")
    sys.exit(bad != 0)

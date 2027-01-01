#!/usr/bin/env python3
"""Checks that no CPU uses translations of another process or from before.

Usage: contexts.py <arm64 kernel Image> <qemu-system-aarch64> [CPUs]

Runs contexts.c in Linux on QEMU's "virt" machine: processes and threads that
map, copy and write pages and code, and change CPUs all the time. The kernel
needs SERIAL_AMBA_PL011_CONSOLE, ARM64_TAGGED_ADDR_ABI, PROC_FS and
TRANSPARENT_HUGEPAGE. Takes a minute. Needs aarch64-linux-gnu-gcc and cpio.
"""
import os, subprocess, sys, tempfile

HERE = os.path.dirname(os.path.abspath(__file__))


def main():
    kernel, qemu = sys.argv[1:3]
    cpus = sys.argv[3] if len(sys.argv) > 3 else "8"
    with tempfile.TemporaryDirectory() as tmp:
        subprocess.run(["aarch64-linux-gnu-gcc", "-O2", "-w", "-static",
                        "-pthread", "-o", f"{tmp}/init", f"{HERE}/contexts.c"],
                       check=True)
        with open(f"{tmp}/rd", "wb") as f:
            subprocess.run(["cpio", "-o", "-H", "newc", "--quiet"], cwd=tmp,
                           input=b"init\n", stdout=f, check=True)
        out = subprocess.run(
            [qemu, "-M", "virt,gic-version=3", "-cpu", "cortex-a76", "-smp",
             cpus, "-m", "1G", "-accel", "tcg,thread=multi", "-nographic",
             "-nic", "none", "-kernel", kernel, "-initrd", f"{tmp}/rd",
             "-append", "console=ttyAMA0 quiet panic=-1 oops=panic",
             "-no-reboot"], stdin=subprocess.DEVNULL, capture_output=True,
            timeout=180).stdout.decode(errors="replace").replace("\r", "")
    print("\n".join(line for line in out.splitlines()
                    if not line.startswith("[") and line))
    sys.exit("RESULT: PASS" not in out or "FAIL" in out)


if __name__ == "__main__":
    main()

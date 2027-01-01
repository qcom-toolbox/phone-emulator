#!/usr/bin/env python3
"""Test the Adreno 619 model without a phone. Usage: a6xx.py [qemu-build-directory]

Compiles a6xx.c with the flags that QEMU itself was compiled with. If that has the
OpenGL renderer, its pictures are compared with the software's.
"""
import json, os, shlex, subprocess, sys, tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
BUILD = Path(sys.argv[1] if len(sys.argv) > 1 else
             os.path.expanduser("~/msm8916-qemu/qemu/build")).resolve()
SOURCES = HERE.parent / "overlay/hw/display"

for entry in json.loads((BUILD / "compile_commands.json").read_text()):
    if entry["file"].endswith("msm_a6xx_draw.c"):
        break
else:
    sys.exit(f"{BUILD} has no Adreno 619")
compiler, flags, skip = None, [], False
for arg in shlex.split(entry["command"]):
    if compiler is None:
        compiler = arg
    elif skip:
        skip = False
    elif arg in ("-o", "-MF", "-MQ"):
        skip = True
    elif arg not in ("-c", "-MD") and not arg.endswith(".c"):
        flags.append(arg)
libs = shlex.split(subprocess.check_output(["pkg-config", "--libs", "glib-2.0"], text=True))
with tempfile.TemporaryDirectory() as tmp:
    # Nothing here calls the few functions of QEMU that are missing
    missing = "-Wl,-undefined,dynamic_lookup" if sys.platform == "darwin" else \
        "-Wl,--unresolved-symbols=ignore-all"
    opengl = [str(SOURCES / "msm_a6xx_gl.c")] if "-DCONFIG_MSM_A6XX_GL" in flags else []
    subprocess.check_call([compiler, *flags, "-UCONFIG_MSM_A6XX_METAL",
                           f"-I{SOURCES}", str(HERE / "a6xx.c"), *opengl,
                           "-o", f"{tmp}/a6xx", missing, *libs, "-lm"], cwd=entry["directory"])
    sys.exit(subprocess.call([f"{tmp}/a6xx"]))

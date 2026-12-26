"""Make "Redmi 2 Setup.exe", one file that installs the app.

Usage: python build_setup.py [output folder]

Uses the C# compiler that is part of Windows, and Pillow for the icon.
"""
import importlib.machinery, importlib.util, os, subprocess, sys, tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
CSC = os.path.expandvars(
    r"%WINDIR%\Microsoft.NET\Framework64\v4.0.30319\csc.exe")
sys.dont_write_bytecode = True


def load(name):
    loader = importlib.machinery.SourceFileLoader(
        name, os.path.join(HERE, name + ".pyw"))
    module = importlib.util.module_from_spec(
        importlib.util.spec_from_loader(name, loader))
    loader.exec_module(module)
    return module


def compile_stub(out, icon, *more):
    subprocess.run([CSC, "/nologo", "/target:winexe", "/optimize",
                    "/r:System.Windows.Forms.dll", f"/win32icon:{icon}",
                    f"/out:{out}", *more, os.path.join(HERE, "stub.cs")],
                   check=True)


def main():
    out = os.path.join(os.path.abspath(sys.argv[1] if len(sys.argv) > 1
                                       else ROOT), "Redmi 2 Setup.exe")
    setup = load("setup")
    with tempfile.TemporaryDirectory() as tmp:
        icon, exe = os.path.join(tmp, "icon.ico"), os.path.join(tmp, setup.EXE)
        load("phone_app").draw_icon(256).save(icon, sizes=[
            (n, n) for n in (16, 20, 24, 32, 40, 48, 64, 128, 256)])
        compile_stub(exe, icon)
        files = {name: os.path.join(ROOT, name) for name in setup.FILES}
        files[setup.EXE] = exe
        for name, path in files.items():
            if name.endswith((".sh", ".S", ".c", ".ld")):
                with open(path, "rb") as f:     # WSL needs Linux line ends
                    if b"\r" in f.read():
                        sys.exit(f"{name} has Windows line ends")
        compile_stub(out, icon, "/define:SETUP", *(
            f"/resource:{path},{name}" for name, path in files.items()))
    print(out)


if __name__ == "__main__":
    main()

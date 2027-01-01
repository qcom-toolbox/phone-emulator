"""Setup for the emulated Fairphone 4 as a Windows program.

Usage: "Fairphone 4 Setup.exe" [--distro Ubuntu] [--target folder]
                               [--uninstall] [--quiet]

Like setup.pyw for the Redmi 2, whose window this is. The emulator and the
phone's storage are in WSL; setup_fp4_linux.sh makes both there.
"""
import importlib.machinery, importlib.util, os, sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.dont_write_bytecode = True
loader = importlib.machinery.SourceFileLoader(
    "setup_window", os.path.join(HERE, "setup.pyw"))
setup = importlib.util.module_from_spec(
    importlib.util.spec_from_loader("setup_window", loader))
loader.exec_module(setup)

setup.__doc__ = __doc__
setup.NAME, setup.APP, setup.PORT = "Fairphone 4", "fp4_app", 8936
setup.TARGET = os.path.join(os.environ["LOCALAPPDATA"], "Programs",
                            "Fairphone4")
EXE = setup.EXE = "Fairphone 4.exe"
setup.SETUP = r"gui\fp4_setup.pyw"
setup.KEY = (r"Software\Microsoft\Windows\CurrentVersion\Uninstall"
             r"\Fairphone4Emulator")
FILES = setup.FILES = [
    *(f"gui/{name}" for name in (
        "fp4_app.pyw", "fp4_gui.py", "fp4_hid.c", "fp4_frame.png",
        "fp4_setup.pyw", "phone_app.pyw", "phone_gui.py", "phones.py",
        "usb_link.py", "connection.py", "index.html", "setup.pyw")),
    *(f"tests/{name}" for name in (
        "fp4_android.py", "fp4_debug_boot.py", "fp4_disks.py",
        "fp4_xbl.py", "phone.py", "usbip.py")),
    *(f"firmware/pbl-fp4/{name}" for name in (
        "build.sh", "pbl.c", "pbl.h", "pbl.ld", "sha384.c", "start.S",
        "ufs.c")),
    EXE]


if __name__ == "__main__":
    setup.main()

"""Setup for the emulated Redmi 2 as a Windows program.

Usage: "Redmi 2 Setup.exe" [--distro Ubuntu] [--target folder] [--uninstall]
                           [--quiet]

build_setup.py makes that program, which contains this file and the app. It
copies the app to the user's programs, and adds icons and an entry in Windows'
list of apps. The phone itself stays where it is, inside WSL.
"""
import argparse, ctypes, importlib.machinery, importlib.util, os, queue
import shutil, subprocess, sys, threading, tkinter as tk, winreg
from tkinter import ttk

NAME, APP, PORT = "Xiaomi Redmi 2", "phone_app", 8916
SOURCE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TARGET = os.path.join(os.environ["LOCALAPPDATA"], "Programs", "Redmi2")
FILES = ["gui/phone_app.pyw", "gui/phone_gui.py", "gui/usb_link.py",
         "gui/connection.py", "gui/phones.py", "gui/index.html",
         "gui/setup.pyw", "tests/phone.py", "firmware/pbl/build.sh",
         "firmware/pbl/pbl.c", "firmware/pbl/pbl.ld", "firmware/pbl/start.S",
         "Redmi 2.exe"]
EXE, SETUP = "Redmi 2.exe", r"gui\setup.pyw"
NOTE = "python.txt"           # Which Python the program uses
PLACES = ["Desktop", "Programs"]
KEY = r"Software\Microsoft\Windows\CurrentVersion\Uninstall\Redmi2Emulator"
LINKS = r"""
$ErrorActionPreference = 'Stop'
foreach ($place in $env:R_PLACES -split ' ' -ne '') {
    $link = Join-Path ([Environment]::GetFolderPath($place)) "$env:R_NAME.lnk"
    if (-not $env:R_EXE) {
        if (Test-Path -LiteralPath $link) { Remove-Item -LiteralPath $link }
        continue
    }
    $s = (New-Object -ComObject WScript.Shell).CreateShortcut($link)
    $s.TargetPath = $env:R_EXE
    $s.Arguments = $env:R_ARGS
    $s.WorkingDirectory = $env:R_DIR
    $s.IconLocation = $env:R_EXE
    $s.Description = 'The emulated phone'
    $s.Save()
}
"""


def links(exe, places, **values):
    """Shortcuts to the program; without one, take them away"""
    subprocess.run(
        ["powershell.exe", "-NoProfile", "-Command", LINKS], check=True,
        creationflags=subprocess.CREATE_NO_WINDOW,
        env={**os.environ, "R_NAME": NAME,
             "R_EXE": exe,
             "R_PLACES": " ".join(places),
             **{f"R_{k.upper()}": v for k, v in values.items()}})


def load_app():
    path = os.path.join(SOURCE, "gui", APP + ".pyw")
    loader = importlib.machinery.SourceFileLoader(APP, path)
    module = importlib.util.module_from_spec(
        importlib.util.spec_from_loader(APP, loader))
    sys.dont_write_bytecode = True
    loader.exec_module(module)
    return module


def running():
    """The app holds a mutex for each open phone, see only_one() there"""
    kernel = ctypes.windll.kernel32
    kernel.OpenMutexW.restype = ctypes.c_void_p
    for port in range(PORT, PORT + 500, 10):
        handle = kernel.OpenMutexW(0x00100000, False, f"msm8916.redmi2.{port}")
        if handle:
            kernel.CloseHandle(ctypes.c_void_p(handle))
            return True
    return False


def pillow():
    try:
        import PIL
    except ImportError:
        return False
    return True


def problems(distro):
    """What setup cannot do by itself, or None"""
    if "WindowsApps" in sys.base_prefix:
        return ("Python from the Microsoft Store keeps its files apart from "
                "other programs, so WSL would not find the app. Please "
                "install Python from python.org and try again.")
    if running():
        return "The phone is open. Close its window first, then try again."
    if not pillow():
        return None                     # The app cannot be loaded without
    app = load_app()
    return app.Backend(PORT, distro, app.DISK).missing()


def install(target, distro, places, say):
    if not pillow():
        say("Installing Pillow, which draws the pictures...")
        subprocess.run([sys.executable, "-m", "pip", "install", "--user",
                        "--quiet", "pillow"], check=True,
                       creationflags=subprocess.CREATE_NO_WINDOW)
        importlib.invalidate_caches()
        import site
        if site.getusersitepackages() not in sys.path:
            sys.path.append(site.getusersitepackages())
    say("Looking for the phone in WSL...")
    problem = problems(distro)
    if problem:
        raise RuntimeError(problem)
    say("Copying the app...")
    for name in FILES:
        old, new = os.path.join(SOURCE, name), os.path.join(target, name)
        os.makedirs(os.path.dirname(new), exist_ok=True)
        if os.path.abspath(old) != os.path.abspath(new):
            shutil.copyfile(old, new)
    folder = os.path.dirname(sys.executable)
    with open(os.path.join(target, NOTE), "w", encoding="utf-8") as f:
        f.write(os.path.join(folder, "pythonw.exe"))
    say("Making the icons...")
    links("", PLACES)
    exe = os.path.join(target, EXE)
    links(exe, places, args=f'--distro "{distro}"', dir=target)
    with winreg.CreateKey(winreg.HKEY_CURRENT_USER, KEY) as key:
        for name, value in (
                ("DisplayName", NAME + " (emulated)"), ("DisplayIcon", exe),
                ("InstallLocation", target),
                ("UninstallString",
                 f'"{folder}\\pythonw.exe" "{target}\\{SETUP}" '
                 f'--uninstall --target "{target}"')):
            winreg.SetValueEx(key, name, 0, winreg.REG_SZ, value)
        for name in "NoModify", "NoRepair":
            winreg.SetValueEx(key, name, 0, winreg.REG_DWORD, 1)
    say("The phone is ready.")


def uninstall(target, say):
    if running():
        raise RuntimeError("The phone is open. Close its window first, then "
                           "try again.")
    links("", PLACES)
    for name in [*FILES, NOTE]:        # Nothing else that may be there
        try:
            os.unlink(os.path.join(target, name))
        except FileNotFoundError:
            pass
    for name in "gui", "tests":         # Python made these
        shutil.rmtree(os.path.join(target, name, "__pycache__"),
                      ignore_errors=True)
    os.chdir(os.path.dirname(target))
    folders = {os.path.dirname(name) for name in FILES}
    for name in [*sorted(folders - {""}), "firmware", ""]:
        try:
            os.rmdir(os.path.join(target, name))
        except OSError:
            pass                        # Not empty, or not there
    try:
        winreg.DeleteKey(winreg.HKEY_CURRENT_USER, KEY)
    except FileNotFoundError:
        pass
    say("The app is removed. The phone and its data are still in WSL.")


class Setup:
    BACK, DIM, HOT = "#202225", "#a5abb2", "#ff6900"

    def __init__(self, target, distro, remove):
        self.target, self.distro = target, distro
        self.calls, self.busy = queue.Queue(), False
        self.done = False
        self.root = root = tk.Tk()
        root.title(f"{NAME} Setup")
        root.configure(bg=self.BACK, padx=26, pady=22)
        root.resizable(False, False)
        icon = os.path.join(SOURCE, EXE)
        if os.path.exists(icon):
            root.iconbitmap(default=icon)
        there = os.path.exists(os.path.join(target, FILES[0]))
        what = "Remove" if remove else "Reinstall" if there else "Install"
        self.label(f"{what} the {NAME}" if not there or remove else
                   f"Update or reinstall the {NAME}", 17, "white", "bold")
        self.label("This removes the app and its icons. The phone, with "
                   "everything on it, stays in WSL." if remove else
                   "The emulated phone as a normal Windows program. A "
                   "phone that is there already keeps everything on it.")
        self.icons = {}
        if not remove:
            for place, text in (("Desktop", "Icon on the desktop"),
                                ("Programs", "Entry in the Start menu")):
                on = self.icons[place] = tk.BooleanVar(root, True)
                tk.Checkbutton(
                    root, text=text, variable=on, bg=self.BACK, fg="white",
                    selectcolor="#34373b", activebackground=self.BACK,
                    activeforeground="white", font=("Segoe UI", 11),
                    anchor="w").pack(fill="x")
            self.label(f"Folder: {target}", 9)
        self.status = self.label("", 11, "white")
        self.bar = ttk.Progressbar(root, mode="indeterminate", length=460)
        row = self.row = tk.Frame(root, bg=self.BACK)
        row.pack(fill="x")
        self.main = self.button(row, what, self.HOT,
                                self.remove if remove else self.install)
        self.other = self.button(row, "Cancel", "#34373b", self.close)
        root.bind("<Return>", lambda e: self.main.invoke())
        root.bind("<Escape>", lambda e: self.close())
        root.protocol("WM_DELETE_WINDOW", self.close)
        root.update_idletasks()
        root.geometry(f"+{(root.winfo_screenwidth() - root.winfo_reqwidth()) // 2}"
                      f"+{(root.winfo_screenheight() - root.winfo_reqheight()) // 3}")
        self.poll()

    def label(self, text, size=10, color=DIM, weight="normal"):
        w = tk.Label(self.root, text=text, bg=self.BACK, fg=color, anchor="w",
                     justify="left", wraplength=460,
                     font=("Segoe UI", size, weight))
        w.pack(fill="x", pady=(0, 8))
        return w

    def button(self, row, text, color, command):
        b = tk.Button(row, text=text, command=command, bg=color, fg="white",
                      activebackground="#5a5f66", activeforeground="white",
                      disabledforeground="#a5abb2", relief="flat", width=18,
                      font=("Segoe UI", 11, "bold"), pady=5)
        b.pack(side="right", padx=(8, 0))
        return b

    def install(self):
        places = [p for p, on in self.icons.items() if on.get()]
        self.work(lambda say: install(self.target, self.distro, places, say),
                  "Start the phone", self.start)

    def remove(self):
        self.work(lambda say: uninstall(self.target, say), None, None)

    def start(self):
        subprocess.Popen([os.path.join(self.target, EXE), "--distro",
                          self.distro], cwd=self.target)
        self.close()

    def work(self, job, then, command):
        self.busy = True
        self.main.config(state="disabled")
        self.other.config(state="disabled")
        self.status.config(fg="white")
        self.bar.pack(fill="x", pady=(2, 14), before=self.row)
        self.bar.start(12)

        def say(text):
            self.calls.put(lambda: self.status.config(text=text))

        def run():
            error = None
            try:
                job(say)
            except (OSError, RuntimeError, subprocess.SubprocessError) as e:
                error = str(e)
            self.calls.put(lambda: done(error))

        def done(error):
            self.busy = False
            self.bar.stop()
            self.bar.pack_forget()
            self.other.config(state="normal", text="Close")
            if error:
                self.status.config(text=error, fg="#ff9a7a")
                self.main.config(state="normal", text="Try again")
            elif then:
                self.main.config(state="normal", text=then, command=command)
            else:
                self.main.pack_forget()
        threading.Thread(target=run, daemon=True).start()

    def close(self):
        if not self.busy:               # Half an app would be left
            self.done = True
            self.root.destroy()

    def poll(self):
        try:
            while True:
                self.calls.get_nowait()()
        except queue.Empty:
            pass
        if not self.done:
            self.root.after(50, self.poll)


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--distro", default="Ubuntu")
    ap.add_argument("--target", default=TARGET)
    ap.add_argument("--uninstall", action="store_true")
    ap.add_argument("--quiet", action="store_true", help="without a window")
    args = ap.parse_args()
    target = os.path.abspath(args.target)
    if args.quiet:
        try:
            if args.uninstall:
                uninstall(target, print)
            else:
                install(target, args.distro, PLACES, print)
        except RuntimeError as e:
            sys.exit(str(e))
        return
    ctypes.windll.shcore.SetProcessDpiAwareness(1)
    Setup(target, args.distro, args.uninstall).root.mainloop()


if __name__ == "__main__":
    main()

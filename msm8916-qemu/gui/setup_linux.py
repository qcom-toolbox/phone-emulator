"""Setup for the emulated Redmi 2 on Linux; setup_linux.sh starts it.

Usage: redmi2-setup.run [--uninstall] [--quiet [--firmware file]]

Builds the emulator for this computer, makes the phone's storage from the
firmware package that the user has, and adds the app to the desktop's menu.
Everything goes into the user's own folders; only the distribution's packages
need root, and setup_linux.sh has asked for them before.
"""
import argparse, glob, hashlib, json, os, queue, re, shutil, signal
import subprocess, sys, tarfile, tempfile, threading, tkinter as tk, zlib
from tkinter import filedialog, messagebox, ttk

NAME = "Xiaomi Redmi 2"
SOURCE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SHARE = os.environ.get("XDG_DATA_HOME") or os.path.expanduser("~/.local/share")
CACHE = os.environ.get("XDG_CACHE_HOME") or os.path.expanduser("~/.cache")
TARGET = os.path.join(SHARE, "redmi2")
BUILD = os.path.join(CACHE, "redmi2")
APP = os.path.join(TARGET, "app")
DISK = os.path.join(TARGET, "phone.qcow2")
NOTE = os.path.join(TARGET, "phone.json")       # See phones.py
MORE = os.path.join(TARGET, "phones")
FACTORY = os.path.join(TARGET, "factory.img")
COMMAND = os.path.expanduser("~/.local/bin/redmi2")
ENTRY = os.path.join(SHARE, "applications", "redmi2.desktop")
FILES = ["gui/phone_app.pyw", "gui/linux.py", "gui/phone_gui.py",
         "gui/usb_link.py", "gui/connection.py", "gui/phones.py",
         "gui/index.html", "gui/setup_linux.py", "tests/phone.py",
         "firmware/pbl/pbl.elf"]
GIB = 1 << 30


def desktop_folder():
    try:
        path = subprocess.check_output(["xdg-user-dir", "DESKTOP"],
                                       text=True).strip()
    except (OSError, subprocess.CalledProcessError):
        path = os.path.expanduser("~/Desktop")
    # Without a desktop folder it answers with the home folder
    same = os.path.realpath(path) == os.path.realpath(os.path.expanduser("~"))
    return path if os.path.isdir(path) and not same else None


def running():
    """Any phone: each has a lock of its own, see linux.only_one()"""
    import fcntl
    folder = os.environ.get("XDG_RUNTIME_DIR") or tempfile.gettempdir()
    for path in glob.glob(os.path.join(
            glob.escape(folder), f"redmi2-{os.getuid()}-*.lock")):
        try:
            with open(path, "a") as f:
                fcntl.flock(f, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except OSError:
            return True
    return False


class Job:
    """The work itself; say(text) and part(0..1 or None) tell about it"""

    def __init__(self, say, part=lambda value: None):
        self.say, self.part = say, part
        self.proc, self.stopped = None, False

    def stop(self):
        self.stopped = True
        if self.proc and self.proc.poll() is None:
            os.killpg(self.proc.pid, signal.SIGTERM)

    def check(self):
        if self.stopped:
            raise RuntimeError("Stopped. Nothing of the phone was changed; "
                               "setup can go on later.")

    def install(self, rom, icons):
        if running():
            raise RuntimeError("The phone is open. Close its window first, "
                               "then try again.")
        if not rom and not os.path.exists(DISK):
            raise RuntimeError("Choose the phone's firmware package first.")
        os.makedirs(TARGET, exist_ok=True)
        os.makedirs(BUILD, exist_ok=True)
        need = (3 if rom else 0) + (0 if self.built() else 3)
        for folder in TARGET, BUILD:
            if shutil.disk_usage(folder).free < need * GIB:
                raise RuntimeError(f"Setup needs about {need} GB of free "
                                   f"space in {folder}.")
        with tempfile.TemporaryDirectory(dir=TARGET) as tmp:
            if rom:                 # First, as building takes minutes
                self.unpack(rom, tmp)
            self.emulator()
            if rom:
                self.storage(tmp)
        self.check()
        self.say("Adding the app...")
        self.part(None)
        for name in FILES:
            new = os.path.join(APP, name)
            os.makedirs(os.path.dirname(new), exist_ok=True)
            shutil.copyfile(os.path.join(SOURCE, name), new)
        self.entries(icons)
        self.say("The phone is ready." + (
            " Its very first start takes 10 to 15 minutes, because Android "
            "prepares every app." if rom else ""))

    def sources(self):
        """Changes when anything the emulator is built from changes"""
        h = hashlib.sha256()
        for top in "overlay", "patches", "build.sh":
            path = os.path.join(SOURCE, top)
            names = [path] if os.path.isfile(path) else sorted(
                os.path.join(d, f) for d, _, fs in os.walk(path) for f in fs)
            for name in names:
                with open(name, "rb") as f:
                    h.update(os.path.relpath(name, SOURCE).encode() + b"\0" +
                             f.read())
        return h.hexdigest()

    def built(self):
        try:
            with open(os.path.join(TARGET, "bin", "version")) as f:
                return f.read() == self.sources()
        except OSError:
            return False

    def emulator(self):
        if self.built():
            return
        self.say("Fetching the emulator's source code...")
        # Patches of another version may not fit on a tree that has some
        src = os.path.join(BUILD, "qemu")
        note, version = os.path.join(BUILD, "version"), self.sources()
        try:
            with open(note) as f:
                same = f.read() == version
        except OSError:
            same = False
        if not same:
            shutil.rmtree(src, ignore_errors=True)
            with open(note, "w") as f:
                f.write(version)
        with open("/proc/meminfo") as f:
            free = int(re.search(r"MemAvailable:\s+(\d+)", f.read())[1])
        jobs = max(1, min((os.cpu_count() or 1) * 3 // 4, free >> 20))
        log = os.path.join(BUILD, "build.log")
        with open(log, "w", buffering=1) as f:
            self.proc = subprocess.Popen(
                ["bash", os.path.join(SOURCE, "build.sh"), src],
                env={**os.environ, "JOBS": str(jobs)}, text=True,
                errors="replace", stdin=subprocess.DEVNULL,
                stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                start_new_session=True)
            for line in self.proc.stdout:
                f.write(line)
                m = re.match(r"\[(\d+)/(\d+)\]", line)
                if m:
                    self.say("Building the emulator for this computer...")
                    self.part(int(m[1]) / int(m[2]))
                elif "configure" in line or "meson" in line:
                    self.say("Preparing the emulator...")
        self.check_build(self.proc.wait(), log)
        out = os.path.join(TARGET, "bin")
        os.makedirs(out, exist_ok=True)
        for name in "qemu-system-aarch64", "qemu-img":
            # Not over the old file: a program may still use that
            shutil.copy2(os.path.join(src, "build", name),
                         os.path.join(out, name + ".new"))
            os.replace(os.path.join(out, name + ".new"),
                       os.path.join(out, name))
        with open(os.path.join(out, "version"), "w") as f:
            f.write(version)
        self.part(None)

    def check_build(self, code, log):
        self.check()
        if code:
            with open(log, errors="replace") as f:
                end = "".join(f.readlines()[-6:])
            raise RuntimeError(f"The emulator could not be built:\n{end}\n"
                               f"All messages are in {log}")

    def unpack(self, rom, tmp):
        """The images of a firmware package, if it has all that is needed"""
        self.say("Unpacking the firmware...")
        self.part(None)
        try:
            with tarfile.open(rom) as t:
                for m in t:
                    self.check()
                    folder, name = os.path.split(m.name)
                    if m.isfile() and os.path.basename(folder) == "images":
                        with open(os.path.join(tmp, name), "wb") as f:
                            shutil.copyfileobj(t.extractfile(m), f, 1 << 20)
        except (tarfile.TarError, EOFError, zlib.error) as e:
            raise RuntimeError("This file is damaged or no firmware package: "
                               f"{e}")
        sys.path.append(os.path.join(SOURCE, "tests"))
        import mkemmc
        missing = mkemmc.missing(tmp)
        if missing:
            raise RuntimeError("This is not a firmware package for this "
                               f"phone: it has no {missing[0]}.")

    def storage(self, tmp):
        """The phone as it left the factory, and a layer for changes"""
        self.say("Making the phone's storage...")
        import mkemmc
        mkemmc.build(tmp, os.path.join(tmp, "factory.img"))
        self.check()
        os.replace(os.path.join(tmp, "factory.img"), FACTORY)
        if os.path.exists(DISK):
            os.replace(DISK, DISK + ".old")
        subprocess.run(
            [os.path.join(TARGET, "bin", "qemu-img"), "create", "-q", "-f",
             "qcow2", "-F", "raw", "-b", FACTORY, DISK], check=True)
        with open(NOTE, "w") as f:
            json.dump({"fresh": True}, f)

    def entries(self, icons):
        sys.path.insert(0, os.path.join(APP, "gui"))
        import importlib.machinery, importlib.util
        loader = importlib.machinery.SourceFileLoader(
            "phone_app", os.path.join(APP, "gui", "phone_app.pyw"))
        app = importlib.util.module_from_spec(
            importlib.util.spec_from_loader("phone_app", loader))
        sys.dont_write_bytecode = True
        loader.exec_module(app)
        icon = os.path.join(TARGET, "redmi2.png")
        app.draw_icon(256).save(icon)
        os.makedirs(os.path.dirname(COMMAND), exist_ok=True)
        with open(COMMAND, "w") as f:
            f.write(f"""#!/bin/sh
# The emulated Redmi 2, made by its setup
if [ "$1" = --uninstall ]; then
    exec '{sys.executable}' '{APP}/gui/setup_linux.py' "$@"
fi
export QEMU='{TARGET}/bin/qemu-system-aarch64'
[ $# -gt 0 ] || set -- '{DISK}'
exec '{sys.executable}' '{APP}/gui/phone_app.pyw' "$@"
""")
        os.chmod(COMMAND, 0o755)
        text = f"""[Desktop Entry]
Type=Application
Name={NAME}
Comment=The emulated phone
Exec="{COMMAND}"
Icon={icon}
Terminal=false
Categories=System;Emulator;
StartupWMClass=Redmi2
Actions=uninstall;

[Desktop Action uninstall]
Name=Remove this program
Exec="{COMMAND}" --uninstall
"""
        desktop = desktop_folder()
        for on, path in ((True, ENTRY), (icons, desktop and os.path.join(
                desktop, "redmi2.desktop"))):
            if on and path:
                os.makedirs(os.path.dirname(path), exist_ok=True)
                with open(path, "w") as f:
                    f.write(text)
                os.chmod(path, 0o755)

    def uninstall(self, data):
        """data: the phone itself too"""
        if running():
            raise RuntimeError("The phone is open. Close its window first, "
                               "then try again.")
        desktop = desktop_folder()
        for path in (COMMAND, ENTRY, os.path.join(TARGET, "redmi2.png"),
                     desktop and os.path.join(desktop, "redmi2.desktop"),
                     *([DISK, DISK + ".old", NOTE, FACTORY, *glob.glob(
                         os.path.join(glob.escape(TARGET),
                                      "phone-before-*.qcow2"))]
                       if data else [])):
            if path and os.path.exists(path):
                os.unlink(path)
        for path in (APP, os.path.join(TARGET, "bin"), BUILD,
                     *([MORE] if data else [])):
            shutil.rmtree(path, ignore_errors=True)
        try:
            os.rmdir(TARGET)
        except OSError:
            pass                        # The phone is still there
        self.say("The program and the phone are removed." if data or
                 not os.path.exists(TARGET) else
                 f"The program is removed. The phone is still in {TARGET}.")


class Setup:
    BACK, DIM, HOT = "#202225", "#a5abb2", "#ff6900"

    def __init__(self, remove):
        self.calls, self.job, self.done = queue.Queue(), None, False
        self.root = root = tk.Tk(className="redmi2-setup")
        root.title(f"{NAME} Setup")
        root.configure(bg=self.BACK, padx=26, pady=22)
        root.resizable(False, False)
        there = os.path.exists(os.path.join(APP, FILES[0]))
        what = "Remove" if remove else "Reinstall" if there else "Install"
        self.label(f"{what} the {NAME}" if not there or remove else
                   f"Update or reinstall the {NAME}", 17, "white", "bold")
        self.label("This removes the program." if remove else
                   "Setup builds the emulator for this computer, which takes "
                   "some minutes, and adds the phone to your menu.")
        self.icon = tk.BooleanVar(root, bool(desktop_folder()))
        self.data = tk.BooleanVar(root, False)
        self.rom = tk.StringVar(root)
        if remove:
            if os.path.exists(DISK):
                self.check("Also delete all phones and everything on them",
                           self.data)
        else:
            if os.path.exists(DISK):
                self.label("Your phone is there already and keeps everything "
                           "on it.")
            else:
                self.package()
            if desktop_folder():
                self.check("Icon on the desktop", self.icon)
        self.status = self.label("", 11, "white")
        self.bar = ttk.Progressbar(root, length=500)
        row = self.row = tk.Frame(root, bg=self.BACK)
        row.pack(fill="x", pady=(8, 0))
        self.main = self.button(row, what, self.HOT,
                                self.remove if remove else self.install)
        self.other = self.button(row, "Cancel", "#34373b", self.close)
        root.bind("<Escape>", lambda e: self.close())
        root.protocol("WM_DELETE_WINDOW", self.close)
        self.poll()

    def package(self):
        self.label("The phone needs the original firmware of a Redmi 2 "
                   "(wt88047). It belongs to its makers and is not part of "
                   "this program. Choose the package you have:")
        row = tk.Frame(self.root, bg=self.BACK)
        row.pack(fill="x", pady=(0, 6))
        self.button(row, "Choose the file…", "#34373b", self.choose,
                    "left")
        self.file = self.label("No file chosen yet", 9)

    def choose(self):
        path = filedialog.askopenfilename(
            parent=self.root, title="Firmware package",
            filetypes=[("Firmware package", "*.tgz *.tar.gz *.tar"),
                       ("All files", "*")])
        if path:
            self.rom.set(path)
            self.file.config(text=os.path.basename(path), fg="white")

    def label(self, text, size=10, color=DIM, weight="normal"):
        w = tk.Label(self.root, text=text, bg=self.BACK, fg=color, anchor="w",
                     justify="left", wraplength=500,
                     font=("Sans", size, weight))
        w.pack(fill="x", pady=(0, 8))
        return w

    def check(self, text, on):
        tk.Checkbutton(
            self.root, text=text, variable=on, bg=self.BACK, fg="white",
            selectcolor="#34373b", activebackground=self.BACK, anchor="w",
            activeforeground="white", highlightthickness=0,
            font=("Sans", 11)).pack(fill="x", pady=(0, 6))

    def button(self, row, text, color, command, side="right"):
        b = tk.Button(row, text=text, command=command, bg=color, fg="white",
                      activebackground="#5a5f66", activeforeground="white",
                      disabledforeground="#a5abb2", relief="flat", width=16,
                      highlightthickness=0, font=("Sans", 11, "bold"), pady=5)
        b.pack(side=side, padx=(0, 8) if side == "left" else (8, 0))
        return b

    def install(self):
        rom, icon = self.rom.get(), self.icon.get()
        self.work(lambda job: job.install(rom, icon), "Start the phone",
                  self.start)

    def remove(self):
        data = self.data.get()
        if data and not messagebox.askyesno(
                NAME, "Delete all phones with their apps, pictures and "
                "settings? This cannot be undone.", icon="warning", default="no",
                parent=self.root):
            return
        self.work(lambda job: job.uninstall(data))

    def start(self):
        subprocess.Popen([COMMAND], start_new_session=True,
                         stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                         stderr=subprocess.DEVNULL)
        self.close()

    def work(self, task, then=None, command=None):
        self.main.config(state="disabled")
        self.status.config(fg="white")
        self.bar.pack(fill="x", pady=(2, 8), before=self.row)
        shown = [""]

        def say(text):
            if text != shown[0]:
                shown[0] = text
                self.calls.put(lambda: self.status.config(text=text))

        def part(value):
            def show():
                if value is None:
                    self.bar.config(mode="indeterminate")
                    self.bar.start(15)
                else:
                    self.bar.stop()
                    self.bar.config(mode="determinate", value=value * 100)
            self.calls.put(show)
        job = self.job = Job(say, part)
        part(None)

        def run():
            error = None
            try:
                task(job)
            except (Exception, SystemExit) as e:    # mkemmc uses the latter
                error = str(e) or repr(e)
            self.calls.put(lambda: done(error))

        def done(error):
            self.job = None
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
        if self.job:                    # done() follows
            self.other.config(state="disabled")
            self.job.stop()
            return
        self.done = True
        self.root.destroy()

    def poll(self):
        try:
            while not self.done:
                self.calls.get_nowait()()
        except queue.Empty:
            pass
        if not self.done:
            self.root.after(50, self.poll)


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--uninstall", action="store_true")
    ap.add_argument("--quiet", action="store_true", help="without a window")
    ap.add_argument("--firmware", help="the phone's firmware package")
    args = ap.parse_args()
    if not args.quiet:
        Setup(args.uninstall).root.mainloop()
        return
    said = [None]

    def say(text):
        if text != said[0]:
            print(text, flush=True)
        said[0] = text
    job = Job(say)
    try:
        if args.uninstall:
            job.uninstall(False)
        else:
            job.install(args.firmware and
                        os.path.abspath(args.firmware), True)
    except RuntimeError as e:
        sys.exit(str(e))


if __name__ == "__main__":
    main()

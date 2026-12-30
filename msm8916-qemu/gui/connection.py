"""Adb and fastboot of this computer, and the window about them."""
import os, shutil, subprocess, sys, tempfile, tkinter as tk

WINDOWS, MAC = sys.platform == "win32", sys.platform == "darwin"
QUIET = {"creationflags": subprocess.CREATE_NO_WINDOW} if WINDOWS else {}
MISSING = ("Adb and fastboot are not installed on this computer. Install them "
           "with your package manager (android-tools; on Debian and Ubuntu adb "
           "and fastboot)." if not (WINDOWS or MAC) else
           "Adb and fastboot are not installed on this computer. In a "
           "terminal: brew install --cask android-platform-tools" if MAC else
           "Adb and fastboot are not installed on this computer. In a command "
           "window: winget install Google.PlatformTools")
TERMINALS = ("xdg-terminal-exec", "konsole -e", "gnome-terminal --",
             "ptyxis -s --", "kgx -e", "xfce4-terminal -x",
             "mate-terminal -x", "kitty", "alacritty -e", "foot", "xterm -e")


def tool(name):
    places = [os.environ.get("PATH", "")]
    if WINDOWS:
        places += [os.path.expandvars(r"%ProgramFiles%\platform-tools"),
                   os.path.expandvars(
                       r"%LOCALAPPDATA%\Android\Sdk\platform-tools")]
    return shutil.which(name, path=os.pathsep.join(places))


class Tools:
    """What the app does with adb by itself"""

    def __init__(self):
        self.adb, self.fastboot = tool("adb"), tool("fastboot")
        self.address = None         # Where adb was connected to
        self.tries, self.state = 0, None

    def run(self, *args, secs=10):
        try:
            r = subprocess.run([self.adb, *args], stdin=subprocess.DEVNULL,
                               capture_output=True, timeout=secs, **QUIET)
        except (OSError, subprocess.TimeoutExpired) as e:
            return False, str(e)
        return r.returncode == 0, (r.stdout + r.stderr).decode(
            errors="replace").strip()

    def look(self, info):
        """Connect once the phone offers ADB; notes what adb thinks of it"""
        if not self.adb or not info or info.get("usb") != "adb":
            self.tries, self.state = 0, None
            return
        self.address = f"127.0.0.1:{info['ports']['adb']}"
        if not info["client"]:
            self.state = None
            # Not for ever: somebody may have disconnected it on purpose
            if self.tries < 5:
                self.tries += 1
                self.run("connect", self.address)
            return
        ok, text = self.run("-s", self.address, "get-state")
        self.state = text if ok else ("unauthorized" if "unauthorized" in text
                                      else None)

    def ready(self):
        return self.state in ("device", "recovery")

    def reboot(self, mode):
        """Lets Android write everything first; False if it still runs.

        Xiaomi's Android answers "reboot bootloader is disabled".
        """
        if not self.ready():
            return False
        where = {"recovery": ["recovery"], "fastboot": ["bootloader"]}
        ok, text = self.run("-s", self.address, "reboot",
                            *where.get(mode, []))
        if ok and not text:
            return True
        self.run("-s", self.address, "shell", "sync", secs=20)
        return False

    def leave(self):
        if self.address:
            try:
                subprocess.Popen([self.adb, "disconnect", self.address],
                                 stdin=subprocess.DEVNULL,
                                 stdout=subprocess.DEVNULL,
                                 stderr=subprocess.DEVNULL, **QUIET)
            except OSError:
                pass

    def terminal(self, ports, name="Redmi 2"):
        """A command window in which adb and fastboot mean this phone"""
        serial = f"127.0.0.1:{ports['adb']}"
        network = f"tcp:127.0.0.1:{ports['fastboot']}"
        env = {**os.environ, "ANDROID_SERIAL": serial}
        home = os.path.expanduser("~")
        if WINDOWS:
            env["PATH"] = os.pathsep.join(
                [env.get("PATH", ""), os.path.dirname(self.adb)])
            # A string: cmd has its own idea of quotes
            subprocess.Popen(
                f'cmd.exe /k "title {name} & doskey fastboot='
                f'fastboot.exe -s {network} $* & echo adb and fastboot reach '
                f'the emulated {name} here. & echo Try: adb shell"', env=env,
                cwd=home, creationflags=subprocess.CREATE_NEW_CONSOLE)
            return
        prefix = name.lower().replace(" ", "") + "-"
        with tempfile.NamedTemporaryFile("w", prefix=prefix, suffix=".sh",
                                         delete=False) as f:
            f.write(f"rm -f '{f.name}'\n[ -f ~/.bashrc ] && . ~/.bashrc\n"
                    f"export ANDROID_SERIAL={serial}\n"
                    f'fastboot() {{ command fastboot -s {network} "$@"; }}\n'
                    f"echo 'adb and fastboot reach the emulated {name} here. "
                    "Try: adb shell'\n")
        if MAC:                     # Terminal opens files of this kind
            start = f.name[:-3] + ".command"
            with open(start, "w") as c:
                c.write(f"#!/bin/bash\nrm -f '{start}'\n"
                        f"exec bash --rcfile '{f.name}' -i\n")
            os.chmod(start, 0o700)
            subprocess.Popen(["open", "-a", "Terminal", start])
            return
        for t in TERMINALS:
            t = t.split()
            if shutil.which(t[0]):
                subprocess.Popen([*t, "bash", "--rcfile", f.name, "-i"],
                                 env=env, cwd=home, start_new_session=True)
                return
        os.unlink(f.name)
        raise OSError("No terminal program was found.")


class Connection:
    """The window about the USB cable, adb and fastboot"""

    BACK, FRONT, DIM, EDGE = "#202225", "#f1f2f3", "#a5abb2", "#34373b"

    def __init__(self, app, font):
        self.app, self.font, self.info = app, font, None
        self.win = win = tk.Toplevel(app.root, bg=self.BACK, padx=16, pady=12)
        win.title("Connection to this computer")
        win.iconphoto(False, app.icon)
        win.resizable(False, False)
        win.columnconfigure(0, weight=1)
        self.head("USB")
        self.status = self.label("", fg=self.FRONT)
        self.computer = tk.BooleanVar(win, True)
        for text, value in (("The cable leads to this computer", True),
                            ("The cable leads to a wall charger", False)):
            self.place(tk.Radiobutton(
                win, text=text, value=value, variable=self.computer,
                command=self.switch, anchor="w", bg=self.BACK, fg=self.FRONT,
                selectcolor=self.EDGE, activebackground=self.BACK,
                activeforeground=self.FRONT, font=(font, 9)))
        self.head("Commands")
        ports = app.info["ports"]
        self.command(f"adb connect 127.0.0.1:{ports['adb']}")
        self.command(f"adb -s 127.0.0.1:{ports['adb']} shell")
        self.command(f"fastboot -s tcp:127.0.0.1:{ports['fastboot']} "
                     "getvar product")
        self.command(f"fastboot -s tcp:127.0.0.1:{ports['fastboot']} reboot")
        self.label("The app connects adb by itself. Fastboot lists no phones "
                   "on the network under “fastboot devices”: always "
                   "give it the address, or use the command window.")
        self.shell = self.button(win, "Open a command window", self.open)
        self.place(self.shell, pady=(6, 0))
        self.head("Boot / Restart into")
        row = self.place(tk.Frame(win, bg=self.BACK))
        self.restarts = []
        for i, (mode, name) in enumerate(app.PLACES.items()):
            b = self.button(row, name, lambda m=mode: self.boot(m))
            b.grid(row=0, column=i, sticky="ew", padx=2)
            row.columnconfigure(i, weight=1)
            self.restarts.append(b)
        win.bind("<Escape>", lambda e: self.close())
        win.protocol("WM_DELETE_WINDOW", self.close)
        self.update(app.info)

    def place(self, widget, **more):
        widget.grid(row=self.win.grid_size()[1], column=0, sticky="ew",
                    **more)
        return widget

    def label(self, text, **more):
        return self.place(tk.Label(self.win, text=text, anchor="w",
                                   justify="left", wraplength=430,
                                   font=(self.font, 9), **{
                                       "bg": self.BACK, "fg": self.DIM,
                                       **more}))

    def head(self, text):
        self.label(text, fg=self.FRONT).config(
            font=(self.font, 11, "bold"), pady=4)

    def button(self, parent, text, command):
        return tk.Button(parent, text=text, command=command, bg=self.EDGE,
                         fg=self.FRONT, activebackground="#4a4e53",
                         activeforeground=self.FRONT, relief="flat",
                         font=(self.font, 9), disabledforeground="#6d737a")

    def command(self, text):
        row = self.place(tk.Frame(self.win, bg=self.BACK), pady=2)
        entry = tk.Entry(row, width=52, relief="flat", font=(
            "Consolas" if WINDOWS else "Menlo" if MAC else "Monospace", 10), fg=self.FRONT,
            readonlybackground="#121315")
        entry.insert(0, text)
        entry.config(state="readonly")
        entry.pack(side="left", fill="x", expand=True, ipady=4)

        btn = self.button(row, "Copy", None)

        def copy():
            self.win.clipboard_clear()
            self.win.clipboard_append(text)
            self.win.update()
            btn.config(text="Copied")
            self.win.after(1200, lambda: btn.winfo_exists() and
                           btn.config(text="Copy"))
        btn.config(command=copy)
        btn.pack(side="left", padx=(6, 0))

    def boot(self, mode):
        if self.app.info and self.app.info["running"]:
            self.app.restart(mode)
        else:
            self.app.start(mode)

    def switch(self):
        on = self.computer.get()
        self.app.work("Plugging the cable in…",
                      lambda: self.app.backend.post("/computer", on))

    def open(self):
        try:
            self.app.tools.terminal(self.app.info["ports"],
                                    getattr(self.app, "TITLE", "Redmi 2"))
        except OSError as e:
            self.app.complain(e)

    def update(self, info):
        tools, usb = self.app.tools, info and info.get("usb")
        on = bool(info and info["running"])
        if info and not self.app.busy:
            self.computer.set(info["computer"])
        if not on:
            text = "The phone is off."
        elif info["usb_problem"]:
            text = f"Another program is in the way. {info['usb_problem']}"
        elif not info["computer"]:
            text = "The phone only charges."
        elif usb == "fastboot":
            text = "●  Fastboot is ready."
        elif usb == "adb" and tools.state == "unauthorized":
            text = ("●  Connected. Now allow USB debugging for this computer "
                    "on the phone's screen.")
        elif usb == "adb":
            text = "●  ADB is ready." + (
                " Adb is connected." if tools.ready() else "")
        elif usb == "other":
            steps = ("Settings, About phone, tap “Build number” seven "
                     "times. Then System, Developer options, USB debugging."
                     if "Fairphone" in getattr(self.app, "TITLE", "") else
                     "Settings, About phone, tap “MIUI version” seven "
                     "times. Then Additional settings, Developer options, "
                     "USB debugging.")
            text = f"●  Connected, but USB debugging is off. On the phone: {steps}"
        else:
            text = ("The phone does not answer on USB yet. While it starts "
                    "that is normal.")
        if not (tools.adb and tools.fastboot):
            text += "\n" + MISSING
        self.status.config(text=text)
        self.shell.config(state="normal" if tools.adb else "disabled")
        for b in self.restarts:
            b.config(state="normal" if info and not self.app.busy
                     else "disabled")

    def close(self):
        self.app.connection = None
        self.win.destroy()

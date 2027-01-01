"""The emulated Redmi 2 as a program: a window shaped like the phone.

Usage: pythonw phone_app.pyw [--port 8916] [--distro Ubuntu] [disk.qcow2]

On Windows the disk is a path inside WSL, where the emulator runs; on Linux
everything runs directly and --distro means nothing. Needs Pillow.
"Redmi 2 Setup.exe" (build_setup.py) and redmi2-setup.run
(build_setup_linux.py) install it.
Closing the window makes a savepoint. The next time the launcher asks whether
to continue there or to start the phone cold.
"""
import argparse, ctypes, http.client, json, math, os, queue, subprocess
import sys, tempfile, threading, time, tkinter as tk
from tkinter import filedialog, messagebox, simpledialog

from PIL import Image, ImageDraw, ImageTk

from connection import Connection, Tools

WINDOWS, MAC = sys.platform == "win32", sys.platform == "darwin"
if not WINDOWS:
    import linux
if MAC:
    import mac

TITLE = "Xiaomi Redmi 2"
FONT = "Segoe UI" if WINDOWS else "Helvetica Neue" if MAC else "Sans"
HERE = os.path.dirname(os.path.abspath(__file__))
DISK = "~/msm8916-qemu/work/phone.qcow2"
# This colour is see-through
CLEAR = "systemTransparent" if MAC else "#010203"
BODY, EDGE, METAL, RED = "#17181a", "#34373b", "#4a4e53", "#e5432f"
# In thousandths of the phone's height: 134 x 67.2 mm, display 4.7 inches
WIDTH, SCREEN = 501, (32, 104, 469, 881)
SIDE = {"volumeup": (190, 252), "volumedown": (254, 316), "power": (350, 416)}
TOUCH = {"menu": 0, "ac_home": 1, "ac_back": 2}
TOOLS = ["close", "minimize", "more", "controls"]
SHORTEST = 0.15             # The slow phone misses a shorter touch
# The first time Android prepares every app
BOOT_SECS, FIRST_SECS = 180, 480 if MAC else 900
NEAR = 1000                 # Proximity with something before the sensor
SIZES = {"Small": 0.6, "Medium": 0.78, "Large": 0.97}


def draw_icon(size):
    big = 4
    k = size * big / 64
    im = Image.new("RGBA", (size * big, size * big))
    d = ImageDraw.Draw(im)
    d.rounded_rectangle([v * k for v in (15, 1, 49, 62)], 6 * k, BODY,
                        "#8a9098", round(2 * k))
    d.rectangle([v * k for v in (19, 9, 45, 51)], "#ff6900")
    d.rounded_rectangle([v * k for v in (28, 54, 36, 59)], 2 * k, None,
                        "white", round(k))
    return im.resize((size, size), Image.LANCZOS)


class Backend:
    """The program in WSL that runs the phone"""

    program = "phone_gui.py"
    file = ""                   # What the phone's folder contains, if it is one
    machine = "wt88047"
    compiler = "arm-none-eabi-gcc"          # For the first boot code
    package = "gcc-arm-none-eabi"

    def __init__(self, port, distro, disk):
        self.port, self.distro, self.disk = port, distro, disk
        self.proc, self.log = None, None
        self.links = threading.local()

    def call(self, path, body=None, post=False, timeout=15):
        """Each thread keeps its connection: a new one takes much longer"""
        c = getattr(self.links, "link", None)
        if not c:
            c = self.links.link = http.client.HTTPConnection("127.0.0.1",
                                                             self.port)
        c.timeout = timeout
        if c.sock:
            c.sock.settimeout(timeout)
        try:
            c.request("POST" if post else "GET", path,
                      json.dumps(body) if post else None)
            r = c.getresponse()
            data = r.read()
        except (OSError, http.client.HTTPException):
            c.close()               # The next call connects again
            raise
        if r.status >= 400:
            try:
                text = json.loads(data)
            except ValueError:
                text = data.decode(errors="replace")
            raise RuntimeError(text or r.reason)
        return r, data

    def post(self, path, body=None, timeout=15):
        return json.loads(self.call(path, body, True, timeout)[1])

    def phones(self):
        return json.loads(self.call("/phones")[1])

    def open(self, phone):
        """Another phone, in a program of its own"""
        subprocess.Popen(
            [sys.executable, os.path.abspath(__file__), "--port",
             str(phone["port"]), "--distro", self.distro, phone["disk"]],
            stdin=subprocess.DEVNULL, start_new_session=True)

    def state(self):
        return json.loads(self.call("/state")[1])

    def missing(self):
        """What the phone needs and is not there, in words for its user"""
        if not WINDOWS:
            qemu = os.environ.get("QEMU", os.path.expanduser(
                "~/msm8916-qemu/qemu/build/qemu-system-aarch64"))
            for path, what in ((qemu, "The emulator"),
                               (self.disk, "The phone's storage")):
                if not os.path.exists(os.path.expanduser(path)):
                    return f"{what} is missing. Run its setup again.\n{path}"
            return None
        test = ('[ -x "${QEMU:-$HOME/msm8916-qemu/qemu/build/'
                'qemu-system-aarch64}" ] || { echo NOQEMU; exit; }; '
                '[ -f "${0/#\\~/$HOME}$1" ] || { echo NODISK; exit; }; '
                'command -v "$2" >/dev/null || echo NOGCC; '
                '"${QEMU:-$HOME/msm8916-qemu/qemu/build/'
                'qemu-system-aarch64}" -M help | grep -q "^$3 " || '
                'echo OLDQEMU; '
                'echo READY')
        try:
            r = subprocess.run(
                ["wsl.exe", "-d", self.distro, "--exec", "bash", "-c", test,
                 self.disk, self.file, self.compiler, self.machine],
                stdin=subprocess.DEVNULL, capture_output=True,
                timeout=90, creationflags=subprocess.CREATE_NO_WINDOW,
                env={**os.environ, "WSL_UTF8": "1"})
        except FileNotFoundError:
            return ("The phone runs in WSL, the Linux inside Windows, which "
                    "is not installed.")
        except subprocess.TimeoutExpired:
            return ("WSL, the Linux inside Windows, does not answer. It may "
                    "be out of memory: close programs in it, or restart the "
                    "computer.")
        text = (r.stdout + r.stderr).replace(b"\0", b"").decode(
            errors="replace")
        if "NOQEMU" in text:
            return (f"The emulator is not built yet. Open {self.distro} in "
                    "the project's folder and run: bash build.sh")
        if "NODISK" in text:
            return (f"The phone's storage is missing:\n{self.disk} in "
                    f"{self.distro}")
        if "NOGCC" in text:
            return (f"A program is missing. Open {self.distro} and run:\n"
                    f"sudo apt install {self.package}")
        if "OLDQEMU" in text:
            return (f"The emulator is from before this phone. Open "
                    f"{self.distro} in the project's folder and run: "
                    "bash build.sh")
        if "READY" not in text:
            return (f"{self.distro} in WSL does not start:\n"
                    f"{text.strip()[-600:]}")
        return None

    def connect(self):
        """Use the backend that runs already, or start one"""
        try:
            self.state()
            return
        except (OSError, http.client.HTTPException):
            pass
        problem = self.missing()
        if problem:
            raise RuntimeError(problem)
        self.log = tempfile.TemporaryFile()
        if WINDOWS:
            # Without --exec another shell would expand the arguments
            command = ["wsl.exe", "-d", self.distro, "--cd", HERE, "--exec",
                       "bash", "-c", 'exec python3 "$2" --wait '
                       '--port "$0" "${1/#\\~/$HOME}"', str(self.port),
                       self.disk, self.program]
            how = {"creationflags": subprocess.CREATE_NO_WINDOW}
        else:
            # In a session of its own: Ctrl+C is for the window, which saves
            command = [sys.executable, os.path.join(HERE, self.program),
                       "--wait", "--port", str(self.port),
                       os.path.expanduser(self.disk)]
            how = {"start_new_session": True}
        self.proc = subprocess.Popen(command, stdin=subprocess.DEVNULL,
                                     stdout=self.log, stderr=self.log, **how)
        end = time.time() + 90
        while time.time() < end and self.proc.poll() is None:
            try:
                self.state()
                return
            except (OSError, http.client.HTTPException):
                time.sleep(0.2)
        self.log.seek(0)
        text = self.log.read().decode(errors="replace").replace("\0", "")
        raise RuntimeError(text.strip()[-1500:] or "The emulator does not start")


def title(name=None):
    """The first phone needs no name as long as nobody gave it one"""
    return TITLE + (f" \N{EN DASH} {name}" if name and name != "Phone 1"
                    else "")


def ask_name(root, text, name=""):
    """None if the question was cancelled"""
    name = simpledialog.askstring(TITLE, text, initialvalue=name, parent=root)
    return name and name.strip() or None


def surroundings(tilt, turn, heading):
    """What the motion sensor and the compass measure in a position.

    The phone lies flat with its top towards heading (degrees from north),
    then its top is lifted by tilt, then it is turned to the left like a
    picture on a wall.
    """
    p, r, h = (math.radians(v) for v in (tilt, turn, heading))

    def turned(x, y, z):
        y, z = (y * math.cos(p) + z * math.sin(p),
                z * math.cos(p) - y * math.sin(p))
        return (x * math.cos(r) + y * math.sin(r),
                y * math.cos(r) - x * math.sin(r), z)
    force = turned(0, 0, 1000)
    field = turned(-24000 * math.sin(h), 24000 * math.cos(h), -42000)
    return {**{f"acceleration-{a}": round(v) for a, v in zip("xyz", force)},
            **{f"magnetic-{a}": round(v) for a, v in zip("xyz", field)}}


def position(values):
    """The other way round: tilt, turn and heading"""
    x, y, z = (values[f"acceleration-{a}"] for a in "xyz")
    side = math.hypot(x, y)
    p, r = math.atan2(side, z), math.atan2(x, y) if side > 1 else 0
    x, y, z = (values[f"magnetic-{a}"] for a in "xyz")
    x, y = x * math.cos(r) - y * math.sin(r), y * math.cos(r) + x * math.sin(r)
    y = y * math.cos(p) - z * math.sin(p)
    return [round(math.degrees(v)) for v in (p, r, math.atan2(-x, y) %
                                             (2 * math.pi))]


class Controls:
    """The window with the battery, the temperatures and the sensors"""

    BACK, FRONT, DIM = "#202225", "#f1f2f3", "#a5abb2"
    PLACES = {"On its back": (0, 0), "Upright": (90, 0),
              "On its left side": (90, 90), "On its right side": (90, -90),
              "On its face": (180, 0)}
    SAFE = {"level": (1, 100), "battery": (-20, 65), "cpu": (-20, 95)}

    def __init__(self, app):
        self.app, self.rows, self.waiting = app, {}, {}
        self.filled = False
        self.win = win = tk.Toplevel(app.root, bg=self.BACK, padx=16, pady=10)
        win.title("Battery and sensors")
        win.iconphoto(False, app.icon)
        win.resizable(False, False)
        win.columnconfigure(1, weight=1)
        self.note = self.label("", 0, columnspan=3)

        self.head("Battery")
        self.slider("level", "Level", 0, 100, "{} %",
                    lambda v: {"battery-percent": v})
        self.slider("volts", "Voltage", 3300, 4400, "{} mV",
                    lambda v: {"battery-microvolts": v * 1000}, 10)
        self.slider("battery", "Temperature", -20, 80, "{} °C",
                    lambda v: {"battery-temperature": v})
        self.cable = self.check("USB cable plugged in, charging",
                                lambda on: {"usb-cable": on})
        self.hint("Android switches off at 0 % without a cable, and when the "
                  "battery is hotter than 68 °C.")
        self.unsafe = tk.BooleanVar(win)
        self.place(self.box("Allow values that switch the phone off",
                            self.unsafe, self.limit), columnspan=3)

        self.head("Chips")
        self.slider("cpu", "Processor", -20, 100, "{} °C",
                    lambda v: {"cpu-temperature": v})
        self.slider("pmic", "Power chip", -20, 100, "{} °C",
                    lambda v: {"pmic-temperature": v})
        self.hint("The phone slows down when the processor gets hot. At 94 °C "
                  "it stops three of its four cores, from 97 °C it switches "
                  "itself off.")

        self.head("Position")
        row = self.place(tk.Frame(win, bg=self.BACK), columnspan=3)
        for i, (name, (tilt, turn)) in enumerate(self.PLACES.items()):
            self.button(row, name, lambda t=tilt, r=turn: self.put(
                t, r)).grid(row=i // 3, column=i % 3, sticky="ew", padx=2,
                            pady=2)
        self.shaker = self.button(row, "Shake it", self.shake)
        self.shaker.grid(row=1, column=2, sticky="ew", padx=2, pady=2)
        for i in range(3):
            row.columnconfigure(i, weight=1)
        self.slider("tilt", "Top lifted by", 0, 180, "{}°", self.where)
        self.slider("turn", "Turned to the left", -180, 180, "{}°",
                    self.where)
        self.slider("heading", "Top points to", 0, 359, "{}°", self.where)
        self.slider("spin", "Turning left at", -500, 500, "{} °/s",
                    lambda v: {"rotation-z": v}, 5)

        self.head("Light")
        # Every 20 steps are ten times as much
        self.slider("light", "Brightness", 0, 94, "{} lux",
                    lambda v: {"light": self.lux(v)}, shown=self.lux)
        self.near = self.check("Something covers the proximity sensor",
                               lambda on: {"proximity": NEAR if on else 0})
        self.label("Notification light", win.grid_size()[1], fg=self.DIM)
        self.led = self.place(tk.Label(win, bg=self.BACK, fg=self.FRONT,
                                       anchor="w"), win.grid_size()[1] - 1, 1)

        self.button(win, "Everything back to normal", self.normal).grid(
            row=win.grid_size()[1], column=0, columnspan=3, sticky="ew",
            pady=(12, 2))
        win.bind("<Escape>", lambda e: self.close())
        win.protocol("WM_DELETE_WINDOW", self.close)
        self.full = {name: (int(self.rows[name][0]["from"]),
                            int(self.rows[name][0]["to"]))
                     for name in self.SAFE}
        self.limit()
        self.enable(False)
        self.beside()

    # Parts of the window

    def place(self, widget, row=None, column=0, **more):
        row = self.win.grid_size()[1] if row is None else row
        widget.grid(row=row, column=column, sticky="ew", **more)
        return widget

    def label(self, text, row=None, column=0, columnspan=1, **more):
        return self.place(tk.Label(self.win, text=text, anchor="w",
                                   justify="left", font=(FONT, 9),
                                   **{"bg": self.BACK, "fg": self.FRONT,
                                      **more}),
                          row, column, columnspan=columnspan)

    def head(self, text):
        self.label(text, columnspan=3).config(font=(FONT, 11, "bold"),
                                              pady=4)

    def hint(self, text):
        self.label(text, columnspan=3, fg=self.DIM).config(wraplength=430)

    def button(self, parent, text, command):
        return tk.Button(parent, text=text, command=command, bg=EDGE,
                         fg=self.FRONT, activebackground=METAL,
                         activeforeground=self.FRONT, relief="flat",
                         font=(FONT, 9), disabledforeground="#6d737a")

    def box(self, text, on, command):
        return tk.Checkbutton(
            self.win, text=text, variable=on, anchor="w", bg=self.BACK,
            fg=self.FRONT, selectcolor=EDGE, activebackground=self.BACK,
            activeforeground=self.FRONT, font=(FONT, 9),
            disabledforeground="#6d737a", command=command)

    def check(self, text, values):
        on = tk.BooleanVar(self.win)
        self.place(self.box(text, on, lambda: self.send(values(on.get()))),
                   columnspan=3)
        return on

    def limit(self):
        """Android does not come back from switching off, so ask for it"""
        for name, (low, high) in self.SAFE.items():
            scale, moved = self.rows[name]
            if self.unsafe.get():
                low, high = self.full[name]
            value = min(max(scale.get(), low), high)
            changed = value != scale.get()
            scale.config(from_=low, to=high)
            if changed:
                self.set(name, value)

    def slider(self, name, text, low, high, unit, values, step=1,
               shown=lambda v: v):
        """values() makes the settings for the phone from the position"""
        row = self.win.grid_size()[1]
        self.label(text, row, fg=self.DIM)
        number = self.label("", row, 2, width=10)
        number.config(anchor="e")

        def moved(value):
            number.config(text=unit.format(shown(round(float(value)))))
            if self.filled:
                self.later(name, lambda: values(scale.get()),
                           40 if values == self.where else 250)
        scale = tk.Scale(self.win, from_=low, to=high, resolution=step,
                         orient="horizontal", showvalue=False, length=240,
                         bg="#9aa0a7", troughcolor="#3a3e43", relief="flat",
                         activebackground="#ff6900", highlightthickness=0,
                         borderwidth=0, sliderrelief="flat", width=12,
                         command=moved)
        self.place(scale, row, 1, padx=8, pady=4)
        self.rows[name] = scale, moved

    @staticmethod
    def lux(step):
        return round(10 ** (step / 20)) - 1

    # The phone

    def later(self, name, values, delay):
        """Send where a slider ends, not everything on the way"""
        if name in self.waiting:
            if delay < 100:         # The next message will have it
                return
            self.win.after_cancel(self.waiting[name])

        def now():
            del self.waiting[name]
            self.send(values())
        self.waiting[name] = self.win.after(delay, now)

    def send(self, values):
        self.app.events.put({"controls": values})

    def value(self, name):
        return self.rows[name][0].get()

    def set(self, name, value):
        scale, moved = self.rows[name]
        scale.set(value)
        moved(scale.get())

    def where(self, value=None):
        return surroundings(*(self.value(n) for n in ("tilt", "turn",
                                                      "heading")))

    def put(self, tilt, turn):
        self.set("tilt", tilt)
        self.set("turn", turn)

    def shake(self, left=14):
        """Pushes to one side and the other for about a second"""
        values = self.where()
        if left:
            values["acceleration-x"] += 2500 if left % 2 else -2500
            values["acceleration-y"] += 1500 if left % 2 else -1500
            self.win.after(80, self.shake, left - 1)
        self.shaker.config(state="disabled" if left else "normal")
        self.send(values)

    def normal(self):
        for name, value in (("level", 80), ("volts", 3800), ("battery", 25),
                            ("cpu", 40), ("pmic", 37), ("tilt", 0),
                            ("turn", 0), ("heading", 0), ("spin", 0),
                            ("light", 52)):
            self.set(name, value)
        self.cable.set(True)
        self.near.set(False)
        self.send({"usb-cable": True, "proximity": 0})

    def enable(self, on):
        def go(parent):
            for w in parent.winfo_children():
                if isinstance(w, (tk.Scale, tk.Button, tk.Checkbutton)):
                    w.config(state="normal" if on else "disabled")
                go(w)
        go(self.win)
        self.note.config(text="" if on else "The phone is off.")
        if not on:
            self.led.config(text="")

    def update(self, values):
        """What the phone has now; the first time, move the sliders there"""
        if bool(values) != self.filled:
            self.enable(bool(values))
        if values and not self.filled:
            tilt, turn, heading = position(values)
            self.unsafe.set(any(not low <= values[key] <= high for key, (
                low, high) in zip(("battery-percent", "battery-temperature",
                                   "cpu-temperature"), self.SAFE.values())))
            self.limit()
            for name, value in (
                    ("level", values["battery-percent"]),
                    ("volts", values["battery-microvolts"] // 1000),
                    ("battery", values["battery-temperature"]),
                    ("cpu", values["cpu-temperature"]),
                    ("pmic", values["pmic-temperature"]),
                    ("tilt", tilt), ("turn", turn), ("heading", heading),
                    ("spin", values["rotation-z"]),
                    ("light", round(20 * math.log10(values["light"] + 1)))):
                self.set(name, value)
            self.cable.set(values["usb-cable"])
            self.near.set(values["proximity"] > 250)
            # Setting a slider calls its command only when Tk is idle
            self.win.update_idletasks()
        self.filled = bool(values)
        if values:
            parts = values["led-color"].to_bytes(3, "big")
            full = max(parts)           # A dim light is hard to see here
            self.led.config(
                text="●  on" if full else "○  off", fg=self.DIM if not full
                else "#" + bytes(v * 255 // full for v in parts).hex())

    def beside(self):
        """Next to the phone, on the side with more space"""
        self.win.update_idletasks()
        root, w = self.app.root, self.win.winfo_reqwidth() + 16
        x = root.winfo_x() + root.winfo_width() + 8
        if x + w > root.winfo_screenwidth():
            x = max(root.winfo_x() - w - 8, 0)
        self.win.geometry(f"+{x}+{max(root.winfo_y(), 0)}")

    def close(self):
        for name in list(self.waiting):
            self.win.after_cancel(self.waiting.pop(name))
        self.app.controls = None
        self.win.destroy()


class Launcher:
    """The window before the phone: continue at the savepoint or start cold"""

    BACK, CARD, DIM, HOT = "#202225", "#2b2e32", "#a5abb2", "#ff6900"

    def __init__(self, backend):
        self.backend, self.calls = backend, queue.Queue()
        self.mode, self.saved = None, None      # mode is the answer
        self.done, self.next, self.busy = False, None, False
        self.root = root = tk.Tk(className="redmi2")
        if not WINDOWS:             # There Tk frames everything in white
            root.option_add("*highlightThickness", 0)
        if MAC:
            mac.window(root, self.close)
        root.title(TITLE)
        root.configure(bg=self.BACK, padx=24, pady=20)
        root.resizable(False, False)
        self.icon = ImageTk.PhotoImage(draw_icon(64))
        root.iconphoto(True, self.icon)
        head = tk.Frame(root, bg=self.BACK)
        head.pack(fill="x")
        tk.Label(head, image=self.icon, bg=self.BACK).pack(side="left")
        tk.Label(head, text=TITLE, bg=self.BACK, fg="white",
                 font=(FONT, 17, "bold")).pack(anchor="w", padx=12)
        self.note = tk.Label(head, bg=self.BACK, fg=self.DIM, anchor="w",
                             font=(FONT, 10), text="Looking at the "
                             "phone. The first time takes a few seconds…")
        self.note.pack(anchor="w", padx=12)
        self.info, self.phones = {}, []
        self.picker = tk.Menubutton(
            root, state="disabled", bg=self.CARD, fg="white", relief="flat",
            activebackground="#4a4e53", activeforeground="white",
            disabledforeground="#6d737a", font=(FONT, 11), anchor="w",
            text="Phone", padx=12, pady=7)
        self.picker.pack(fill="x", pady=(16, 0))
        self.menu = self.picker["menu"] = tk.Menu(self.picker, tearoff=False)
        mark(root, backend.port)
        self.choice = tk.StringVar(root)
        self.cards = {}
        self.card("resume", "Continue from the savepoint")
        self.card("cold", "Cold boot")
        self.card("recovery", "Recovery")
        self.card("fastboot", "Fastboot")
        self.button = tk.Button(
            root, text="Start the phone", command=self.go, state="disabled",
            bg=self.HOT, fg="white", activebackground="#ff8533",
            activeforeground="white", disabledforeground="#d0b9a8",
            relief="flat", font=(FONT, 12, "bold"), pady=7)
        self.button.pack(fill="x", pady=(16, 0))
        root.bind("<Return>", lambda e: self.go())
        root.bind("<Escape>", lambda e: self.close())
        for key in "Up", "Down":
            root.bind(f"<{key}>", lambda e, d=1 if key == "Down" else -1:
                      self.step(d))
        root.protocol("WM_DELETE_WINDOW", self.close)
        self.describe()
        root.update_idletasks()
        root.geometry(f"+{(root.winfo_screenwidth() - root.winfo_reqwidth()) // 2}"
                      f"+{(root.winfo_screenheight() - root.winfo_reqheight()) // 3}")
        threading.Thread(target=self.look, daemon=True).start()
        self.poll()

    def card(self, mode, title):
        frame = tk.Frame(self.root, bg=self.CARD, padx=12, pady=9,
                         highlightthickness=2)
        frame.pack(fill="x", pady=(14 if not self.cards else 8, 0))
        button = tk.Radiobutton(
            frame, text=title, value=mode, variable=self.choice, bg=self.CARD,
            fg="white", selectcolor=self.CARD, activebackground=self.CARD,
            activeforeground="white", disabledforeground="#6d737a",
            font=(FONT, 12, "bold"), anchor="w",
            command=lambda: self.choose(mode))
        button.pack(fill="x")
        text = tk.Label(frame, bg=self.CARD, fg=self.DIM, anchor="w",
                        justify="left", font=(FONT, 10), width=58,
                        wraplength=400)
        text.pack(fill="x", padx=(24, 0))
        for w in frame, text:
            w.bind("<Button-1>", lambda e: self.choose(mode))
        self.cards[mode] = frame, button, text

    def choose(self, mode):
        """Only what is possible; nothing is before the phone was looked at"""
        if self.cards[mode][1]["state"] == "normal":
            self.choice.set(mode)
        for name, (frame, _, _) in self.cards.items():
            on = name == self.choice.get()
            frame.config(highlightbackground=self.HOT if on else self.CARD)

    def step(self, by):
        ready = [n for n, c in self.cards.items() if c[1]["state"] == "normal"]
        if ready:
            now = ready.index(self.choice.get())
            self.choose(ready[(now + by) % len(ready)])

    def describe(self, known=False):
        saved = self.saved
        when = saved and time.strftime("%d %B %Y at %H:%M",
                                       time.localtime(saved["time"]))
        text = ("Closing the phone's window makes one." if known else
                "") if not saved else (
            f"From {when}. Android was switching itself off then, so a cold "
            "boot is better." if saved["leaving"] else
            f"From {when}. Ready in about 10 seconds.")
        if known and not saved:
            self.cards["resume"][1].config(text="No savepoint yet")
        self.cards["resume"][1].config(state="normal" if saved else
                                       "disabled")
        self.cards["resume"][2].config(text=text)
        self.cards["cold"][1].config(state="normal" if known else "disabled")
        self.cards["cold"][2].config(
            text="Start Android from the beginning, which takes " + (
                "10 to 15 minutes the first time." if self.info.get("fresh")
                else "2 to 4 minutes.") + (
                    " This deletes the savepoint; what apps had not written "
                    "yet is lost." if saved else ""))
        for mode, text in (
                ("recovery", "What is in the phone's recovery partition, such as "
                 "a program that installs systems and makes backups."),
                ("fastboot", "The bootloader waits for the fastboot program "
                 "on this computer.")):
            self.cards[mode][1].config(state="normal" if known else
                                       "disabled")
            self.cards[mode][2].config(text=text + (
                " Deletes the savepoint." if saved else ""))
        self.button.config(state="normal" if known else "disabled")
        self.choose("resume" if saved and not saved["leaving"] else "cold")

    def look(self):
        try:
            self.backend.connect()
            info = self.backend.state()
            on, phones = info["running"], self.backend.phones()
            saved = None if on else json.loads(self.backend.call("/saved")[1])
        except (OSError, http.client.HTTPException, RuntimeError,
                ValueError) as e:
            error = e
            self.calls.put(lambda: self.fail(error))
            return

        def ready():
            if on:                      # The browser interface started it
                self.finish("")
                return
            self.saved, self.info, self.phones = saved, info, phones
            self.fill_menu()
            self.note.config(text="How do you want to start?")
            self.describe(True)
        self.calls.put(ready)

    # Several phones

    def fill_menu(self):
        name, m = self.info["name"], self.menu
        self.root.title(title(name))
        self.picker.config(state="normal", text=f"{name}  ▾")
        m.delete(0, "end")
        self.current = tk.IntVar(self.root, self.info["number"])
        for phone in self.phones:
            m.add_radiobutton(label=phone["name"], value=phone["number"],
                              variable=self.current,
                              command=lambda p=phone: self.switch(p))
        m.add_separator()
        m.add_command(label="New phone…", command=self.create)
        m.add_command(label="Copy this phone…",
                      command=lambda: self.create(True))
        m.add_separator()
        m.add_command(label="Rename…", command=self.rename)
        m.add_command(label="Reinstall…", command=self.reinstall)
        m.add_command(label="Delete…", command=self.delete, state="normal" if
                      self.info["number"] > 1 else "disabled")

    def switch(self, phone):
        if phone["number"] != self.info["number"]:
            self.backend.open(phone)
            self.close()

    def work(self, text, path, body, then=None):
        """Meanwhile nothing else can be chosen; then(answer) follows"""
        self.busy = True
        self.button.config(state="disabled")
        self.picker.config(state="disabled")
        self.note.config(text=text)

        def tell():
            while self.busy:
                try:
                    job = self.backend.state()["job"]
                except (OSError, http.client.HTTPException, RuntimeError):
                    job = None
                if job and job["percent"] and self.busy:
                    self.calls.put(lambda p=job["percent"]: self.busy and
                                   self.note.config(text=f"{text} {p:.0f} %"))
                time.sleep(0.5)

        def run():
            answer = error = None
            try:
                answer = self.backend.post(path, body, 3600)
            except (OSError, http.client.HTTPException, RuntimeError) as e:
                error = e

            def done():
                self.busy = False
                if error:
                    messagebox.showerror(TITLE, str(error), parent=self.root)
                elif then:
                    then(answer)
                    return
                self.look_again()
            self.calls.put(done)
        for f in tell, run:
            threading.Thread(target=f, daemon=True).start()

    def look_again(self):
        threading.Thread(target=self.look, daemon=True).start()

    def create(self, copy=False):
        name = ask_name(self.root, "Name of the copy:" if copy else
                        "Name of the new phone:",
                        f"{self.info['name']} (copy)"[-40:] if copy else
                        f"Phone {self.phones[-1]['number'] + 1}")
        if not name:
            return

        def then(number):
            found = [p for p in self.backend.phones()
                     if p["number"] == number]
            self.switch(found[0])
        self.work("Copying the phone…" if copy else "Making the phone…",
                  "/create", {"name": name, "copy": copy}, then)

    def rename(self):
        name = ask_name(self.root, "New name:", self.info["name"])
        if name:
            self.work("Renaming…", "/rename", name)

    def reinstall(self):
        if messagebox.askokcancel(
                "Reinstall", f"This makes “{self.info['name']}” a phone as it "
                "left the factory: apps, pictures, settings and the savepoint "
                "are gone, and so is a recovery or system you "
                "installed.\n\nThe storage of now stays next to it in a file "
                "that ends in “-before-reinstall.qcow2”, until the next "
                "time. “Restore a backup” takes it back.", icon="warning",
                default="cancel", parent=self.root):
            self.work("Reinstalling…", "/reinstall", None)

    def delete(self):
        if messagebox.askokcancel(
                "Delete", f"Delete “{self.info['name']}” with everything on "
                "it? This cannot be undone.", icon="warning",
                default="cancel", parent=self.root):
            self.work("Deleting…", "/delete", None,
                      lambda _: self.switch(self.phones[0]))

    def fail(self, error):
        messagebox.showerror(TITLE, str(error), parent=self.root)
        self.finish(None)

    def go(self):
        if self.button["state"] == "normal":
            self.finish(self.choice.get())

    def close(self):
        if self.busy:
            if messagebox.askyesno(TITLE, "Stop this? Nothing is changed "
                                   "then.", parent=self.root) and self.busy:
                threading.Thread(target=lambda: self.backend.post("/cancel"),
                                 daemon=True).start()
            return
        self.root.withdraw()
        try:
            self.backend.post("/exit", timeout=2)
        except (OSError, http.client.HTTPException, RuntimeError):
            # It was still starting; without its wsl.exe it ends as well
            if self.backend.proc:
                self.backend.proc.terminate()
        self.finish(None)

    def finish(self, mode):
        self.mode, self.done = mode, True
        self.root.after_cancel(self.next)
        self.root.destroy()

    def poll(self):
        try:
            self.calls.get_nowait()()
        except queue.Empty:
            pass
        if not self.done:
            if not WINDOWS:
                linux.come_forward(self.root)
            self.next = self.root.after(50, self.poll)


class App:
    PLACES = {"": "Android", "recovery": "Recovery", "fastboot": "Fastboot"}
    PIXELS = 720, 1280
    CLOSING = "Making a savepoint…"

    def __init__(self, backend, mode=""):
        self.backend, self.mode = backend, mode
        self.events, self.calls = queue.Queue(), queue.Queue()
        self.image, self.photo, self.held = None, None, None
        self.info, self.closing, self.gone = None, False, False
        self.busy = ("Loading the savepoint…" if mode == "resume" else
                     "Starting…")
        self.pressed, self.controls = {}, None
        self.over = None            # What the mouse is on
        self.connection, self.tools = None, Tools()
        self.dark = False           # The whole picture is black
        self.phones, self.name = [], None

        self.root = root = tk.Tk(className="redmi2")
        if not WINDOWS:             # There Tk frames everything in white
            root.option_add("*highlightThickness", 0)
        if MAC:
            mac.window(root, self.close)
        root.title(TITLE)
        self.icon = ImageTk.PhotoImage(draw_icon(64))
        root.iconphoto(True, self.icon)
        root.configure(bg=CLEAR)
        self.glass = mac.Glass(root) if MAC else None
        if WINDOWS:
            root.attributes("-transparentcolor", CLEAR)
        self.frame = None           # Cuts the window's outline on Linux
        root.resizable(False, False)
        self.canvas = tk.Canvas(root, bg=CLEAR, highlightthickness=0)
        self.canvas.pack()
        self.size = tk.StringVar(value="Medium")
        self.on_top = tk.BooleanVar(value=False)
        self.menu = tk.Menu(root, tearoff=False, postcommand=self.fill_menu)
        self.canvas.bind("<ButtonPress-1>", self.press)
        self.canvas.bind("<B1-Motion>", self.move)
        self.canvas.bind("<ButtonRelease-1>", self.release)
        self.canvas.bind("<Motion>", self.hover)
        self.canvas.bind("<Button-3>", self.popup)
        if MAC:
            self.canvas.bind("<Control-ButtonPress-1>", self.popup)
        for name, key in (("Escape", "ac_back"), ("Home", "ac_home")):
            root.bind(f"<KeyPress-{name}>",
                      lambda e, k=key: self.on_nav_key(k, True))
            root.bind(f"<KeyRelease-{name}>",
                      lambda e, k=key: self.on_nav_key(k, False))
        root.protocol("WM_DELETE_WINDOW", self.close)
        self.resize()
        self.frameless()
        mark(root, backend.port)
        for work in self.send, self.frames, self.watch, self.look:
            threading.Thread(target=work, daemon=True).start()
        self.poll()

    # Window

    def frameless(self):
        """Take the title bar away, but stay in the taskbar"""
        if MAC:                     # Glass did it
            return
        if not WINDOWS:
            self.root.withdraw()
            self.root.update_idletasks()
            try:
                self.frame = linux.Frame(self.root)
                self.frame.cut(self.outline())
            except OSError as e:        # Then with a title bar
                print(e, file=sys.stderr)
            self.root.deiconify()
            return
        self.root.update_idletasks()
        user = ctypes.windll.user32
        self.hwnd = user.GetParent(self.root.winfo_id())
        style = user.GetWindowLongW(self.hwnd, -16)
        user.SetWindowLongW(self.hwnd, -16, style & ~0x00c40000)
        user.SetWindowPos(self.hwnd, 0, 0, 0, 0, 0, 0x37)

    def resize(self):
        area = self.root.winfo_screenheight()
        self.height = round(area * 0.95 * SIZES[self.size.get()])
        u = self.unit = self.height / 1000
        self.tool_x = round((WIDTH + 24) * u)
        self.tool = max(round(44 * u), 26)
        w = self.tool_x + self.tool + 2
        self.canvas.config(width=w, height=self.height)
        x = (self.root.winfo_screenwidth() - w) // 2
        self.root.geometry(f"{w}x{self.height}+{x}+"
                           f"{round(area * (0.05 if MAC else 0.01))}")
        self.box = [round(v * u) for v in SCREEN]
        self.draw()
        if self.frame:
            self.frame.cut(self.outline())

    def outline(self):
        """White where the window is not see-through; see draw()"""
        u, w, t = self.unit, round(WIDTH * self.unit), self.tool
        mask = Image.new("L", (self.tool_x + t + 2, self.height))
        d = ImageDraw.Draw(mask)
        d.rounded_rectangle((0, 0, w - 1, self.height - 1), 42 * u, 255)
        for y0, y1 in SIDE.values():
            d.rectangle((w - 2, y0 * u, w + 6 * u, y1 * u), 255)
        for i in range(len(TOOLS)):
            d.rectangle((self.tool_x, i * (t + 6), self.tool_x + t,
                         i * (t + 6) + t), 255)
        return mask

    def draw(self):
        """The phone's body, smooth inside; Windows cuts its outline"""
        c, u, big = self.canvas, self.unit, 4
        w, h = round(WIDTH * u), self.height
        im = Image.new("RGB", (w * big, h * big), EDGE)
        d = ImageDraw.Draw(im)
        k = u * big

        def box(x0, y0, x1, y1):
            return [x0 * k, y0 * k, x1 * k, y1 * k]
        d.rounded_rectangle(box(5, 5, WIDTH - 5, 995), 38 * k, BODY)
        self.face(d, k, box)
        if self.glass:
            mask = Image.new("L", im.size)
            ImageDraw.Draw(mask).rounded_rectangle(
                (0, 0, im.width - 1, im.height - 1), 42 * k, 255)
            im.putalpha(mask)
            self.root.update_idletasks()
            self.glass.place(im.resize((w * mac.SCALE, h * mac.SCALE),
                                       Image.LANCZOS), w, h, self.box)
        im = im.resize((w, h), Image.LANCZOS)
        mask = Image.new("L", (w, h))
        ImageDraw.Draw(mask).rounded_rectangle((0, 0, w - 1, h - 1), 42 * u,
                                               255)
        out = Image.new("RGB", (w, h), None if MAC else CLEAR)
        out.paste(im, mask=mask.point(lambda v: 255 if v > 127 else 0))
        self.body = ImageTk.PhotoImage(out)

        c.delete("all")
        for name, (y0, y1) in SIDE.items():
            c.create_rectangle(w - 2, y0 * u, w + 6 * u, y1 * u, fill=METAL,
                               width=0, tags=name)
        c.create_image(0, 0, image=self.body, anchor="nw")
        x0, y0, x1, y1 = self.box
        c.create_rectangle(x0, y0, x1, y1, fill="black", width=0)
        self.picture = c.create_image(x0, y0, anchor="nw")
        self.note = c.create_text(
            (x0 + x1) // 2, y1 - 34 * u, fill="white", justify="center",
            width=(x1 - x0) * 0.86, font=(FONT, -max(round(19 * u), 12)))
        self.note_back = c.create_rectangle(0, 0, 0, 0, fill="#26292d",
                                            outline="#565b61")
        c.tag_raise(self.note)
        t, x = self.tool, self.tool_x
        for i, name in enumerate(TOOLS):
            y = i * (t + 6)
            c.create_rectangle(x, y, x + t, y + t, fill=EDGE, width=0,
                               tags=(name, name + "-back"))
            m, a, b = t * 0.32, x, y
            line = dict(fill="white", width=2, tags=name)
            if name == "close":
                c.create_line(a + m, b + m, a + t - m, b + t - m, **line)
                c.create_line(a + m, b + t - m, a + t - m, b + m, **line)
            elif name == "minimize":
                c.create_line(a + m, b + t / 2, a + t - m, b + t / 2, **line)
            elif name == "controls":        # Three sliders
                for j, at in (-1, 0.62), (0, 0.38), (1, 0.55):
                    q = b + t / 2 + j * t * 0.18
                    c.create_line(a + t * 0.24, q, a + t * 0.76, q, **line)
                    c.create_oval(a + t * at - 3, q - 3, a + t * at + 3,
                                  q + 3, fill="white", width=0, tags=name)
            else:
                for j in (-1, 0, 1):
                    q = a + t / 2 + j * t * 0.2
                    c.create_oval(q - 2, b + t / 2 - 2, q + 2, b + t / 2 + 2,
                                  fill="white", width=0, tags=name)
        self.buttons()
        self.show()
        self.say()

    def face(self, d, k, box):
        """What is on the front beside the display"""
        d.rounded_rectangle(box(214, 45, 288, 53), 4 * k, "#050506", METAL, 4)
        d.ellipse(box(330, 40, 347, 57), "#08090b", "#303338", 4)
        d.ellipse(box(335, 45, 342, 52), "#27405e")
        line = dict(fill=RED, width=round(3 * k), joint="curve")
        for i, y in enumerate((912, 926, 940)):
            d.line(box(87, y, 115, y), **line)
        d.rounded_rectangle(box(237, 912, 265, 940), 5 * k, None, RED,
                            round(3 * k))
        d.line([v * k for v in (407, 911, 391, 926, 407, 941)], **line)

    def buttons(self, over=None):
        """What draw() puts beside the body, for macOS; over has the mouse"""
        if not self.glass:
            return
        big, t = 4, self.tool
        im = Image.new("RGBA", ((self.tool_x + t + 2) * big,
                                self.height * big))
        d = ImageDraw.Draw(im)
        k, w = self.unit * big, round(WIDTH * self.unit) * big
        for name, (y0, y1) in SIDE.items():
            d.rounded_rectangle(
                (w - 4 * k, y0 * k, w + 6 * k, y1 * k), 3 * k,
                "#9aa0a7" if self.pressed.get(name) else METAL)
        t *= big
        for i, name in enumerate(TOOLS):
            a, b = self.tool_x * big, i * (self.tool + 6) * big
            d.rounded_rectangle(
                (a, b, a + t, b + t), t * 0.2, EDGE if name != over else
                "#c42b1c" if name == "close" else "#5a5f66")
            m, q = t * 0.32, round(t * 0.05)
            line = dict(fill="white", width=q)
            if name == "close":
                d.line((a + m, b + m, a + t - m, b + t - m), **line)
                d.line((a + m, b + t - m, a + t - m, b + m), **line)
            elif name == "minimize":
                d.line((a + m, b + t / 2, a + t - m, b + t / 2), **line)
            elif name == "controls":
                for j, at in (-1, 0.62), (0, 0.38), (1, 0.55):
                    y, x = b + t / 2 + j * t * 0.18, a + t * at
                    d.line((a + t * 0.24, y, a + t * 0.76, y), **line)
                    d.ellipse((x - 2 * q, y - 2 * q, x + 2 * q, y + 2 * q),
                              "white")
            else:
                for j in (-1, 0, 1):
                    x, y = a + t / 2 + j * t * 0.2, b + t / 2
                    d.ellipse((x - 1.4 * q, y - 1.4 * q, x + 1.4 * q,
                               y + 1.4 * q), "white")
        self.glass.press(im.resize([v * mac.SCALE // big for v in im.size],
                                   Image.LANCZOS))

    def show(self):
        """Put the last picture of the display on the canvas"""
        x0, y0, x1, y1 = self.box
        if self.glass:
            on = self.info and self.info["running"]
            self.glass.show(self.image if on else None)
            return
        if self.image and self.info and self.info["running"]:
            self.photo = ImageTk.PhotoImage(
                self.image.resize((x1 - x0, y1 - y0), Image.BILINEAR,
                                  reducing_gap=2.0))
        else:
            self.photo = None
        self.canvas.itemconfig(self.picture, image=self.photo or "")

    def say(self):
        info, text = self.info, ""
        if self.busy:
            text = self.busy
            if info and info.get("job"):
                text += f" {info['job']['percent']:.0f} %"
        elif not info:
            text = "Connecting…"
        elif not info["running"]:
            text = "The phone is off. Press its power button to start it."
        elif info["leaving"]:
            text = ("Android is switching itself off: it was too hot or the "
                    "battery was empty. This takes some minutes, and it "
                    "ignores touches until then.")
        elif (not info["resumed"] and not info.get("mode") and
              info["seconds"] < (FIRST_SECS if info.get("fresh") else
                                 BOOT_SECS)):
            secs = FIRST_SECS if info.get("fresh") else BOOT_SECS
            text = (f"Starting: {int(info['seconds'] // 60)} of about "
                    f"{secs // 60} minutes")
        elif self.dark:
            text = ("The display is off and ignores touches. Press the power "
                    "button on the right side.")
        if self.glass:
            self.glass.say(text, max(round(19 * self.unit), 12))
            return
        c = self.canvas
        c.itemconfig(self.note, text=text)
        b = c.bbox(self.note) if text else None
        p = 8 * self.unit
        c.coords(self.note_back, *((b[0] - p, b[1] - p, b[2] + p, b[3] + p)
                                   if b else (-9, -9, -9, -9)))

    # Mouse

    def target(self, e):
        """What is under the mouse: a key, a tool, "screen" or "body\""""
        u, x, y = self.unit, e.x / self.unit, e.y / self.unit
        if e.x >= self.tool_x:
            i = e.y // (self.tool + 6)
            return TOOLS[i] if i < len(TOOLS) else None
        if x > WIDTH - 12:
            for name, (y0, y1) in SIDE.items():
                if y0 <= y <= y1:
                    return name
        if SCREEN[0] <= x < SCREEN[2] and SCREEN[1] <= y < SCREEN[3]:
            return "screen"
        if TOUCH and y >= 888 and y < 970 and x < WIDTH:
            return list(TOUCH)[min(max(int((x - 27) // 149), 0), 2)]
        return "body" if x < WIDTH else None

    def spot(self, e):
        (x0, y0, x1, y1), (w, h) = self.box, self.PIXELS
        return {"x": min(max((e.x - x0) * w // (x1 - x0), 0), w - 1),
                "y": min(max((e.y - y0) * h // (y1 - y0), 0), h - 1)}

    def press(self, e):
        self.held = what = self.target(e)
        if what == "screen":
            self.events.put({**self.spot(e), "down": True})
        elif what in SIDE or what in TOUCH:
            if what == "power" and self.info and not self.info["running"]:
                self.held = None
                self.start("")
            else:
                self.key(what, True)
        elif what == "body":
            self.grip = e.x, e.y

    def move(self, e):
        if self.held == "screen":
            self.events.put(self.spot(e))
        elif self.held == "body":
            self.root.geometry(f"+{e.x_root - self.grip[0]}"
                               f"+{e.y_root - self.grip[1]}")

    def release(self, e):
        what, self.held = self.held, None
        if what == "screen":
            self.events.put({**self.spot(e), "down": False})
        elif what in SIDE or what in TOUCH:
            self.key(what, False)
        elif what in TOOLS and self.target(e) == what:
            if what == "close":
                self.close()
            elif what == "minimize":
                if WINDOWS:
                    ctypes.windll.user32.ShowWindow(self.hwnd, 6)
                elif MAC:
                    self.glass.minimize()
                else:
                    self.root.iconify()
            elif what == "controls":
                self.show_controls()
            else:
                self.popup(e)

    def on_nav_key(self, name, down):
        self.key(name, down)

    def key(self, name, down):
        if self.pressed.get(name, False) != down:       # Windows repeats keys
            self.pressed[name] = down
            self.events.put({"key": name, "down": down})
        if name in SIDE:
            self.canvas.itemconfig(name, fill="#9aa0a7" if down else METAL)
            self.buttons()

    def hover(self, e):
        what = self.target(e)
        if what != self.over:
            self.over = what
            self.buttons(what)
        for name in TOOLS:
            self.canvas.itemconfig(
                name + "-back", fill=EDGE if name != what else
                "#c42b1c" if name == "close" else "#5a5f66")
        self.canvas.config(cursor="" if what in ("body", None) else "pointinghand" if MAC else "hand2")

    # Menu

    def popup(self, e):
        self.menu.tk_popup(e.x_root, e.y_root)

    def fill_menu(self):
        m = self.menu
        m.delete(0, "end")
        if not self.busy and self.info:
            if self.info["running"]:
                m.add_command(label="Battery and sensors…",
                              command=self.show_controls)
                m.add_command(label="Connection to this computer…",
                              command=self.show_connection)
                m.add_command(label="Save a screenshot…",
                              command=self.screenshot)
                m.add_separator()
                for mode, name in self.PLACES.items():
                    m.add_command(label=f"Restart into {name}",
                                  command=lambda k=mode: self.restart(k))
                m.add_command(label="Cut the power…", command=self.cut)
            else:
                m.add_command(label="Start", command=lambda: self.start(""))
                m.add_command(label="Start in Fastboot",
                              command=lambda: self.start("fastboot"))
                m.add_command(label="Start in Recovery",
                              command=lambda: self.start("recovery"))
            m.add_separator()
            m.add_command(label="Back up the storage…", command=self.backup)
            m.add_command(label="Restore a backup…", command=self.restore)
            m.add_separator()
            others = self.others = tk.Menu(m, tearoff=False)
            for phone in self.phones:
                if not phone["this"]:
                    others.add_command(
                        label=phone["name"],
                        command=lambda p=phone: self.backend.open(p))
            if len(self.phones) > 1:
                others.add_separator()
            others.add_command(label="New phone…", command=self.new_phone)
            m.add_cascade(label="Open another phone", menu=others)
            m.add_separator()
        for name in SIZES:
            m.add_radiobutton(label=f"{name} window", value=name,
                              variable=self.size, command=self.resize)
        m.add_checkbutton(label="Always on top", variable=self.on_top,
                          command=lambda: self.root.attributes(
                              "-topmost", self.on_top.get()))
        m.add_separator()
        m.add_command(label="Save and close", command=self.close)

    def new_phone(self):
        name = ask_name(self.root, "Name of the new phone:",
                        f"Phone {self.phones[-1]['number'] + 1}")
        if not name:
            return

        def job():
            number = self.backend.post("/create", {"name": name})
            self.phones = self.backend.phones()
            self.backend.open(next(p for p in self.phones
                                   if p["number"] == number))
        self.work("Making the phone…", job)

    def show_controls(self):
        if self.controls:
            self.controls.win.deiconify()
            self.controls.win.lift()
        else:
            self.controls = Controls(self)

    def show_connection(self):
        if self.connection:
            self.connection.win.deiconify()
            self.connection.win.lift()
        elif self.info:
            self.connection = Connection(self, FONT)

    KINDS = [("Backup, compressed", "*.qcow2"), ("Raw eMMC image", "*.img")]

    def backup(self):
        path = filedialog.asksaveasfilename(
            parent=self.root, title="Back up the phone's storage",
            defaultextension=".qcow2", filetypes=self.KINDS,
            initialfile=time.strftime("redmi2-%Y%m%d-%H%M"))
        if not path:
            return

        def job():
            self.backend.post("/backup", os.path.abspath(path), 7200)

        def done():
            size = os.path.getsize(path) / 1e9
            messagebox.showinfo(TITLE, "The backup is complete: every "
                                f"partition of the phone, {size:.1f} GB.\n\n"
                                f"{path}", parent=self.root)
        self.work("Backing up…", job, after=done)

    def restore(self):
        path = filedialog.askopenfilename(
            parent=self.root, title="Restore the phone's storage",
            filetypes=[("Backups", "*.qcow2 *.img *.bin"),
                       ("All files", "*")])
        if not path or not messagebox.askokcancel(
                "Restore a backup", "This replaces everything on the phone, "
                "also its savepoint, by the backup, and then starts it.\n\n"
                "The phone's storage of now stays next to it in a file that "
                "ends in “-before-restore.qcow2”, until the next "
                f"restore.\n\n{path}", icon="warning", parent=self.root):
            return
        self.work("Restoring…", lambda: self.backend.post(
            "/restore", os.path.abspath(path), 7200),
            after=lambda: self.start("cold"))

    def restart(self, mode):
        """Politely if adb or fastboot can, else with the phone's keys"""
        if not self.info or not self.info["running"] or self.busy:
            return
        if not self.tools.ready() and self.info["usb"] != "fastboot" and (
                not messagebox.askokcancel(
                    "Restart", "Adb is not connected, so this is like holding "
                    "the phone's power button: what it has not written yet is "
                    "lost.", icon="warning", parent=self.root)):
            return

        def job():
            soft = self.info["usb"] == "adb" and self.tools.reboot(mode)
            self.backend.post("/restart", {"mode": mode, "soft": soft}, 30)
        self.work(f"Restarting into {self.PLACES[mode]}…", job)

    def screenshot(self):
        image = self.image
        path = image and filedialog.asksaveasfilename(
            parent=self.root, defaultextension=".png",
            filetypes=[("PNG", "*.png")],
            initialfile=time.strftime("redmi2-%Y%m%d-%H%M%S.png"))
        if path:
            image.save(path)

    def start(self, mode):
        self.image, self.dark = None, False
        self.work("Starting…", lambda: self.backend.post("/start", mode, 120))

    def cut(self):
        if messagebox.askokcancel(
                "Cut the power", "This is like pulling out the battery: what "
                "Android has not written yet is lost.", icon="warning",
                parent=self.root):
            self.work("Switching off…", lambda: self.backend.post("/stop"))

    def close(self):
        if self.closing:
            return
        if self.info and self.info.get("job"):
            if messagebox.askyesno(
                    TITLE, "The phone's storage is being copied. Stop that? "
                    "The phone stays as it is.", parent=self.root):
                threading.Thread(target=lambda: self.backend.post("/cancel"),
                                 daemon=True).start()
            return
        self.closing = True

        def save():
            self.backend.post("/save", timeout=180)
            self.backend.post("/exit")

        def failed(error):
            if messagebox.askyesno(
                    "Close without saving?", f"The phone could not be saved:"
                    f"\n{error}\n\nCut its power and close?", icon="warning",
                    default="no", parent=self.root):
                try:
                    self.backend.post("/exit")
                except (OSError, http.client.HTTPException, RuntimeError):
                    pass
                self.leave()
            else:
                self.closing = False
        if not self.info:           # Nothing runs, or nothing answers
            try:
                self.backend.post("/exit", timeout=2)
            except (OSError, http.client.HTTPException, RuntimeError):
                pass
            self.leave()
            return
        self.work(self.CLOSING, save, self.leave, failed)

    def leave(self):
        self.gone = True
        self.tools.leave()
        self.root.destroy()

    # Threads; only poll() touches the window

    def work(self, text, job, then=None, failed=None, after=None):
        """then() ends the program, after() comes when all is well again"""
        self.busy = text
        self.say()

        def run():
            error = None
            try:
                job()
                info = None if then else self.backend.state()
            except (OSError, http.client.HTTPException, RuntimeError) as e:
                error = e

            def done():
                self.busy = None
                if error:
                    (failed or self.complain)(error)
                elif then:
                    then()
                    return
                else:
                    self.info = info
                self.show()
                self.say()
                if after and not error:
                    after()
            self.calls.put(done)
        threading.Thread(target=run, daemon=True).start()

    def complain(self, error):
        messagebox.showerror(TITLE, str(error), parent=self.root)

    def poll(self):
        try:
            while not self.gone:
                self.calls.get_nowait()()
        except queue.Empty:
            pass
        except Exception:           # One failure must not stop the picture
            self.root.report_callback_exception(*sys.exc_info())
        if not self.gone:
            if not WINDOWS:
                linux.come_forward(self.root)
            self.root.after(10, self.poll)

    def watch(self):
        """Start the phone, then ask regularly how it is"""
        error = None
        try:
            if self.mode:
                self.backend.post("/start", self.mode, 120)
        except (OSError, http.client.HTTPException, RuntimeError) as e:
            error = e

        def ready():
            if not self.closing:
                self.busy = None
                if error:
                    self.complain(error)
            self.events.put({"controls": {}})   # Connect before the first touch
        self.calls.put(ready)
        while True:
            try:
                info = self.backend.state()
            except (OSError, http.client.HTTPException, RuntimeError):
                info = None

            values, phones = None, []
            try:
                phones = info and self.backend.phones()
            except (OSError, http.client.HTTPException, RuntimeError):
                pass
            if self.controls and info:
                try:
                    values = json.loads(self.backend.call("/controls")[1])
                except (OSError, http.client.HTTPException, RuntimeError):
                    pass

            def update(info=info, values=values, phones=phones):
                self.phones = phones or self.phones
                if info and info["name"] != self.name:
                    self.name = info["name"]
                    self.root.title(title(self.name))
                changed = (info and info["running"]) != (
                    self.info and self.info["running"])
                self.info = info
                if changed:
                    self.show()
                self.say()
                if self.controls and values is not None:
                    self.controls.update(values)
                if self.connection:
                    self.connection.update(info)
            self.calls.put(update)
            time.sleep(1)

    def look(self):
        """Adb may take long to answer, so this waits for nobody"""
        while not self.gone:
            self.tools.look(self.info)
            time.sleep(3 if self.tools.ready() else 1)

    def frames(self):
        shown = threading.Event()
        seen, link = 0, http.client.HTTPConnection(
            "127.0.0.1", self.backend.port, timeout=15)
        while True:
            try:
                link.request("GET", f"/frame?{seen}")
                r = link.getresponse()
                data = r.read()
                if r.status != 200:
                    continue
                size = int(r.getheader("X-Width")), int(r.getheader("X-Height"))
                image = Image.frombytes("RGB", size, data)
                seen = int(r.getheader("X-Version"))
            except (OSError, http.client.HTTPException, RuntimeError,
                    ValueError):
                link.close()        # The next request connects again
                seen = 0
                time.sleep(0.5)
                continue

            def update(image=image):
                self.image = image
                self.show()
                dark = not image.getbbox()
                if dark != self.dark:
                    self.dark = dark
                    self.say()
                shown.set()
            shown.clear()
            self.calls.put(update)
            shown.wait(1)           # The window decides how many it can show

    def send(self):
        """Pass touches and keys on in order, movements merged"""
        since, kept = {}, None
        while True:
            event = kept or self.events.get()
            kept = None
            while "x" in event and "down" not in event:
                try:
                    kept = self.events.get_nowait()
                except queue.Empty:
                    break
                if "x" not in kept or "down" in kept:
                    break
                event, kept = kept, None
            while "mouse" in event and event["mouse"][3:] == [0, 0]:
                try:
                    kept = self.events.get_nowait()
                except queue.Empty:
                    break
                if ("mouse" not in kept or
                        kept["mouse"][0] != event["mouse"][0] or
                        kept["mouse"][3:] != [0, 0]):
                    break
                event = {"mouse": [
                    event["mouse"][0],
                    event["mouse"][1] + kept["mouse"][1],
                    event["mouse"][2] + kept["mouse"][2], 0, 0]}
                kept = None
            what = event.get("key", "finger")
            if event.get("down") is False:
                time.sleep(max(since.get(what, 0) + SHORTEST -
                               time.monotonic(), 0))
            while True:
                try:
                    if "controls" in event:
                        self.backend.post("/controls", event["controls"])
                    else:
                        self.backend.post("/input", [event])
                except (OSError, http.client.HTTPException, RuntimeError):
                    # watch() notices. But a finger or key must not stay down
                    if event.get("down") is False and not self.closing:
                        time.sleep(0.5)
                        continue
                break
            if event.get("down"):
                since[what] = time.monotonic()


def mark(root, port):
    """So that only_one() finds the window, whatever its title is"""
    if WINDOWS:
        root.update_idletasks()
        user = ctypes.windll.user32
        user.SetPropW(ctypes.c_void_p(user.GetParent(root.winfo_id())),
                      f"msm8916.redmi2.{port}", ctypes.c_void_p(1))


def only_one(port):
    """False if the phone is open already; its window then comes forward"""
    if not WINDOWS:
        return linux.only_one(port)
    kernel = ctypes.WinDLL("kernel32", use_last_error=True)
    user = ctypes.windll.user32
    # Windows takes the mutex back when this program ends, however it ends
    kernel.CreateMutexW(None, False, f"msm8916.redmi2.{port}")
    if ctypes.get_last_error() != 183:      # ERROR_ALREADY_EXISTS
        return True
    user.GetPropW.restype = ctypes.c_void_p

    @ctypes.WINFUNCTYPE(ctypes.c_int, ctypes.c_void_p, ctypes.c_void_p)
    def look(window, _):
        window = ctypes.c_void_p(window)
        if not user.GetPropW(window, f"msm8916.redmi2.{port}"):
            return 1
        if user.IsIconic(window):
            user.ShowWindow(window, 9)
        user.SetForegroundWindow(window)
        return 0
    user.EnumWindows(look, None)
    return False


def prepare(name):
    """What a program needs before its first window"""
    if MAC:
        mac.prepare(TITLE)
    if WINDOWS:
        ctypes.windll.shcore.SetProcessDpiAwareness(1)
        # Its own button in the taskbar instead of Python's
        ctypes.windll.shell32.SetCurrentProcessExplicitAppUserModelID(name)


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--port", type=int, default=8916)
    ap.add_argument("--distro", default="Ubuntu")
    ap.add_argument("disk", nargs="?", default=DISK)
    args = ap.parse_args()
    if not only_one(args.port):
        return
    prepare("msm8916.redmi2")
    backend = Backend(args.port, args.distro, args.disk)
    launcher = Launcher(backend)
    launcher.root.mainloop()
    if launcher.mode is not None:
        App(backend, launcher.mode).root.mainloop()


if __name__ == "__main__":
    main()

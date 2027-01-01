"""The emulated Fairphone 4 as a program: a window shaped like the phone.

Usage: python3 fp4_app.pyw [--port 8936] [--distro Ubuntu] [folder]

<folder> is one that tests/fp4_android.py has prepared. Runs directly on macOS
and Linux. On Windows the folder is one inside WSL, where the emulator runs.
For the rest see phone_app.pyw, whose window this is.
Closing the window lets Android switch the phone off.
"""
import argparse, importlib.machinery, importlib.util, math, os, sys, time
import tkinter as tk
from tkinter import messagebox

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
loader = importlib.machinery.SourceFileLoader("phone_app",
                                              f"{HERE}/phone_app.pyw")
app = importlib.util.module_from_spec(
    importlib.util.spec_from_loader("phone_app", loader))
loader.exec_module(app)

app.TITLE = "Fairphone 4"
DISK = "~/msm8916-qemu/work-fp4"
FRAME_PATH = os.path.join(HERE, "fp4_frame.png")
# Real Fairphone 4 front frame (162 x 75.5 mm, 6.3" 1080x2340 display),
# measured in thousandths of the frame's height. SCREEN extends slightly
# underneath the opaque black bezel so no transparent gaps show at any size.
app.WIDTH, app.SCREEN = 470, (22, 37, 445, 946)
app.SIDE = {"volumeup": (189, 248), "volumedown": (272, 331),
            "power": (365, 445)}
app.TOUCH = {}
app.TOOLS = ["close", "minimize", "more", "usb"]
app.BOOT_SECS = SLOW_SECS = 720
FAST_SECS = 150         # With the Mac's own processor: see fp4_gui.py

# Tk keysym -> USB HID usage code (Usage Page 0x07)
HID_MODS = {
    "Control_L": 0x01, "Shift_L": 0x02, "Alt_L": 0x04, "Option_L": 0x04,
    "Meta_L": 0x08, "Super_L": 0x08, "Control_R": 0x10, "Shift_R": 0x20,
    "Alt_R": 0x40, "Option_R": 0x40, "Meta_R": 0x80, "Super_R": 0x80,
}
HID_KEYS = {
    **{chr(ord("a") + i): 0x04 + i for i in range(26)},
    **{chr(ord("A") + i): 0x04 + i for i in range(26)},
    "1": 0x1e, "exclam": 0x1e, "2": 0x1f, "at": 0x1f,
    "3": 0x20, "numbersign": 0x20, "4": 0x21, "dollar": 0x21,
    "5": 0x22, "percent": 0x22, "6": 0x23, "asciicircum": 0x23,
    "7": 0x24, "ampersand": 0x24, "8": 0x25, "asterisk": 0x25,
    "9": 0x26, "parenleft": 0x26, "0": 0x27, "parenright": 0x27,
    "Return": 0x28, "KP_Enter": 0x28, "Escape": 0x29, "BackSpace": 0x2a,
    "Tab": 0x2b, "ISO_Left_Tab": 0x2b, "space": 0x2c,
    "minus": 0x2d, "underscore": 0x2d, "equal": 0x2e, "plus": 0x2e,
    "bracketleft": 0x2f, "braceleft": 0x2f,
    "bracketright": 0x30, "braceright": 0x30,
    "backslash": 0x31, "bar": 0x31,
    "semicolon": 0x33, "colon": 0x33, "apostrophe": 0x34, "quotedbl": 0x34,
    "grave": 0x35, "asciitilde": 0x35, "comma": 0x36, "less": 0x36,
    "period": 0x37, "greater": 0x37, "slash": 0x38, "question": 0x38,
    "Caps_Lock": 0x39,
    **{f"F{i}": 0x39 + i for i in range(1, 13)},
    "Insert": 0x49, "Home": 0x4a, "Prior": 0x4b, "Delete": 0x4c,
    "End": 0x4d, "Next": 0x4e,
    "Right": 0x4f, "Left": 0x50, "Down": 0x51, "Up": 0x52,
}


def draw_icon(size):
    """The phone's front with a dark screen, in a square"""
    big = app.Image.new("RGBA", (256, 256))
    frame = app.Image.open(FRAME_PATH).convert("RGBA")
    w, h = round(frame.width * 230 / frame.height), 230
    x, y = (256 - w) // 2, (256 - h) // 2
    app.ImageDraw.Draw(big).rounded_rectangle(
        (x + w * 0.04, y + h * 0.03, x + w * 0.96, y + h * 0.97), w * 0.1,
        "#121518")
    big.alpha_composite(frame.resize((w, h), app.Image.LANCZOS), (x, y))
    return big.resize((size, size), app.Image.LANCZOS)


app.draw_icon = draw_icon


class Backend(app.Backend):
    program = "fp4_gui.py"
    file = "/ready"
    machine = "fairphone4"
    compiler, package = "aarch64-linux-gnu-gcc", "gcc-aarch64-linux-gnu"


class App(app.App):
    TITLE = "Fairphone 4"
    PLACES = {"": "Android", "fastboot": "Fastboot", "recovery": "Recovery"}
    WAYS = {"native": "Fast (Mac's processor)", "software": "Software only"}
    PIXELS = 1080, 2340
    CLOSING = "Android is switching itself off…"

    INPUT_MODES = {
        "touch": "Touchscreen (simulated finger)",
        "hid": "Mouse & keyboard (Android pointer)",
    }

    def __init__(self, backend, mode=""):
        self.frame_img = (app.Image.open(FRAME_PATH).convert("RGBA")
                          if os.path.exists(FRAME_PATH) else None)
        self.input_mode = None
        self.hid_active = False
        self.captured = False
        self.hint_text = ""
        self.hint_after = None
        self.mouse_pos = None
        self.mouse_fx = self.mouse_fy = 0.0
        self.mouse_t = 0.0
        self.mouse_btn = 0
        self.hid_mods = 0
        self.hid_keys = []
        self._cursor = None
        self._warping = False
        super().__init__(backend, mode)
        self.input_mode = tk.StringVar(self.root, "touch")
        # Bindings for Android mouse pointer (right/middle click, wheel) & kbd
        rbtn, mbtn = ("2", "3") if app.MAC else ("3", "2")
        self.canvas.bind(f"<ButtonPress-{rbtn}>", self.right_press)
        self.canvas.bind(f"<ButtonRelease-{rbtn}>", self.right_release)
        self.canvas.bind(f"<ButtonPress-{mbtn}>", self.middle_press)
        self.canvas.bind(f"<ButtonRelease-{mbtn}>", self.middle_release)
        self.canvas.bind(f"<B{rbtn}-Motion>", self.hid_motion)
        self.canvas.bind(f"<B{mbtn}-Motion>", self.hid_motion)
        self.canvas.bind("<MouseWheel>", self.hid_wheel)
        self.canvas.bind("<Button-4>", lambda e: self.hid_scroll(1))
        self.canvas.bind("<Button-5>", lambda e: self.hid_scroll(-1))
        self.canvas.bind("<Leave>", self.hid_leave)
        self.root.bind("<KeyPress>", self.hid_key_down)
        self.root.bind("<KeyRelease>", self.hid_key_up)
        self.root.bind("<FocusOut>", lambda e: self.uncapture())

    def face(self, d, k, box):
        d.rounded_rectangle(box(203, 12, 263, 17), 2.5 * k, "#050506",
                            app.METAL, 4)

    def outline(self):
        if not self.frame_img:
            return super().outline()
        u, t = self.unit, self.tool
        w, h = round(app.WIDTH * u), self.height
        mask = app.Image.new("L", (self.tool_x + t + 2, h), 0)
        alpha = self.frame_img.getchannel("A").resize((w, h), app.Image.LANCZOS)
        # Keep the screen interior opaque in the window shape mask too
        d = app.ImageDraw.Draw(mask)
        mask.paste(alpha.point(lambda v: 255 if v > 32 else 0), (0, 0))
        d.rectangle(self.box, fill=255)
        for i in range(len(app.TOOLS)):
            d.rectangle((self.tool_x, i * (t + 6), self.tool_x + t,
                         i * (t + 6) + t), 255)
        return mask

    def draw(self):
        if not self.frame_img:
            return super().draw()
        c, u = self.canvas, self.unit
        w, h = round(app.WIDTH * u), self.height
        if self.glass:
            self.root.update_idletasks()
            scaled = self.frame_img.resize(
                (w * app.mac.SCALE, h * app.mac.SCALE), app.Image.LANCZOS)
            self.glass.place(scaled, w, h, self.box, overlay=True)
        body_tk = self.frame_img.resize((w, h), app.Image.LANCZOS)
        self.body = app.ImageTk.PhotoImage(body_tk)

        c.delete("all")
        x0, y0, x1, y1 = self.box
        c.create_rectangle(x0, y0, x1, y1, fill="black", width=0)
        self.picture = c.create_image(x0, y0, anchor="nw")
        c.create_image(0, 0, image=self.body, anchor="nw")
        self.note = c.create_text(
            (x0 + x1) // 2, y1 - 34 * u, fill="white", justify="center",
            width=(x1 - x0) * 0.86, font=(app.FONT, -max(round(19 * u), 12)))
        self.note_back = c.create_rectangle(0, 0, 0, 0, fill="#26292d",
                                            outline="#565b61")
        c.tag_raise(self.note)
        t, x = self.tool, self.tool_x
        for i, name in enumerate(app.TOOLS):
            y = i * (t + 6)
            c.create_rectangle(x, y, x + t, y + t, fill=app.EDGE, width=0,
                               tags=(name, name + "-back"))
            m, a, b = t * 0.32, x, y
            line = dict(fill="white", width=2, tags=name)
            if name == "close":
                c.create_line(a + m, b + m, a + t - m, b + t - m, **line)
                c.create_line(a + m, b + t - m, a + t - m, b + m, **line)
            elif name == "minimize":
                c.create_line(a + m, b + t / 2, a + t - m, b + t / 2, **line)
            elif name == "usb":             # >_ terminal / ADB & Fastboot
                c.create_line(a + t * 0.24, b + t * 0.32, a + t * 0.48,
                              b + t * 0.50, a + t * 0.24, b + t * 0.68, **line)
                c.create_line(a + t * 0.52, b + t * 0.68, a + t * 0.78,
                              b + t * 0.68, **line)
            else:
                for j in (-1, 0, 1):
                    q = a + t / 2 + j * t * 0.2
                    c.create_oval(q - 2, b + t / 2 - 2, q + 2, b + t / 2 + 2,
                                  fill="white", width=0, tags=name)
        self.buttons()
        self.show()
        self.say()

    def buttons(self, over=None):
        """Tool buttons + subtle highlight on the real side keys when used"""
        if not self.glass or not self.frame_img:
            return super().buttons(over)
        big, t = 4, self.tool
        im = app.Image.new("RGBA", ((self.tool_x + t + 2) * big,
                                    self.height * big))
        d = app.ImageDraw.Draw(im)
        k, w = self.unit * big, round(app.WIDTH * self.unit) * big
        for name, (y0, y1) in app.SIDE.items():
            pressed = self.pressed.get(name)
            hovered = over == name
            if pressed or hovered:
                color = ((255, 255, 255, 210) if pressed else
                         (220, 230, 245, 110))
                d.rounded_rectangle(
                    (w - 7 * k, y0 * k, w + 4 * k, y1 * k), 3 * k, color)
        t *= big
        for i, name in enumerate(app.TOOLS):
            a, b = self.tool_x * big, i * (self.tool + 6) * big
            d.rounded_rectangle(
                (a, b, a + t, b + t), t * 0.2, app.EDGE if name != over else
                "#c42b1c" if name == "close" else "#5a5f66")
            m, q = t * 0.32, round(t * 0.05)
            line = dict(fill="white", width=q)
            if name == "close":
                d.line((a + m, b + m, a + t - m, b + t - m), **line)
                d.line((a + m, b + t - m, a + t - m, b + m), **line)
            elif name == "minimize":
                d.line((a + m, b + t / 2, a + t - m, b + t / 2), **line)
            elif name == "usb":             # >_ terminal / ADB & Fastboot
                d.line((a + t * 0.24, b + t * 0.32, a + t * 0.48, b + t * 0.50,
                        a + t * 0.24, b + t * 0.68), **line, joint="curve")
                d.line((a + t * 0.52, b + t * 0.68, a + t * 0.78,
                        b + t * 0.68), **line)
            else:
                for j in (-1, 0, 1):
                    x, y = a + t / 2 + j * t * 0.2, b + t / 2
                    d.ellipse((x - 1.4 * q, y - 1.4 * q, x + 1.4 * q,
                               y + 1.4 * q), "white")
        self.glass.press(im.resize([v * app.mac.SCALE // big for v in im.size],
                                   app.Image.LANCZOS))

    def target(self, e):
        if self.frame_img:
            x, y = e.x / self.unit, e.y / self.unit
            if e.x < self.tool_x and app.WIDTH - 18 <= x <= app.WIDTH + 10:
                for name, (y0, y1) in app.SIDE.items():
                    if y0 <= y <= y1:
                        return name
        return super().target(e)

    def is_hid(self):
        return self.hid_active

    def set_input_mode(self, mode):
        self.hid_active = mode == "hid"
        if self.input_mode is not None:
            self.input_mode.set(mode)

    # Android 15 scales HID relative mouse counts by Fairphone 4's 420 dpi
    # (~4.20 screen px per raw count at base pointer_speed=0).
    MOUSE_GAIN = 4.2

    def flash_hint(self, text, ms=2600):
        if self.hint_after:
            self.root.after_cancel(self.hint_after)
            self.hint_after = None
        self.hint_text = text
        self.say()
        if text and ms:
            self.hint_after = self.root.after(
                ms, lambda: self.flash_hint("", 0))

    def capture_mouse(self):
        if not self.is_hid() or self.captured:
            return
        self.captured = True
        self.mouse_pos = None
        self.mouse_fx = self.mouse_fy = 0.0
        self.mouse_t = time.monotonic()
        if self.glass:
            self.glass.capture(
                True,
                on_delta=self.hid_raw_delta,
                on_release=lambda: self.calls.put(self.uncapture))
            self.flash_hint(
                "Mouse captured — press Control+Option to release")
        else:
            x0, y0, x1, y1 = self.box
            self._set_cursor("none")
            self.root.grab_set()
            self._warp_center()
            self.flash_hint("Mouse captured — press Ctrl+Alt to release")

    def _warp_center(self):
        x0, y0, x1, y1 = self.box
        cx, cy = (x0 + x1) // 2, (y0 + y1) // 2
        self._warping = True
        self.mouse_pos = cx, cy
        self.canvas.event_generate("<Motion>", warp=True, x=cx, y=cy)

    def uncapture(self):
        was = self.captured
        self.captured = False
        self.mouse_pos = None
        self.mouse_fx = self.mouse_fy = 0.0
        if self.glass:
            self.glass.capture(False)
        elif was:
            try:
                self.root.grab_release()
            except tk.TclError:
                pass
        self._set_cursor("")
        self.hid_release_all()
        if was and self.is_hid():
            self.flash_hint("Mouse released — click screen to capture again",
                            2000)

    def choose_input(self, mode):
        if mode == "touch":
            self.uncapture()
            self.set_input_mode("touch")
            self.flash_hint("", 0)
            self.events.put({"hid_mode": False})
            return
        if not self.info or not self.info["running"] or self.info.get("mode"):
            self.set_input_mode("touch")
            messagebox.showinfo(
                app.TITLE, "Mouse & keyboard works once Android is running.",
                parent=self.root)
            return

        def enable():
            self.backend.post("/input", [{"hid_mode": True}], 15)

        def failed(error):
            self.set_input_mode("touch")
            self.complain(error)

        def done():
            self.set_input_mode("hid")
            self.capture_mouse()

        self.work("Enabling mouse & keyboard…", enable, failed=failed,
                  after=done)

    def _set_cursor(self, name):
        if name != self._cursor:
            self._cursor = name
            self.canvas.config(cursor=name)

    def hid_raw_delta(self, raw_x, raw_y):
        if not self.is_hid() or not self.captured:
            return
        now = time.monotonic()
        dt = max(now - self.mouse_t, 0.004)
        self.mouse_t = now
        x0, y0, x1, y1 = self.box
        rx = raw_x * self.PIXELS[0] / (max(x1 - x0, 1) * self.MOUSE_GAIN)
        ry = raw_y * self.PIXELS[1] / (max(y1 - y0, 1) * self.MOUSE_GAIN)
        if dt < 0.2:
            speed = math.hypot(rx, ry) / dt
            if speed > 220:
                damp = 1.0 + min((speed - 220) / 900.0, 1.8)
                rx /= damp
                ry /= damp
        self.mouse_fx += rx
        self.mouse_fy += ry
        dx, dy = int(round(self.mouse_fx)), int(round(self.mouse_fy))
        self.mouse_fx -= dx
        self.mouse_fy -= dy
        if dx or dy:
            self.events.put({"mouse": [self.mouse_btn, dx, dy, 0, 0]})

    def hid_motion(self, e):
        if not self.is_hid() or not self.captured or self.glass:
            return
        if self._warping:
            self._warping = False
            self.mouse_pos = e.x, e.y
            return
        if self.mouse_pos is None:
            self.mouse_pos = e.x, e.y
            return
        lx, ly = self.mouse_pos
        self.hid_raw_delta(e.x - lx, e.y - ly)
        self._warp_center()

    def hid_leave(self, e):
        if not self.captured:
            self.mouse_pos = None
            self.mouse_fx = self.mouse_fy = 0.0
            self._set_cursor("")

    def hid_wheel(self, e):
        if not self.is_hid() or (not self.captured and
                                 self.target(e) != "screen"):
            return
        step = e.delta if app.MAC else (1 if e.delta > 0 else -1)
        if step:
            self.hid_scroll(max(min(step, 5), -5))

    def hid_scroll(self, wh):
        if self.is_hid():
            self.events.put({"mouse": [self.mouse_btn, 0, 0, wh, 0]})

    def press(self, e):
        if self.is_hid():
            if not self.captured:
                if self.target(e) == "screen":
                    self.capture_mouse()
                    return
                super().press(e)
                return
            self.held = "hid-left"
            self.mouse_btn |= 1
            self.events.put({"mouse": [self.mouse_btn, 0, 0, 0, 0]})
            return
        super().press(e)

    def move(self, e):
        if self.held == "hid-left":
            self.hid_motion(e)
            return
        super().move(e)

    def release(self, e):
        if self.held == "hid-left":
            self.held = None
            self.mouse_btn &= ~1
            self.events.put({"mouse": [self.mouse_btn, 0, 0, 0, 0]})
            return
        if self.held == "usb" and self.target(e) == "usb":
            self.held = None
            self.show_connection()
            return
        super().release(e)

    def hover(self, e):
        if self.captured:
            self.hid_motion(e)
            return
        what = self.target(e)
        if what != self.over:
            self.over = what
            self.buttons(what)
            for name in app.TOOLS:
                self.canvas.itemconfig(
                    name + "-back", fill=app.EDGE if name != what else
                    "#c42b1c" if name == "close" else "#5a5f66")
        self._set_cursor("" if what in ("body", None) else
                         "pointinghand" if app.MAC else "hand2")

    def right_press(self, e):
        if self.is_hid() and self.captured:
            self.mouse_btn |= 2
            self.events.put({"mouse": [self.mouse_btn, 0, 0, 0, 0]})
            return
        self.popup(e)

    def right_release(self, e):
        if self.mouse_btn & 2:
            self.mouse_btn &= ~2
            self.events.put({"mouse": [self.mouse_btn, 0, 0, 0, 0]})

    def middle_press(self, e):
        if self.is_hid() and self.captured:
            self.mouse_btn |= 4
            self.events.put({"mouse": [self.mouse_btn, 0, 0, 0, 0]})
        elif not self.captured:
            self.popup(e)

    def middle_release(self, e):
        if self.mouse_btn & 4:
            self.mouse_btn &= ~4
            self.events.put({"mouse": [self.mouse_btn, 0, 0, 0, 0]})

    def on_nav_key(self, name, down):
        if self.is_hid():
            return
        super().on_nav_key(name, down)

    def hid_send_kbd(self):
        keys = (self.hid_keys + [0] * 6)[:6]
        self.events.put({"kbd": [self.hid_mods, *keys]})

    def hid_key_down(self, e):
        if not self.is_hid():
            return
        sym = e.keysym
        if sym in HID_MODS:
            bit = HID_MODS[sym]
            if not (self.hid_mods & bit):
                self.hid_mods |= bit
                # Ctrl+Alt / Control+Option releases pointer capture
                if ((self.hid_mods & 0x11) and (self.hid_mods & 0x44) and
                        self.captured):
                    self.uncapture()
                    return
                self.hid_send_kbd()
            return
        code = HID_KEYS.get(sym)
        if code and code not in self.hid_keys and len(self.hid_keys) < 6:
            self.hid_keys.append(code)
            self.hid_send_kbd()

    def hid_key_up(self, e):
        if not self.is_hid():
            return
        sym = e.keysym
        if sym in HID_MODS:
            bit = HID_MODS[sym]
            if self.hid_mods & bit:
                self.hid_mods &= ~bit
                self.hid_send_kbd()
            return
        code = HID_KEYS.get(sym)
        if code and code in self.hid_keys:
            self.hid_keys.remove(code)
            self.hid_send_kbd()

    def hid_release_all(self):
        if self.hid_mods or self.hid_keys:
            self.hid_mods, self.hid_keys = 0, []
            self.hid_send_kbd()
        if self.mouse_btn:
            self.mouse_btn = 0
            self.events.put({"mouse": [0, 0, 0, 0, 0]})

    def restart(self, mode):
        """Android switches itself off first; then starts in the chosen mode"""
        if not self.info or not self.info["running"] or self.busy:
            return
        if self.is_hid():
            self.uncapture()
            self.set_input_mode("touch")
        label = (f"Restarting into {self.PLACES[mode]}…"
                 if mode in self.PLACES else "Restarting…")
        self.work(label, lambda: self.backend.post(
            "/restart", {"mode": mode, "soft": False}, 300))

    def start(self, mode):
        if self.is_hid():
            self.uncapture()
            self.set_input_mode("touch")
        super().start(mode)

    def cut(self):
        if self.is_hid():
            self.uncapture()
            self.set_input_mode("touch")
        super().cut()

    def leave(self):
        self.uncapture()
        super().leave()

    def say(self):
        app.BOOT_SECS = (FAST_SECS if self.info and self.info["native"] else
                         SLOW_SECS)
        super().say()
        if (self.hint_text and not self.busy and not self.dark and
                self.info and self.info["running"] and
                self.info.get("resumed")):
            if self.glass:
                self.glass.say(self.hint_text, max(round(19 * self.unit), 12))
            else:
                self.canvas.itemconfig(self.note, text=self.hint_text)
                b = self.canvas.bbox(self.note)
                if b:
                    self.canvas.coords(self.note_back, b[0] - 10, b[1] - 7,
                                       b[2] + 10, b[3] + 7)
                    self.canvas.itemconfig(self.note_back, state="normal")

    def choose(self, way):
        """How the phone's processor is emulated; the phone starts with it"""
        if self.info["native"] == (way == "native"):
            return
        if not self.info["running"]:
            self.start(way)
        elif messagebox.askokcancel(
                app.TITLE, "The phone has to restart for this.",
                parent=self.root):
            self.restart(way)

    def show_controls(self):
        pass

    def screenshot(self):
        image = self.image
        path = image and app.filedialog.asksaveasfilename(
            parent=self.root, defaultextension=".png",
            filetypes=[("PNG", "*.png")],
            initialfile=app.time.strftime("fairphone4-%Y%m%d-%H%M%S.png"))
        if path:
            image.save(path)

    def fill_menu(self):
        m = self.menu
        m.delete(0, "end")
        if not self.busy and self.info:
            if self.info["running"]:
                m.add_command(label="ADB & Fastboot connection…",
                              command=self.show_connection)
                inputs = tk.Menu(m, tearoff=False)
                for imode, ilabel in self.INPUT_MODES.items():
                    inputs.add_radiobutton(
                        label=ilabel, value=imode, variable=self.input_mode,
                        command=lambda k=imode: self.choose_input(k))
                m.add_cascade(label="Input", menu=inputs)
                m.add_command(label="Save a screenshot…",
                              command=self.screenshot)
                m.add_separator()
                for mode, name in self.PLACES.items():
                    m.add_command(label=f"Restart into {name}",
                                  command=lambda k=mode: self.restart(k))
                m.add_command(label="Cut the power…", command=self.cut)
            else:
                m.add_command(label="ADB & Fastboot connection…",
                              command=self.show_connection)
                m.add_separator()
                m.add_command(label="Start", command=lambda: self.start(""))
                m.add_command(label="Start in Fastboot",
                              command=lambda: self.start("fastboot"))
                m.add_command(label="Start in Recovery",
                              command=lambda: self.start("recovery"))
            m.add_separator()
        if not self.busy and self.info and self.info["can_native"]:
            ways = tk.Menu(m, tearoff=False)
            now = tk.StringVar(
                m, "native" if self.info["native"] else "software")
            ways.now = now          # Tk does not keep it
            for way, label in self.WAYS.items():
                ways.add_radiobutton(label=label, value=way, variable=now,
                                     command=lambda w=way: self.choose(w))
            m.add_cascade(label="Speed", menu=ways)
        sizes = tk.Menu(m, tearoff=False)
        for size in app.SIZES:
            sizes.add_radiobutton(label=size, value=size, variable=self.size,
                                  command=self.resize)
        m.add_cascade(label="Size", menu=sizes)
        m.add_checkbutton(label="Always on top", variable=self.on_top,
                          command=lambda: self.root.attributes(
                              "-topmost", self.on_top.get()))
        m.add_separator()
        m.add_command(label="Close", command=self.close)


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--port", type=int, default=8936)
    ap.add_argument("--distro", default="Ubuntu")
    ap.add_argument("folder", nargs="?", default=DISK)
    args = ap.parse_args()
    if not app.only_one(args.port):
        return
    app.prepare("sm7225.fairphone4")
    backend = Backend(args.port, args.distro, args.folder)
    try:
        backend.connect()
    except RuntimeError as error:
        root = tk.Tk()
        root.withdraw()
        messagebox.showerror(app.TITLE, str(error))
        return
    App(backend, "cold").root.mainloop()


if __name__ == "__main__":
    main()

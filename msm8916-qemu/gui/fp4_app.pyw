"""The emulated Fairphone 4 as a program: a window shaped like the phone.

Usage: python3 fp4_app.pyw [--port 8936] [folder]

<folder> is one that tests/fp4_android.py has prepared. Runs directly on macOS
and Linux; for the rest see phone_app.pyw, whose window this is.
Closing the window lets Android switch the phone off.
"""
import argparse, importlib.machinery, importlib.util, os, sys, tkinter as tk
from tkinter import messagebox

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
loader = importlib.machinery.SourceFileLoader("phone_app",
                                              f"{HERE}/phone_app.pyw")
app = importlib.util.module_from_spec(
    importlib.util.spec_from_loader("phone_app", loader))
loader.exec_module(app)

app.TITLE = "Fairphone 4"
FOLDER = "~/msm8916-qemu/work-fp4"
# In thousandths of the phone's height: 162 x 75.5 mm, display 6.3 inches
app.WIDTH, app.SCREEN = 466, (26, 32, 440, 929)
app.SIDE = {"volumeup": (205, 265), "volumedown": (270, 330),
            "power": (375, 445)}
app.TOUCH = {}
app.TOOLS = ["close", "minimize", "more"]
app.BOOT_SECS = 720


class Backend(app.Backend):
    program = "fp4_gui.py"


class App(app.App):
    PLACES = {"": "Android"}
    PIXELS = 1080, 2340
    CLOSING = "Android is switching itself off…"

    def face(self, d, k, box):
        d.rounded_rectangle(box(203, 12, 263, 17), 2.5 * k, "#050506",
                            app.METAL, 4)

    def restart(self, mode):
        """Android switches itself off first"""
        if self.info and self.info["running"] and not self.busy:
            self.work("Restarting…", lambda: self.backend.post(
                "/restart", {"mode": mode}, 300))

    def show_controls(self):
        pass

    def show_connection(self):
        pass

    def fill_menu(self):
        m = self.menu
        m.delete(0, "end")
        if not self.busy and self.info:
            if self.info["running"]:
                m.add_command(label="Save a screenshot…",
                              command=self.screenshot)
                m.add_separator()
                m.add_command(label="Restart",
                              command=lambda: self.restart(""))
                m.add_command(label="Cut the power…", command=self.cut)
            else:
                m.add_command(label="Start", command=lambda: self.start(""))
            m.add_separator()
        sizes = tk.Menu(m, tearoff=False)
        for size in app.SIZES:
            sizes.add_radiobutton(label=size, value=size, variable=self.size,
                                  command=self.resize)
        m.add_cascade(label="Size", menu=sizes)
        m.add_separator()
        m.add_command(label="Close", command=self.close)


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--port", type=int, default=8936)
    ap.add_argument("folder", nargs="?", default=FOLDER)
    args = ap.parse_args()
    if not app.only_one(args.port):
        return
    if app.MAC:
        app.mac.prepare(app.TITLE)
    backend = Backend(args.port, "", args.folder)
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

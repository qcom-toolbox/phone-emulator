"""What the app does differently on Linux than on Windows (X11 or XWayland)."""
import ctypes, ctypes.util, fcntl, os, signal, tempfile

XA_CARDINAL, REPLACE, SHAPE_BOUNDING, SHAPE_SET = 6, 0, 0, 0


class Rectangle(ctypes.Structure):
    _fields_ = [("x", ctypes.c_short), ("y", ctypes.c_short),
                ("width", ctypes.c_ushort), ("height", ctypes.c_ushort)]


def rectangles(mask):
    """The white parts of a picture; equal rows below each other are one"""
    w, h = mask.size
    data, found, last, start = mask.convert("L").tobytes(), [], None, 0

    def runs(row):
        x, out = 0, []
        while (x := row.find(b"\xff", x)) >= 0:
            end = row.find(b"\0", x)
            end = w if end < 0 else end
            out.append((x, end))
            x = end
        return out
    for y in range(h + 1):
        row = data[y * w:(y + 1) * w] if y < h else None
        if row != last:
            if last:
                found += [(a, start, b - a, y - start) for a, b in runs(last)]
            last, start = row, y
    return found


class Frame:
    """Takes the title bar of a Tk window away and cuts its outline"""

    def __init__(self, root):
        self.x = None
        x = ctypes.CDLL(ctypes.util.find_library("X11") or "libX11.so.6")
        self.ext = ctypes.CDLL(ctypes.util.find_library("Xext") or
                               "libXext.so.6")
        window = ctypes.c_ulong
        x.XOpenDisplay.restype = ctypes.c_void_p
        x.XInternAtom.restype = window
        x.XInternAtom.argtypes = [ctypes.c_void_p, ctypes.c_char_p,
                                  ctypes.c_int]
        x.XQueryTree.argtypes = [ctypes.c_void_p, window] + [
            ctypes.c_void_p] * 4
        x.XFree.argtypes = x.XFlush.argtypes = [ctypes.c_void_p]
        x.XChangeProperty.argtypes = [
            ctypes.c_void_p, window, window, window, ctypes.c_int,
            ctypes.c_int, ctypes.c_void_p, ctypes.c_int]
        self.ext.XShapeCombineRectangles.argtypes = [
            ctypes.c_void_p, window, ctypes.c_int, ctypes.c_int, ctypes.c_int,
            ctypes.c_void_p, ctypes.c_int, ctypes.c_int, ctypes.c_int]
        self.display = x.XOpenDisplay(None)
        if not self.display:
            raise OSError("no X display")
        # Tk puts each window in another one, which the desktop sees
        top, parent = window(), window()
        kids, n = ctypes.c_void_p(), ctypes.c_uint()
        x.XQueryTree(self.display, root.winfo_id(), ctypes.byref(top),
                     ctypes.byref(parent), ctypes.byref(kids),
                     ctypes.byref(n))
        if kids:
            x.XFree(kids)
        if parent.value in (0, top.value):
            raise OSError("unknown window structure")
        self.window = parent.value
        hints = (ctypes.c_long * 5)(2, 0, 0, 0, 0)      # No decorations
        name = x.XInternAtom(self.display, b"_MOTIF_WM_HINTS", 0)
        x.XChangeProperty(self.display, self.window, name, name, 32, REPLACE,
                          hints, 5)
        x.XFlush(self.display)
        self.x = x

    def cut(self, mask):
        found = rectangles(mask)
        self.ext.XShapeCombineRectangles(
            self.display, self.window, SHAPE_BOUNDING, 0, 0,
            (Rectangle * len(found))(*found), len(found), SHAPE_SET, 0)
        self.x.XFlush(self.display)


lock = None         # Open as long as the program runs
called = False      # Somebody started the program a second time


def only_one(port):
    """False if the phone is open already; its window then comes forward"""
    global lock
    folder = os.environ.get("XDG_RUNTIME_DIR") or tempfile.gettempdir()
    lock = open(os.path.join(folder, f"redmi2-{os.getuid()}-{port}.lock"),
                "a+")
    lock.seek(0)
    try:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except OSError:
        try:
            os.kill(int(lock.read()), signal.SIGUSR1)
        except (ValueError, OSError):
            pass
        return False

    def call(*args):
        global called
        called = True
    signal.signal(signal.SIGUSR1, call)
    lock.truncate(0)
    lock.write(str(os.getpid()))
    lock.flush()
    return True


def come_forward(root):
    """For the loop of a window: what only_one() of the other one asked"""
    global called
    if called:
        called = False
        root.deiconify()
        root.lift()
        root.focus_force()

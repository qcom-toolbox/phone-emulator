"""Several phones next to each other, for phone_gui.py.

The first phone is any disk image, such as phone.qcow2. The others are in the
folder phones/ beside it, as phone-2.qcow2 and so on. What is known about a
phone (its name, for example) is in a .json file next to its disk image. Each
phone has ports of its own, ten apart from the next.
"""
import glob, json, os, re, subprocess

STEP = 10
MOST = 50


def note(disk):
    return os.path.splitext(disk)[0] + ".json"


def load(disk):
    try:
        with open(note(disk)) as f:
            values = json.load(f)
        return values if isinstance(values, dict) else {}
    except (OSError, ValueError):
        return {}


def store(disk, **values):
    """Change some of the values and keep the others; None takes one away"""
    values = {k: v for k, v in {**load(disk), **values}.items()
              if v is not None}
    with open(note(disk) + ".new", "w") as f:
        json.dump(values, f)
    os.replace(note(disk) + ".new", note(disk))


class Phones:
    """All phones, seen from the one that this program runs"""

    def __init__(self, disk, port, qemu_img):
        self.disk, self.qemu_img, self.number = disk, qemu_img, 1
        folder, name = os.path.split(disk)
        found = re.fullmatch(r"phone-(\d+)\.qcow2", name)
        first = folder[:-1] + ".qcow2"
        self.first = disk
        if found and folder.endswith("s") and os.path.exists(first):
            self.first, self.number = first, int(found[1])
        self.folder = os.path.splitext(self.first)[0] + "s"
        self.port = port - STEP * (self.number - 1)     # Of the first phone

    def path(self, number):
        return self.first if number == 1 else os.path.join(
            self.folder, f"phone-{number}.qcow2")

    def name(self, number=None):
        number = number or self.number
        return load(self.path(number)).get("name") or f"Phone {number}"

    def all(self):
        numbers = [1] + sorted(
            int(m[1]) for m in (re.fullmatch(r"phone-(\d+)\.qcow2", name)
                                for name in (os.listdir(self.folder)
                                             if os.path.isdir(self.folder)
                                             else ())) if m)
        return [{"number": n, "name": self.name(n), "disk": self.path(n),
                 "port": self.port + STEP * (n - 1),
                 "this": n == self.number} for n in numbers]

    def factory(self):
        """The image of a phone as it left the factory"""
        known = [os.path.join(os.path.dirname(self.first), "factory.img"),
                 load(self.first).get("factory")]
        for path in known:
            if path and os.path.exists(path):
                return path
        for phone in self.all():        # What they are layers on
            chain = json.loads(subprocess.check_output(
                [self.qemu_img, "info", "-U", "--output=json",
                 "--backing-chain", phone["disk"]]))
            if len(chain) > 1 and chain[-1]["format"] == "raw":
                # A restored backup is no layer any more, so remember it
                path = os.path.abspath(chain[-1]["filename"])
                store(self.first, factory=path)
                return path
        raise RuntimeError("The factory image is missing. Make it from the "
                           "firmware of your phone with tests/mkemmc.py and "
                           f"save it as\n{known[0]}")

    def layer(self, disk):
        """A phone as it left the factory"""
        subprocess.run([self.qemu_img, "create", "-q", "-f", "qcow2", "-F",
                        "raw", "-b", self.factory(), disk], check=True)

    def reserve(self, name):
        """The number of a new phone; its disk image does not exist yet"""
        os.makedirs(self.folder, exist_ok=True)
        for number in range(2, MOST):
            disk = self.path(number)
            if os.path.exists(disk):
                continue
            try:
                # Another window may want a new phone at the same time
                with open(note(disk), "x") as f:
                    json.dump({"name": self.checked(name)} if name else {}, f)
            except FileExistsError:
                continue
            return number
        raise RuntimeError("There are too many phones.")

    @staticmethod
    def checked(name):
        name = " ".join(str(name).split())
        if not 0 < len(name) <= 40:
            raise ValueError("A name has 1 to 40 characters.")
        return name

    def rename(self, name):
        store(self.disk, name=self.checked(name))

    def remove(self, number):
        """For ever, with everything that belongs to it"""
        if number == 1:
            raise ValueError("The first phone can only be reinstalled.")
        stem = os.path.splitext(self.path(number))[0]
        for path in (stem + ".qcow2", stem + ".json",
                     *glob.glob(glob.escape(stem) + "-before-*.qcow2")):
            if os.path.exists(path):
                os.unlink(path)

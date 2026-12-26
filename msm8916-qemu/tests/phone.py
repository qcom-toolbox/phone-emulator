"""Drive an emulated Redmi 2: buttons, screen, console and USB."""
import json, os, socket, subprocess, time

QEMU = os.environ.get("QEMU", os.path.expanduser(
    "~/msm8916-qemu/qemu/build/qemu-system-aarch64"))


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def overlay(base, path):
    """A writable layer, so tests never change the factory image"""
    subprocess.check_call(
        [QEMU.replace("qemu-system-aarch64", "qemu-img"), "create", "-q",
         "-f", "qcow2", "-F", "raw", "-b", os.path.abspath(base), path])
    return path


def read_disk(path, lba, size):
    """Read back an overlay; only valid once QEMU has exited"""
    out = path + ".part"
    subprocess.check_call(
        [QEMU.replace("qemu-system-aarch64", "qemu-img"), "dd", "-f",
         "qcow2", "-O", "raw", f"if={path}", f"of={out}", "bs=512",
         f"skip={lba}", f"count={lba + (size + 511) // 512}"],
        stdout=subprocess.DEVNULL)
    with open(out, "rb") as f:
        data = f.read(size)
    os.unlink(out)
    return data


def pbl_args(pbl):
    """Start in the boot ROM substitute; the original chain is 32-bit"""
    return ["-cpu", "cortex-a53,aarch64=off", "-device",
            f"loader,file={pbl},cpu-num=0"]


class Phone:
    def __init__(self, tmp, emmc, args, snapshot=True, unimp=False,
                 fmt="raw"):
        self.log, self.qmp_path = f"{tmp}/uart", f"{tmp}/qmp"
        self.tmp, self.port = tmp, free_port()
        cmd = [QEMU, "-M", "wt88047", "-display", "none", "-monitor", "none",
               "-serial", f"file:{self.log}",
               "-qmp", f"unix:{self.qmp_path},server=on,wait=off",
               "-chardev", f"socket,id=usb,host=127.0.0.1,port={self.port},"
                           "server=on,wait=off,nodelay=on",
               "-global", "msm-ci-udc.chardev=usb",
               "-drive", f"if=sd,format={fmt},file={emmc},"
                         f"snapshot={'on' if snapshot else 'off'}"]
        if unimp:
            cmd += ["-d", "unimp,guest_errors", "-D", f"{tmp}/unimp"]
        self.args = cmd + args
        self.start()

    def start(self, *more):
        self.proc = subprocess.Popen([*self.args, *more])
        end = time.time() + 10
        while True:
            try:
                self.sock = socket.socket(socket.AF_UNIX)
                self.sock.connect(self.qmp_path)
                break
            except OSError:
                if time.time() > end or self.proc.poll() is not None:
                    raise
                time.sleep(0.05)
        self.io = self.sock.makefile("rw")
        self.io.readline()
        self.cmd("qmp_capabilities")

    def cmd(self, name, **args):
        self.io.write(json.dumps({"execute": name, "arguments": args}))
        self.io.flush()
        while True:
            reply = json.loads(self.io.readline())
            if "return" in reply:
                return reply["return"]
            if "error" in reply:
                raise RuntimeError(f"{name}: {reply['error']}")

    def monitor(self, line):
        return self.cmd("human-monitor-command", **{"command-line": line})

    def key(self, name, down):
        self.cmd("input-send-event", events=[{"type": "key", "data": {
            "down": down, "key": {"type": "qcode", "data": name}}}])

    def touch(self, x, y, down=None):
        """Move the finger to a pixel; down puts it on or takes it off"""
        ev = [{"type": "abs", "data": {"axis": a, "value": v * 0x7fff // n}}
              for a, v, n in (("x", x, 719), ("y", y, 1279))]
        if down is not None:
            ev.append({"type": "btn", "data": {"button": "left",
                                               "down": down}})
        self.cmd("input-send-event", events=ev)

    def tap(self, x, y):
        self.touch(x, y, True)
        time.sleep(0.5)
        self.touch(x, y, False)

    def swipe(self, x0, y0, x1, y1, steps=30):
        """Slowly: TWRP draws few frames a second here"""
        self.touch(x0, y0, True)
        time.sleep(0.5)
        for i in range(1, steps + 1):
            self.touch(x0 + (x1 - x0) * i // steps,
                       y0 + (y1 - y0) * i // steps)
            time.sleep(0.1)
        time.sleep(0.5)
        self.touch(x1, y1, False)

    def reset(self, *held):
        """Reset with buttons held down, like a person would"""
        for k in held:
            self.key(k, True)
        self.cmd("system_reset")

    def console(self):
        try:
            with open(self.log, "rb") as f:
                return f.read().decode(errors="replace").replace("\r", "")
        except FileNotFoundError:
            return ""

    def wait(self, text, secs=20, start=0):
        """Wait for text on the console; returns the offset after it"""
        end = time.time() + secs
        while time.time() < end:
            pos = self.console().find(text, start)
            if pos >= 0:
                return pos + len(text)
            if self.proc.poll() is not None:
                break
            time.sleep(0.05)
        raise TimeoutError(f"{text!r} never appeared:\n"
                           f"{self.console()[start:][-3000:]}")

    def screen(self, path=None):
        """Returns (width, height, RGB bytes); optionally saves a PNG"""
        ppm = f"{self.tmp}/screen.ppm"
        self.cmd("screendump", filename=ppm)
        if path:
            self.cmd("screendump", filename=path, format="png")
        with open(ppm, "rb") as f:
            assert f.readline() == b"P6\n"
            w, h = map(int, f.readline().split())
            f.readline()
            return w, h, f.read()

    def save(self, name):
        """Keep memory and devices in the qcow2 disk; the phone stands still"""
        self.cmd("stop")
        error = self.monitor(f"savevm {name}").strip()
        if error:
            self.cmd("cont")
            raise RuntimeError(error)

    def quit(self):
        """Stop cleanly, so that everything reaches the disk image"""
        self.cmd("quit")
        self.proc.wait(20)

    def close(self):
        self.proc.kill()
        self.proc.wait()

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.close()

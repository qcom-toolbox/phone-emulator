#!/usr/bin/env python3
"""The emulated Redmi 2 in its frame, in a web browser on this computer.

Usage: phone_gui.py [--port 8916] [--wait] [--base <image.qcow2>] <disk.qcow2>

<disk.qcow2> holds the phone's storage and keeps its state. If it does not
exist, it is created as a layer on --base, which is not changed. With --wait
the phone stays off until somebody starts it.
"""
import argparse, json, mmap, os, re, shutil, signal, struct, subprocess, sys
import tempfile
import threading, time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.append(f"{HERE}/../tests")
from phone import QEMU, Phone, pbl_args
import phones, usb_link

LOOK_SECS = 0.004       # How often to look whether there is a new picture
WAIT_SECS = 5
SAVED = "resume"        # Name of the saved state inside the disk image
SAVED_LEAVING = "resume-leaving"    # The same, while Android switches off
# While Android starts it waits for minutes for hardware that is missing. Time
# in which the whole phone sleeps is skipped for so long on its clock.
SKIP_IDLE_SECS = 200
LEAVING_SECS = 480      # Without a modem Android needs minutes for that
QEMU_IMG = QEMU.replace("qemu-system-aarch64", "qemu-img")
# What can be changed around the phone, see wt88047_init() in the emulator
CONTROLS = {"usb-cable", "battery-percent", "battery-microvolts",
            "battery-temperature", "cpu-temperature", "pmic-temperature",
            "light", "proximity",
            *(f"{kind}-{axis}" for axis in "xyz"
              for kind in ("acceleration", "rotation", "magnetic"))}
# Held while the phone starts, these lead somewhere else than to Android
HELD = {"fastboot": ("volumedown",),
        "recovery": ("volumeup", "volumedown", "power")}
KEYS = {"power", "volumeup", "volumedown", "menu", "ac_home", "ac_back"}


class Machine:
    """The phone, and the last picture of its screen"""

    def __init__(self, tmp, disk, pbl, port):
        self.tmp, self.disk, self.pbl = tmp, disk, pbl
        self.mode = ""          # What was started: a key of HELD, or Android
        self.job, self.copying = None, None     # Backup or restore
        self.phones = phones.Phones(disk, port, QEMU_IMG)
        self.name = self.phones.name()
        self.fresh = bool(phones.load(disk).get("fresh"))
        self.link = None        # The computer at the USB cable
        self.lock = threading.RLock()       # One QMP command at a time
        self.cond = threading.Condition()
        self.phone, self.since, self.resumed = None, 0, False
        self.leaving = 0        # Until when Android may be switching off
        self.version, self.pixels = 0, None
        self.wanted = 0
        # The emulator writes its pictures here; see msm_mdss.h
        self.shared = tempfile.NamedTemporaryFile(
            dir="/dev/shm" if os.path.isdir("/dev/shm") else None,  # macOS
            prefix="redmi2-")
        self.shared.truncate(8 << 20)
        self.frames = mmap.mmap(self.shared.fileno(), 0)
        threading.Thread(target=self.watch, daemon=True).start()

    def start(self, held=(), mode=""):
        """mode "resume" is only for the saved state, "cold" never for it"""
        with self.lock:
            if self.job:
                raise RuntimeError("The phone's storage is being copied.")
            if self.running():
                return
            if self.phones.number > 1:
                self.room()
            self.mode = mode if mode in HELD else ""
            if os.path.exists(f"{self.tmp}/uart"):
                os.unlink(f"{self.tmp}/uart")
            saved = self.saved()
            name = saved and saved["name"]
            self.leaving = 0
            self.resumed = (bool(name) and not held and mode != "cold" and
                            self.resume(name))
            if not self.resumed:
                if mode == "resume":    # It may work another time: keep it
                    raise RuntimeError(
                        "The savepoint could not be loaded. Another version "
                        "of the emulator may have made it, or the memory is "
                        "full. Press the phone's power button to try once "
                        "more and otherwise start without it.")
                if name:
                    subprocess.check_call([QEMU_IMG, "snapshot", "-d", name,
                                           self.disk])
                self.phone = self.launch()
                if not held:
                    self.skip_idle(SKIP_IDLE_SECS)
            self.since = time.time()
            if self.resumed and self.link and self.link.on:
                # It may have been saved with the cable in a charger
                self.link.expect()
            if held:
                self.hold(held)

    def hold(self, held):
        """Reset the phone with its keys pressed"""
        threading.Thread(target=self.release, daemon=True, args=(
            self.phone, held, len(self.phone.console()))).start()
        self.phone.reset(*held)

    def restart(self, mode, soft=False):
        """Somewhere of HELD or into Android; soft if it is on its way there"""
        held = HELD.get(mode, ())
        with self.lock:
            if not self.running():
                raise RuntimeError("The phone is off.")
            # The recovery has no command in this old Fastboot
            if not soft and mode != "recovery" and self.link:
                soft = self.link.command("reboot-bootloader" if held else
                                         "reboot")
            self.since, self.resumed, self.leaving = time.time(), False, 0
            self.mode = mode
            if held and not soft:
                self.hold(held)
            elif not soft:
                self.phone.reset()
            self.skip_idle(0)
            if not held:
                self.skip_idle(SKIP_IDLE_SECS)

    def usb_port(self):
        return self.phone.port if self.running() else None

    def replug(self):
        """Android asks what the cable leads to when it is plugged in"""
        with self.lock:
            if not self.running():
                return
            try:
                self.phone.cmd("qom-set", path="/machine",
                               property="wall-charger",
                               value=not self.link.on)
            except RuntimeError:        # An older emulator cannot change it
                return
            if self.phone.cmd("qom-get", path="/machine",
                              property="usb-cable"):
                for plugged in False, True:
                    self.phone.cmd("qom-set", path="/machine",
                                   property="usb-cable", value=plugged)
                    time.sleep(0 if plugged else 1.5)

    def serve_usb(self, adb_port, fastboot_port):
        self.link = usb_link.Link(self.usb_port, self.replug, adb_port,
                                  fastboot_port)
        self.link.on = bool(phones.load(self.disk).get("computer", True))

    def computer(self, on):
        """Whether the USB cable leads to this computer or to a charger"""
        self.link.on = bool(on)
        phones.store(self.disk, computer=self.link.on)
        self.replug()

    def skip_idle(self, seconds):
        try:
            self.phone.cmd("qom-set", path="/machine",
                           property="skip-idle-seconds", value=seconds)
            self.skipping = seconds > 0
        except RuntimeError:    # An older emulator: it only starts slower
            self.skipping = False

    def launch(self, *args):
        self.skipping = False
        self.frames[:16] = bytes(16)
        return Phone(self.tmp, self.disk,
                     [*pbl_args(self.pbl), "-global",
                      f"msm-mdss.frames={self.shared.name}",
                      # Without a computer nobody would let Android charge
                      "-global", "msm-ci-udc.wall-charger=" + (
                          "off" if self.link and self.link.on else "on"),
                      *args],
                     snapshot=False, fmt="qcow2")

    def saved(self):
        """The saved state's name and time, or None; not while it runs"""
        info = json.loads(subprocess.check_output(
            [QEMU_IMG, "info", "--output=json", self.disk]))
        return next(({"name": s["name"], "time": s["date-sec"],
                      "leaving": s["name"] == SAVED_LEAVING}
                     for s in info.get("snapshots", [])
                     if s["name"] in (SAVED, SAVED_LEAVING)), None)

    def savepoint(self):
        with self.lock:
            return None if self.running() else self.saved()

    def resume(self, name):
        """Go on where save() stopped; False if another emulator saved it"""
        try:
            self.phone = self.launch("-loadvm", name)
            # From now on the disk changes, and this state is out of date
            error = self.phone.monitor(f"delvm {name}")
        except (OSError, ValueError):
            return False
        if error:
            print(error, file=sys.stderr, flush=True)
        if name == SAVED_LEAVING:
            self.leaving = time.time() + LEAVING_SECS
        return True

    def save(self):
        """Keep memory and devices in the disk image, then switch off"""
        with self.lock:
            if not self.running():
                return
            self.phone.save(SAVED_LEAVING if time.time() < self.leaving
                            else SAVED)
            self.phone.quit()
            if not self.mode:
                self.used()

    def used(self, fresh=None):
        """Android has prepared its apps, or has to do it again"""
        self.fresh = bool(fresh)
        phones.store(self.disk, fresh=fresh)

    # Other phones

    @staticmethod
    def room():
        """Linux ends some program when the memory is full, maybe a phone"""
        if not os.path.exists("/proc/meminfo"):     # macOS swaps instead
            return
        with open("/proc/meminfo") as f:
            free = int(re.search(r"MemAvailable:\s+(\d+)", f.read())[1])
        if free < 2 << 20:
            raise RuntimeError(
                "There is not enough memory for one more phone: it needs 2 GB "
                f"and {free / (1 << 20):.1f} GB are free. Close another one.")

    def create(self, name, copy):
        """A new phone, from the factory or like this one; its number"""
        if not copy:
            self.phones.factory()       # Complains if there is none
        number = self.phones.reserve(name)
        disk = self.phones.path(number)
        try:
            if copy:
                self.storage("copy", lambda: self.duplicate(disk))
                old = phones.load(self.disk)
                phones.store(disk, fresh=old.get("fresh"),
                             computer=old.get("computer"))
            else:
                self.phones.layer(disk)
                phones.store(disk, fresh=True)
        except BaseException:
            self.phones.remove(number)
            raise
        return number

    def duplicate(self, disk):
        """With its savepoint, which "qemu-img convert" would leave out"""
        if self.running():
            raise RuntimeError("Only a phone that is off can be copied.")
        part, size = disk + ".part", os.path.getsize(self.disk) or 1
        if shutil.disk_usage(os.path.dirname(disk)).free < size:
            raise RuntimeError(f"The copy needs {size / 1e9:.1f} GB.")
        try:
            self.copying = subprocess.Popen(
                ["cp", "--reflink=auto", self.disk, part],
                stderr=subprocess.PIPE)
            while self.copying.poll() is None:
                time.sleep(0.2)
                if os.path.exists(part):
                    self.job["percent"] = min(
                        os.path.getsize(part) / size * 100, 100)
            if self.copying.returncode:
                raise RuntimeError(self.copying.stderr.read().decode(
                    errors="replace").strip() or "Cancelled.")
            # Its folder is another one
            info = json.loads(subprocess.check_output(
                [QEMU_IMG, "info", "--output=json", self.disk]))
            if "backing-filename" in info:
                subprocess.run(
                    [QEMU_IMG, "rebase", "-u", "-f", "qcow2", "-F",
                     info["backing-filename-format"], "-b",
                     os.path.abspath(info.get("full-backing-filename",
                                              info["backing-filename"])),
                     part], check=True)
            os.replace(part, disk)
        finally:
            if os.path.exists(part):
                os.unlink(part)

    def reinstall(self):
        """As it left the factory; the storage of before stays next to it"""
        def work():
            new = os.path.splitext(self.disk)[0] + "-new.qcow2"
            self.phones.layer(new)
            self.stop()
            os.replace(self.disk, self.replaced("reinstall"))
            os.replace(new, self.disk)
            self.used(True)
        self.storage("reinstall", work)

    def rename(self, name):
        self.phones.rename(name)
        self.name = self.phones.name()

    def remove(self):
        def work():
            if self.running():
                raise RuntimeError("Only a phone that is off can be deleted.")
            self.phones.remove(self.phones.number)
        self.storage("delete", work)

    # Backups of the whole eMMC

    def storage(self, job, work):
        """Do something with the storage while the phone is off"""
        with self.lock:
            if self.job:
                raise RuntimeError("The phone's storage is being copied.")
            self.job = {"kind": job, "percent": 0}
        try:
            return work()
        finally:
            self.job = self.copying = None

    def convert(self, source, kind, target, *how):
        """Copy an image to a new file, which is only there if it is whole"""
        part = target + ".part"
        try:
            self.copying = subprocess.Popen(
                [QEMU_IMG, "convert", "-p", "-W", "-m", "8", "-f", kind, *how,
                 source, part], stdout=subprocess.PIPE,
                stderr=subprocess.PIPE)
            text = b""
            while piece := self.copying.stdout.read1(200):
                text = (text + piece)[-60:]
                if found := re.findall(rb"\(([\d.]+)/100%\)", text):
                    self.job["percent"] = float(found[-1])
            error = self.copying.stderr.read().decode(errors="replace")
            if self.copying.wait():
                raise RuntimeError(error.strip() or "Cancelled.")
            os.replace(part, target)
        finally:
            if os.path.exists(part):
                os.unlink(part)

    def cancel(self):
        if self.copying:
            self.copying.terminate()

    def backup(self, path):
        """All partitions in one file: raw if it is called .img, else small"""
        path = local(path)
        if os.path.realpath(path) in self.files():
            raise ValueError("this is the phone's own storage")
        how = (["-O", "raw"] if path.lower().endswith(".img") else
               ["-c", "-O", "qcow2"])
        on = self.running()

        def work():
            self.save()             # So that it can go on where it was
            self.convert(self.disk, "qcow2", path, *how)
        try:
            self.storage("backup", work)
        finally:
            if on and not self.job:
                self.start(mode="resume")

    def files(self):
        """The storage and the images it is a layer on"""
        chain = json.loads(subprocess.check_output(
            [QEMU_IMG, "info", "-U", "--output=json", "--backing-chain",
             self.disk]))
        return [os.path.realpath(image["filename"]) for image in chain]

    def restore(self, path):
        """Replace the storage; the one before stays next to it"""
        path = local(path)
        if os.path.realpath(path) in self.files():
            raise ValueError("this is the phone's own storage")

        def work():
            kind = self.examine(path)
            self.stop()
            new = os.path.splitext(self.disk)[0] + "-restored.qcow2"
            self.convert(path, kind, new, "-O", "qcow2")
            os.replace(self.disk, self.replaced("restore"))
            os.replace(new, self.disk)
            self.used()
        self.storage("restore", work)

    def replaced(self, why):
        return os.path.splitext(self.disk)[0] + f"-before-{why}.qcow2"

    def examine(self, path):
        """The format of a backup; refuses what cannot be a phone's storage"""
        with open(path, "rb") as f:
            kind = "qcow2" if f.read(4) == b"QFI\xfb" else "raw"
        info = json.loads(subprocess.check_output(
            [QEMU_IMG, "info", "--output=json", "-f", kind, path]))
        more = info.get("format-specific", {}).get("data", {})
        if ("backing-filename" in info or "data-file" in more) and (
                os.path.realpath(path) not in [
                    os.path.realpath(self.replaced(why))
                    for why in ("restore", "reinstall")]):
            raise RuntimeError("This image needs other files, so it is not "
                               "a backup.")
        # The partition table, with the eMMC's boot partitions or without
        for sector in 1, (12 << 20) // 512 + 1:
            with tempfile.NamedTemporaryFile() as t:
                subprocess.run([QEMU_IMG, "dd", "-f", kind, "-O", "raw",
                                "bs=512", f"skip={sector}",
                                f"count={sector + 1}", f"if={path}",
                                f"of={t.name}"], stdout=subprocess.DEVNULL,
                               stderr=subprocess.DEVNULL)   # Too short
                with open(t.name, "rb") as f:
                    if f.read(8) == b"EFI PART":
                        return kind
        raise RuntimeError("This file does not have the partitions of a "
                           "phone.")

    def release(self, phone, held, start):
        """Let the keys go once the bootloader has seen them"""
        end = time.time() + 30
        while time.time() < end and self.running() and not any(
                text in phone.console()[start:] for text in
                ("udc_start", "booting linux")):
            time.sleep(0.2)
        with self.lock:
            if phone is self.phone and self.running():
                for key in held:
                    phone.key(key, False)

    def running(self):
        return self.phone is not None and self.phone.proc.poll() is None

    def stop(self):
        with self.lock:
            if self.running():
                self.phone.quit()

    def input(self, events):
        with self.lock:
            if not self.running():
                return
            if events and self.skipping:    # Time matters to somebody now
                self.skip_idle(0)
            for e in events:
                if "key" in e:
                    if e["key"] in KEYS:
                        self.phone.key(e["key"], bool(e["down"]))
                    continue
                x = min(max(int(e["x"]), 0), 719)
                y = min(max(int(e["y"]), 0), 1279)
                down = e.get("down")
                self.phone.touch(x, y, None if down is None else bool(down))

    def controls(self):
        """The current values, and the colour of the notification light"""
        with self.lock:
            if not self.running():
                return {}
            return {name: self.phone.cmd("qom-get", path="/machine",
                                         property=name)
                    for name in sorted(CONTROLS | {"led-color"})}

    def control(self, values):
        if not CONTROLS >= values.keys():
            raise ValueError("unknown control")
        with self.lock:
            if self.running():
                for name, value in values.items():
                    self.phone.cmd("qom-set", path="/machine", property=name,
                                   value=value)
                if values and self.unbearable():
                    self.leaving = time.time() + LEAVING_SECS

    def unbearable(self):
        """Whether Android switches itself off, as on the real phone"""
        now = self.controls()
        return (now["battery-temperature"] > 68 or
                now["cpu-temperature"] >= 97 or
                now["battery-percent"] == 0 and not now["usb-cable"])

    def picture(self):
        """(number, width, height, RGB bytes), or None while it changes"""
        number, w, h = struct.unpack_from("<III", self.frames)
        if number % 2 or not number:
            return None
        rgb = self.frames[16:16 + w * h * 3]
        same = struct.unpack_from("<I", self.frames)[0] == number
        return (number, w, h, rgb) if same else None

    def watch(self):
        """Take over pictures while somebody looks"""
        last = None
        while True:
            watched = time.time() < self.wanted
            struct.pack_into("<I", self.frames, 12, watched)
            time.sleep(LOOK_SECS if watched else 0.05)
            number = struct.unpack_from("<I", self.frames)[0]
            if not watched or (self.phone, number) == last:
                continue
            got = self.picture()
            if got:
                last = self.phone, got[0]
                with self.cond:
                    self.pixels = got[1:]
                    self.version += 1
                    self.cond.notify_all()

    def next_frame(self, seen):
        """A picture other than the one seen, or None if there is no new one"""
        self.wanted = time.time() + WAIT_SECS + 1
        with self.cond:
            self.cond.wait_for(lambda: self.version != seen, WAIT_SECS)
            if self.version == seen or not self.pixels:
                return None
            return self.version, *self.pixels


def local(path):
    """The app on Windows names files its way"""
    if re.match(r"[A-Za-z]:[\\/]|\\\\", path):
        path = subprocess.check_output(["wslpath", "-u", path],
                                       text=True).rstrip("\n")
    if not os.path.isabs(path):
        raise ValueError("a complete path is needed")
    return path


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    disable_nagle_algorithm = True      # Each answer is two small writes

    def log_message(self, *args):
        pass

    def reply(self, code, body=b"", kind="application/json", **headers):
        self.send_response(code)
        self.send_header("Content-Type", kind)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        for name, value in headers.items():
            self.send_header(name.replace("_", "-"), str(value))
        self.end_headers()
        self.wfile.write(body)

    def ours(self):
        """Other web sites must not reach the phone through the browser"""
        port = self.server.server_port
        hosts = f"localhost:{port}", f"127.0.0.1:{port}"
        origin = self.headers.get("Origin")
        if self.headers.get("Host") in hosts and (
                origin is None or origin in [f"http://{h}" for h in hosts]):
            return True
        self.close_connection = True
        self.reply(403)
        return False

    def do_GET(self):
        m = self.server.machine
        if not self.ours():
            return
        path, _, query = self.path.partition("?")
        if path == "/":
            with open(f"{HERE}/index.html", "rb") as f:
                self.reply(200, f.read(), "text/html; charset=utf-8")
        elif path == "/state":
            on = m.running()
            self.reply(200, json.dumps({
                "running": on, "resumed": m.resumed,
                "leaving": on and time.time() < m.leaving,
                "mode": m.mode, "job": m.job, "name": m.name,
                "number": m.phones.number, "fresh": m.fresh,
                "computer": m.link.on, "usb": m.link.mode,
                "client": bool(m.link.client), "ports": m.link.ports,
                "usb_problem": m.link.problem,
                "native": getattr(m, "native", False),
                "can_native": getattr(m, "can_native", False),
                "seconds": time.time() - m.since if on else 0}).encode())
        elif path == "/saved":
            try:
                self.reply(200, json.dumps(m.savepoint()).encode())
            except (OSError, ValueError, subprocess.SubprocessError) as e:
                self.reply(500, str(e).encode())
        elif path == "/phones":
            self.reply(200, json.dumps(m.phones.all()).encode())
        elif path == "/controls":
            try:
                values = m.controls()
            except (OSError, ValueError):       # It has just gone off
                values = {}
            self.reply(200, json.dumps(values).encode())
        elif path == "/frame":
            got = m.next_frame(int(query) if query.isdigit() else 0)
            if not got:
                self.reply(204)
                return
            version, w, h, data = got
            self.reply(200, data, "application/octet-stream",
                       X_Version=version, X_Width=w, X_Height=h)
        else:
            self.reply(404)

    def do_POST(self):
        m = self.server.machine
        size = int(self.headers.get("Content-Length") or 0)
        if size > 1 << 20 or not self.ours():
            self.close_connection = True
            return
        try:
            body, answer = json.loads(self.rfile.read(size) or b"null"), {}
            if self.path == "/input":
                m.input(body)
            elif self.path == "/controls":
                m.control(body)
            elif self.path == "/start":
                m.start(HELD.get(body, ()), body)
            elif self.path == "/restart":
                m.restart(body["mode"], bool(body.get("soft")))
            elif self.path == "/computer":
                m.computer(body)
            elif self.path == "/backup":
                m.backup(body)
            elif self.path == "/restore":
                m.restore(body)
            elif self.path == "/create":
                answer = m.create(body.get("name"), bool(body.get("copy")))
            elif self.path == "/reinstall":
                m.reinstall()
            elif self.path == "/rename":
                m.rename(body)
            elif self.path == "/delete":
                m.remove()
            elif self.path == "/cancel":
                m.cancel()
            elif self.path == "/stop":
                m.stop()
            elif self.path == "/save":
                m.save()
            elif self.path == "/exit":
                threading.Thread(target=self.server.shutdown).start()
            else:
                self.reply(404)
                return
            self.reply(200, json.dumps(answer).encode())
        except (ValueError, KeyError, TypeError, AttributeError) as e:
            self.reply(400, json.dumps(str(e)).encode())
        except (OSError, RuntimeError, subprocess.SubprocessError) as e:
            self.reply(500, json.dumps(str(e)).encode())


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--port", type=int, default=8916)
    ap.add_argument("--base")
    ap.add_argument("--wait", action="store_true")
    ap.add_argument("disk")
    args = ap.parse_args()
    disk = os.path.abspath(args.disk)
    if not os.path.exists(disk):
        if not args.base:
            ap.error(f"{disk} does not exist; --base says what to start from")
        subprocess.check_call(
            [QEMU_IMG, "create", "-q", "-f", "qcow2", "-F", "qcow2",
             "-b", os.path.abspath(args.base), disk])
    # Do not leave the phone behind, whichever way this program is ended
    for sig in signal.SIGINT, signal.SIGTERM, signal.SIGHUP:
        signal.signal(sig, signal.default_int_handler)
    with tempfile.TemporaryDirectory() as tmp:
        pbl = f"{HERE}/../firmware/pbl/pbl.elf"     # From the Linux setup
        if not os.path.exists(pbl):
            pbl = f"{tmp}/pbl.elf"
            subprocess.check_call(
                ["bash", f"{HERE}/../firmware/pbl/build.sh", pbl])
        server = ThreadingHTTPServer(("127.0.0.1", args.port), Handler)
        server.daemon_threads = True
        server.machine = Machine(tmp, disk, pbl, args.port)
        server.machine.serve_usb(args.port + 1, args.port + 2)
        if not args.wait:
            server.machine.start()
        print(f"http://localhost:{args.port}/", flush=True)
        try:
            server.serve_forever()
        except KeyboardInterrupt:
            pass
        finally:
            server.machine.cancel()
            server.machine.stop()
            server.machine.shared.close()       # This deletes the file


if __name__ == "__main__":
    main()

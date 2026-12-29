#!/usr/bin/env python3
"""The emulated Fairphone 4 for fp4_app.pyw, like phone_gui.py for the Redmi 2.

Usage: fp4_gui.py [--port 8936] [--wait] <folder>

<folder> is one that tests/fp4_android.py has prepared. It keeps what the phone
writes. There are no savepoints yet: switching off means that Android ends.
"""
import argparse, mmap, os, signal, struct, subprocess, sys, tempfile
import threading, time
from http.server import ThreadingHTTPServer
from pathlib import Path
from types import SimpleNamespace

import phone_gui

HERE = Path(__file__).resolve().parent
QEMU = os.environ.get("QEMU", os.path.expanduser(
    "~/msm8916-qemu/qemu/build/qemu-system-aarch64"))
WIDTH, HEIGHT = 1080, 2340
KEYS = {"power": "power", "volumeup": "volume-up",
        "volumedown": "volume-down"}
END_SECS = 120          # What Android gets to switch itself off
ASK_TIMES = 5           # Android can be too busy to answer
# While Android starts, the phone's clock is slower than the real one by this:
# its watchdog would take the emulated processors for stuck, and start it again.
# That goes on for some minutes after "boot completed". At full clock, Android
# ends programs that take too long and starts them again, which never settles.
START_DIVISOR = 4
CALM_CORES, CALM_SECS = 2.5, 30     # Calm: it uses fewer of the PC's cores
MAX_BUSY_SECS = 900                 # But no longer than this
os.environ["PATH"] += ":/usr/sbin"      # The tests need tools from there


class Fairphone(phone_gui.Machine):
    """Only what differs from the Redmi 2, which has a savepoint and layers"""

    def __init__(self, tmp, folder, tests):
        self.tmp, self.folder, self.tests = tmp, folder, tests
        self.mode, self.name, self.job = "", "Phone 1", None
        self.resumed, self.fresh, self.leaving = False, False, 0
        self.copying = None
        self.phones = SimpleNamespace(number=1, all=lambda: [])
        self.link = SimpleNamespace(on=True, mode=None, client=None, ports=[],
                                    problem=None)
        self.lock, self.cond = threading.RLock(), threading.Condition()
        self.phone, self.since = None, 0
        self.adb = threading.Lock()     # The phone has one cable
        self.version, self.pixels, self.wanted = 0, None, 0
        self.shared = tempfile.NamedTemporaryFile(prefix="fairphone4-")
        self.shared.truncate(8 << 20)
        self.frames = mmap.mmap(self.shared.fileno(), 0)
        threading.Thread(target=self.watch, daemon=True).start()

    def running(self):
        return (self.phone is not None and
                self.phone.process.poll() is None)

    def start(self, held=(), mode=""):
        with self.lock:
            if self.running():
                return
            self.frames[:16] = bytes(16)
            self.phone = self.tests.Phone(
                self.folder, self.tmp, True,
                more=["-machine", f"clock-divisor={START_DIVISOR}",
                      "-global", f"msm-mdss.frames={self.shared.name}"])
            self.since = time.time()
            threading.Thread(target=self.speed_up, args=(self.phone,),
                             daemon=True).start()

    def cpu_secs(self, phone):
        """The time that the emulator has used on all cores"""
        text = subprocess.check_output(
            ["ps", "-o", "time=", "-p", str(phone.process.pid)], text=True)
        days, _, rest = text.strip().rpartition("-")
        secs = 0
        for part in rest.split(":"):
            secs = secs * 60 + float(part)
        return secs + int(days or 0) * 86400

    def shell(self, phone, command, timeout=20):
        with self.adb:
            adb = self.tests.Adb(phone.port, 20, key=self.tests.AdbKey(
                str(self.folder / "key")))
            try:
                return adb.shell(command, timeout)
            finally:
                adb.s.close()

    def started(self, phone):
        try:
            return self.shell(phone, "getprop sys.boot_completed"
                              ).strip() == "1"
        except (OSError, self.tests.UsbError):
            return False            # Not yet, or too busy to answer

    def rest(self, phone):
        """Switches off what waits for chips that are not emulated.

        Android ends and restarts these programs without end. It starts the
        one for NFC even if it is disabled, so that is removed for the user:
        "cmd package install-existing com.android.nfc" brings it back.
        Bluetooth can be switched on again in the phone's settings.
        """
        try:
            self.shell(phone, "if pm list packages --user 0 | "
                       "grep -q com.android.nfc; then "
                       "pm uninstall -k --user 0 com.android.nfc; "
                       "cmd bluetooth_manager disable; fi", 60)
        except (OSError, self.tests.UsbError):
            pass                    # At the next start, then

    def speed_up(self, phone):
        """Lets the clock run normally once Android has started and is calm"""
        try:
            while not self.started(phone):
                time.sleep(10)
                if phone.process.poll() is not None:
                    return
            self.rest(phone)
            end = time.monotonic() + MAX_BUSY_SECS
            while time.monotonic() < end:
                before = self.cpu_secs(phone)
                time.sleep(CALM_SECS)
                if (self.cpu_secs(phone) - before) / CALM_SECS < CALM_CORES:
                    break
            with self.lock:
                phone.monitor.command("qom-set", path="/machine",
                                      property="clock-divisor", value=1)
            print(f"full clock after {time.time() - self.since:.0f} s",
                  flush=True)
        except (OSError, subprocess.CalledProcessError):
            pass                    # Switched off meanwhile

    def stop(self):
        """Like pulling out the battery"""
        with self.lock:
            if self.running():
                self.phone.__exit__()

    def save(self):
        """Android writes everything and switches the phone off"""
        with self.lock:
            if not self.running():
                return
            for attempt in range(ASK_TIMES):
                try:
                    self.shell(self.phone, "sync; svc power shutdown", 60)
                    break
                except (OSError, self.tests.UsbError) as error:
                    if attempt == ASK_TIMES - 1:
                        raise RuntimeError(
                            "Android does not answer yet, so it cannot "
                            "switch itself off.") from error
                    time.sleep(3)
            end = time.time() + END_SECS
            while time.time() < end and self.running():
                time.sleep(0.5)
            self.stop()

    def restart(self, mode, soft=False):
        with self.lock:
            self.save()
            self.start()

    def input(self, events):
        with self.lock:
            if not self.running():
                return
            for e in events:
                if "key" in e:
                    if e["key"] in KEYS:
                        self.phone.key(KEYS[e["key"]], bool(e["down"]))
                    continue
                send = [{"type": "abs", "data": {
                    "axis": axis, "value": round(
                        min(max(int(e[axis]), 0), size - 1) * 0x7fff /
                        (size - 1))}}
                        for axis, size in (("x", WIDTH), ("y", HEIGHT))]
                if e.get("down") is not None:
                    send.append({"type": "btn", "data": {
                        "button": "left", "down": bool(e["down"])}})
                self.phone.monitor.command("input-send-event", events=send)

    def controls(self):
        return {}

    def control(self, values):
        if values:
            raise ValueError("unknown control")


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--port", type=int, default=8936)
    ap.add_argument("--wait", action="store_true")
    ap.add_argument("folder")
    args = ap.parse_args()
    folder = Path(args.folder).resolve()
    if not (folder / "ready").exists():
        ap.error(f"{folder} is not prepared; see tests/fp4_android.py")
    # The tests take their settings from the command line
    sys.argv = ["fp4_android.py", "", str(folder), QEMU]
    sys.path.append(str(HERE.parent / "tests"))
    import fp4_android
    for sig in signal.SIGINT, signal.SIGTERM, signal.SIGHUP:
        signal.signal(sig, signal.default_int_handler)
    with tempfile.TemporaryDirectory() as tmp:
        subprocess.check_call(
            ["bash", str(HERE.parent / "firmware/pbl-fp4/build.sh"),
             f"{tmp}/rom.elf"])
        server = ThreadingHTTPServer(("127.0.0.1", args.port),
                                     phone_gui.Handler)
        server.daemon_threads = True
        server.machine = Fairphone(tmp, folder, fp4_android)
        if not args.wait:
            server.machine.start()
        print(f"http://localhost:{args.port}/", flush=True)
        try:
            server.serve_forever()
        except KeyboardInterrupt:
            pass
        finally:
            server.machine.stop()
            server.machine.shared.close()       # This deletes the file


if __name__ == "__main__":
    main()

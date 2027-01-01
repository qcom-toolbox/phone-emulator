#!/usr/bin/env python3
"""The emulated Fairphone 4 for fp4_app.pyw, like phone_gui.py for the Redmi 2.

Usage: fp4_gui.py [--port 8936] [--wait] <folder>

<folder> is one that tests/fp4_android.py has prepared. It keeps what the phone
writes. There are no savepoints yet: switching off means that Android ends.
"""
import argparse, ctypes, mmap, os, shutil, signal, struct, subprocess, sys
import tempfile, threading, time
from http.server import ThreadingHTTPServer
from pathlib import Path
from types import SimpleNamespace

import phone_gui, usb_link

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
# Half the speed is enough on a PC with many cores (tried with 16, which run 32
# threads).
START_DIVISOR = 2 if (sys.platform == "linux" and
                      (os.cpu_count() or 1) >= 24) else 4
# Such a PC needs that only once Android's own programs run. Before, the
# bootloader and the kernel mostly wait.
FIRST_DIVISOR = 1 if START_DIVISOR == 2 else START_DIVISOR


def code_cache():
    """QEMU's arguments for more translated code: Android fills 1 GiB"""
    try:
        size = os.sysconf("SC_PAGE_SIZE") * os.sysconf("SC_PHYS_PAGES")
    except (ValueError, OSError):
        return []
    if sys.platform != "linux" or size < 14 << 30:
        return []
    return ["-accel", "tcg,thread=multi,tb-size=2047"]


CALM_CORES, CALM_SECS = 2.5, 30     # Calm: it uses fewer of the PC's cores
MAX_BUSY_SECS = 900                 # But no longer than this
os.environ["PATH"] += ":/usr/sbin"      # The tests need tools from there


def mac_can():
    """Whether this Mac's processor can run Android's 64-bit code.

    That needs a virtual machine with EL2, which came with the M3. FP4_M4=0 in
    the environment says no.
    """
    if sys.platform != "darwin" or os.environ.get("FP4_M4") == "0":
        return False
    try:
        can = ctypes.c_bool()
        return ctypes.CDLL(
            "/System/Library/Frameworks/Hypervisor.framework/Hypervisor"
            ).hv_vm_config_get_el2_supported(
                ctypes.byref(can)) == 0 and can.value
    except (OSError, AttributeError):
        return False


class Fairphone(phone_gui.Machine):
    """Only what differs from the Redmi 2, which has a savepoint and layers"""

    def __init__(self, tmp, folder, tests, hid_bin=None):
        self.tmp, self.folder, self.tests = tmp, folder, tests
        self.hid_bin, self.hid_proc, self.hid_pushed = hid_bin, None, False
        self.hid_lock = threading.Lock()
        self.mode, self.name, self.job = "", "Phone 1", None
        self.resumed, self.fresh, self.leaving = False, False, 0
        self.copying = None
        self.phones = SimpleNamespace(number=1, all=lambda: [])
        self.link = SimpleNamespace(on=True, mode=None, client=None, ports={},
                                    problem=None)
        self.lock, self.cond = threading.RLock(), threading.Condition()
        self.phone, self.since = None, 0
        # Whether the Mac's processor is to run what it can: see mac_can()
        self.native = self.can_native = mac_can()
        self.adb = threading.Lock()     # The phone has one cable
        self.version, self.pixels, self.wanted = 0, None, 0
        self.shared = tempfile.NamedTemporaryFile(prefix="fairphone4-")
        self.shared.truncate(8 << 20)
        self.frames = mmap.mmap(self.shared.fileno(), 0)
        threading.Thread(target=self.watch, daemon=True).start()

    def running(self):
        return (self.phone is not None and
                self.phone.process.poll() is None)

    def usb_port(self):
        if not self.running():
            return None
        if not self.mode and not self.resumed:
            return None
        return self.phone.port

    def serve_usb(self, adb_port, fastboot_port):
        self.link = usb_link.Link(self.usb_port, self.replug, adb_port,
                                  fastboot_port)

    def replug(self):
        """Toggle the USB cable so Android or Fastboot re-enumerates"""
        with self.lock:
            if not self.running():
                return
            for plugged in False, True:
                try:
                    self.phone.monitor.command(
                        "qom-set", path="/machine/usb-device",
                        property="usb-cable", value=plugged)
                except OSError:
                    return
                if not plugged:
                    time.sleep(1.5)

    def computer(self, on):
        """Whether the USB cable leads to this computer or to a charger"""
        self.link.on = bool(on)
        if not self.link.on:
            self.link.drop()
        self.replug()

    def release_key(self, phone, mode):
        """Let the boot key go once the bootloader has acted on it"""
        key = "volume-down" if mode == "fastboot" else "volume-up"
        end = time.time() + (60 if mode == "recovery" else 45)
        while time.time() < end and phone.process.poll() is None:
            uart = phone.uart() if (phone.tmp / "uart").exists() else ""
            if mode == "fastboot":
                if (self.link.mode == "fastboot" or
                        "Fastboot: Initializing" in uart):
                    break
            elif ("Booting Into Recovery Mode" in uart or
                  "boot state:" in uart):
                break
            time.sleep(0.3)
        with self.lock:
            if phone is self.phone and self.running():
                try:
                    phone.key(key, False)
                except OSError:
                    pass

    def clear_stale_wipe(self):
        """Remove a leftover --wipe_data BCB from unlock before entering Recovery"""
        disk_path = self.folder / "lun0.img"
        try:
            with open(disk_path, "rb+") as disk:
                off = self.tests.fp4_debug_boot.partition(disk, "misc")
                disk.seek(off)
                bcb = disk.read(2048)
                if bcb[:32] == bytes(32) and b"--wipe_data" in bcb[64:]:
                    disk.seek(off)
                    disk.write(bytes(2048))
        except (OSError, SystemExit):
            pass

    def start(self, held=(), mode=""):
        """Start in Android, "fastboot", "recovery", or switch speed mode"""
        with self.lock:
            if self.running():
                return
            if mode in ("software", "native"):
                self.native = mode == "native" and self.can_native
                boot_mode = ""
            elif mode in ("fastboot", "recovery"):
                boot_mode = mode
            else:
                boot_mode = ""
            self.mode = boot_mode
            if boot_mode == "recovery":
                self.clear_stale_wipe()
            self.frames[:16] = bytes(16)
            # The emulator takes this from the environment
            os.environ.pop("FP4_M4", None)
            if self.native:
                os.environ["FP4_M4"] = "1"
            divisor = (1 if self.native or boot_mode == "fastboot" else
                       START_DIVISOR if boot_mode else FIRST_DIVISOR)
            more = ["-machine", f"clock-divisor={divisor}",
                    "-global", f"msm-mdss.frames={self.shared.name}",
                    *([] if self.native else code_cache())]
            if boot_mode == "recovery":
                more += ["-global", "qcom-pmic-arb.volume-up=on"]
            self.phone = self.tests.Phone(
                self.folder, self.tmp, True,
                volume_down=(boot_mode == "fastboot"), more=more)
            self.since, self.resumed = time.time(), False
            if boot_mode:
                threading.Thread(target=self.release_key,
                                 args=(self.phone, boot_mode),
                                 daemon=True).start()
            else:
                threading.Thread(target=self.speed_up,
                                 args=(self.phone, self.native),
                                 daemon=True).start()
            if self.native and not boot_mode:
                threading.Thread(target=self.fall_back, args=(self.phone,),
                                 daemon=True).start()

    def fall_back(self, phone):
        """In case the emulator ends by itself before Android has started"""
        phone.process.wait()
        with self.lock:
            if (self.phone is not phone or self.resumed or
                    phone.process.returncode == 0 or
                    getattr(phone, "stopped", False)):
                return              # Switched off, or started again
            print(f"the emulator ended with {phone.process.returncode}: "
                  "software only from now on", flush=True)
            self.start(mode="software")

    def cpu_secs(self, phone):
        """The time that the emulator has used on all cores"""
        text = subprocess.check_output(
            ["ps", "-o", "time=", "-p", str(phone.process.pid)], text=True)
        days, _, rest = text.strip().rpartition("-")
        secs = 0
        for part in rest.split(":"):
            secs = secs * 60 + float(part)
        return secs + int(days or 0) * 86400

    def attach(self, phone):
        """Take the USB cable from the link, which the caller holds, for ADB"""
        self.link.drop()
        end = time.time() + 3
        while self.link.device is not None and time.time() < end:
            time.sleep(0.05)
        key = self.tests.AdbKey(str(self.folder / "key"))
        # Android sets its USB up again when a computer has gone. That takes a
        # moment, and who connects too early is thrown out.
        for attempt in range(ASK_TIMES):
            time.sleep(0.4)
            try:
                return self.tests.Adb(phone.port, 20, key=key)
            except OSError:
                if attempt == ASK_TIMES - 1 or not self.running():
                    raise

    def shell(self, phone, command, timeout=20):
        with self.adb, self.link.held:
            adb = self.attach(phone)
            try:
                return adb.shell(command, timeout)
            finally:
                adb.s.close()

    def started(self, phone):
        """Wait for boot_completed and run one-time housekeeping in one hop"""
        try:
            with self.adb, self.link.held:
                adb = self.attach(phone)
                try:
                    out = adb.shell(
                        '[ "$(getprop sys.boot_completed)" = 1 ] || exit 0; '
                        "pm list packages --user 0 | grep -q com.android.nfc "
                        "|| cmd package install-existing com.android.nfc; "
                        "[ $(settings get global fp4_emulator_rest) = 1 ] "
                        "|| { cmd bluetooth_manager disable; "
                        "settings put global fp4_emulator_rest 1; }; "
                        "echo BOOTED", 60)
                    phone.answers = True
                    if "BOOTED" not in out:
                        return False
                    if self.hid_bin and os.path.exists(self.hid_bin):
                        with open(self.hid_bin, "rb") as f:
                            adb.push(f.read(), "/data/local/tmp/fp4_hid")
                        adb.shell("chmod 755 /data/local/tmp/fp4_hid", 20)
                        self.hid_pushed = True
                    return True
                finally:
                    adb.s.close()
        except (OSError, self.tests.UsbError):
            return False            # Not yet, or too busy to answer

    def slow_down(self, phone):
        """Android answers, so its watchdog runs from now on"""
        if (self.native or START_DIVISOR == FIRST_DIVISOR or
                not getattr(phone, "answers", False) or
                getattr(phone, "slowed", False)):
            return
        with self.lock:             # Not in started(), which has the cable
            phone.monitor.command("qom-set", path="/machine",
                                  property="clock-divisor", value=START_DIVISOR)
        phone.slowed = True

    def speed_up(self, phone, native):
        """Lets the clock run normally once Android has started and is calm"""
        try:
            while not self.started(phone):
                self.slow_down(phone)
                time.sleep(3 if native or FIRST_DIVISOR == 1 else 10)
                if phone.process.poll() is not None:
                    return
            self.slow_down(phone)
            self.resumed = True     # So the window no longer says "Starting"
            print(f"started after {time.time() - self.since:.0f} s",
                  flush=True)
            if native:
                return              # Its clock is right from the beginning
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

    def hid_stop(self):
        with self.hid_lock:
            p, self.hid_proc = self.hid_proc, None
            if p and p.poll() is None:
                try:
                    p.stdin.write(b"Q\n")
                    p.stdin.flush()
                    p.stdin.close()
                except OSError:
                    pass
                try:
                    p.wait(2)
                except subprocess.TimeoutExpired:
                    p.kill()

    def hid_start(self):
        """Attach virtual HID mouse & keyboard over adb's multiplexed shell"""
        with self.hid_lock:
            if self.hid_proc and self.hid_proc.poll() is None:
                return self.hid_proc
            adb = shutil.which("adb")
            adb_port = self.link.ports.get("adb")
            if not adb or not adb_port:
                raise RuntimeError("adb is not available on this computer.")
            serial = f"127.0.0.1:{adb_port}"
            subprocess.run([adb, "connect", serial], stdin=subprocess.DEVNULL,
                           stdout=subprocess.DEVNULL,
                           stderr=subprocess.DEVNULL, timeout=5)
            st = subprocess.run([adb, "-s", serial, "get-state"],
                                stdin=subprocess.DEVNULL, capture_output=True,
                                text=True, timeout=5)
            if st.returncode != 0 or st.stdout.strip() != "device":
                msg = (st.stdout + st.stderr).strip()
                if "unauthorized" in msg:
                    raise RuntimeError(
                        "Allow USB debugging on the phone's screen first, "
                        "then switch to Mouse & keyboard again.")
                raise RuntimeError(
                    "ADB is not ready yet (wait for Android to finish "
                    "starting, or check Connection to this computer…).")
            if not self.hid_pushed and self.hid_bin and os.path.exists(
                    self.hid_bin):
                subprocess.run([adb, "-s", serial, "push", self.hid_bin,
                                "/data/local/tmp/fp4_hid"],
                               stdin=subprocess.DEVNULL,
                               stdout=subprocess.DEVNULL,
                               stderr=subprocess.DEVNULL, timeout=15)
                subprocess.run([adb, "-s", serial, "shell",
                                "chmod 755 /data/local/tmp/fp4_hid"],
                               stdin=subprocess.DEVNULL,
                               stdout=subprocess.DEVNULL,
                               stderr=subprocess.DEVNULL, timeout=10)
                self.hid_pushed = True
            p = subprocess.Popen(
                [adb, "-s", serial, "shell", "-T", "/data/local/tmp/fp4_hid"],
                stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                stderr=subprocess.DEVNULL)
            line = p.stdout.readline().decode(errors="replace").strip()
            if line != "OK":
                p.kill()
                raise RuntimeError("Could not open /dev/uhid on the phone.")
            self.hid_proc = p
            return p

    def hid_send(self, line):
        with self.hid_lock:
            p = self.hid_proc
            if not p or p.poll() is not None:
                return
            try:
                p.stdin.write(line)
                p.stdin.flush()
            except OSError:
                self.hid_proc = None

    def stop(self):
        """Like pulling out the battery"""
        self.hid_stop()
        with self.lock:
            if self.phone:
                self.phone.stopped = True       # No fall_back() then
            if self.running():
                self.phone.__exit__()
            self.link.drop()
            self.hid_pushed = False

    def save(self):
        """Android writes everything and switches the phone off"""
        with self.lock:
            if not self.running():
                return
            if (self.mode in ("fastboot", "recovery") or
                    (not self.resumed and self.link.mode != "adb")):
                self.stop()
                return
            for attempt in range(ASK_TIMES):
                try:
                    self.shell(self.phone, "sync; svc power shutdown", 60)
                    break
                except (OSError, self.tests.UsbError) as error:
                    if not self.running():
                        break           # It did, before it could answer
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
            if self.running():
                if self.mode in ("fastboot", "recovery"):
                    self.stop()
                else:
                    try:
                        self.save()
                    except RuntimeError:
                        if soft:
                            raise
                        self.stop()
            self.start(mode=mode)

    def input(self, events):
        with self.lock:
            if not self.running():
                return
            for e in events:
                if "hid_mode" in e:
                    if e["hid_mode"]:
                        self.hid_start()
                    else:
                        self.hid_stop()
                    continue
                if "mouse" in e:
                    btn, dx, dy, wh, hw = e["mouse"]
                    self.hid_send(
                        f"M {int(btn)} {int(dx)} {int(dy)} {int(wh)} "
                        f"{int(hw)}\n".encode())
                    continue
                if "kbd" in e:
                    vals = [int(v) & 0xff for v in e["kbd"][:7]]
                    vals += [0] * (7 - len(vals))
                    self.hid_send(("K " + " ".join(f"{v:02x}" for v in vals)
                                   + "\n").encode())
                    continue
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
        hid_bin = None
        cc = (os.environ.get("AARCH64_CC") or
              shutil.which("aarch64-linux-gnu-gcc") or
              shutil.which("aarch64-elf-gcc"))
        if (HERE / "fp4_hid.c").exists() and cc:
            hid_bin = f"{tmp}/fp4_hid"
            subprocess.check_call([
                cc, "-ffreestanding", "-nostdlib",
                "-static", "-s", "-O2", "-o", hid_bin,
                str(HERE / "fp4_hid.c")])
        server = ThreadingHTTPServer(("127.0.0.1", args.port),
                                     phone_gui.Handler)
        server.daemon_threads = True
        server.machine = Fairphone(tmp, folder, fp4_android, hid_bin=hid_bin)
        server.machine.serve_usb(args.port + 1, args.port + 2)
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

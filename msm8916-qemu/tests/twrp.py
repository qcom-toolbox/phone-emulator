#!/usr/bin/env python3
"""Flash TWRP through the original Fastboot, then use its screen and ADB.

Usage: twrp.py <emmc.img> <twrp.img> [screenshot-prefix]

Everything the phone runs is unmodified, but for the boot ROM substitute. The
image comes from mkemmc.py and is not changed.
"""
import hashlib, os, subprocess, sys, tempfile, time
import usbip
from phone import Phone, overlay, pbl_args

EMMC, TWRP = sys.argv[1:3]
SHOTS = sys.argv[3] if len(sys.argv) > 3 else None
HERE = os.path.dirname(os.path.abspath(__file__))
SLIDER = (100, 1110, 700, 1110)
bad = 0


def check(name, ok, detail=""):
    global bad
    bad += not ok
    print(f"{'PASS' if ok else 'FAIL'} {name}" + ("" if ok else f": {detail}"))
    return ok


def shot(p, name):
    return p.screen(SHOTS and f"{SHOTS}-{name}.png")[2]


def share(px, colour, tolerance=12):
    """Share of the screen in about this colour, from a sample"""
    n = [all(abs(px[i + c] - colour[c]) <= tolerance for c in range(3))
         for i in range(0, len(px), 3 * 37)]
    return sum(n) / len(n)


def wait_screen(p, test, secs):
    end = time.time() + secs
    while time.time() < end:
        px = p.screen()[2]
        if test(px):
            return True
        time.sleep(0.5)
    return False


def surroundings(p, a):
    """Change what is around the phone and look at what its drivers measure"""
    def put(**values):
        for name, value in values.items():
            p.cmd("qom-set", path="/machine", property=name.replace("_", "-"),
                  value=value)

    def read(path):
        return a.shell(f"cat {path}").split()

    def events(name, **values):
        """Last value of each axis of an input device after a change"""
        a.shell("for i in /sys/class/input/event*; do "
                f'[ "$(cat $i/device/name)" = {name} ] && '
                "(nohup cat /dev/input/${i##*/} > /tmp/e 2> /dev/null & "
                "echo $! > /tmp/pid); done")
        put(**values)
        time.sleep(1.5)
        words = [int(w, 16) for line in a.shell(
            "kill $(cat /tmp/pid); hexdump -v /tmp/e").splitlines()
            for w in line.split()[1:]]
        last = {}
        for i in range(0, len(words) - 7, 8):       # time, type, code, value
            if words[i + 4] == 3:
                value = words[i + 6] | words[i + 7] << 16
                last[words[i + 5]] = value - (value >> 31 << 32)
        return last

    battery = "/sys/class/power_supply/battery"
    put(battery_percent=37, battery_temperature=48,
        battery_microvolts=3650000)
    time.sleep(1)
    got = read(f"{battery}/capacity {battery}/temp {battery}/voltage_now")
    check("battery can be changed", got[:2] == ["37", "480"] and
          abs(int(got[2]) - 3650000) < 2000, got)
    put(battery_percent=80, battery_temperature=25,
        battery_microvolts=3800000, cpu_temperature=57, pmic_temperature=61)
    got = dict(line.split() for line in a.shell(
        "for z in /sys/class/thermal/thermal_zone*; do "
        "echo $(cat $z/type) $(cat $z/temp); done").splitlines())
    check("temperatures can be changed", got.get("tsens_tz_sensor5") == "57"
          and abs(int(got.get("pm8916_tz", 0)) - 61000) < 200, got)
    put(cpu_temperature=40, pmic_temperature=37)

    a.shell("for s in /sys/class/sensors/*; do echo 1 > $s/enable; done")
    # How the values are ordered and scaled is up to each driver
    got = events("MPU6050-accel", acceleration_x=500, acceleration_y=-250)
    size = sum(v * v for v in got.values()) ** 0.5
    check("accelerometer", len(got) == 3 and
          sorted(round(abs(v) / size, 1) for v in got.values()) ==
          [0.2, 0.4, 0.9], got)
    got = events("gyroscope", rotation_x=100, rotation_y=50, rotation_z=-200)
    size = max(map(abs, got.values()), default=1)
    check("gyroscope", sorted(round(abs(v) / size, 2)
                              for v in got.values())[-3:] == [0.25, 0.5, 1],
          got)
    got = events("compass", magnetic_x=30000, magnetic_y=12000)
    check("compass", len(got) >= 3 and all(
        any(abs(abs(v) - want) <= 1 for v in got.values())
        for want in (50, 20, 70)), got)
    got = events("light", light=5000)
    check("light sensor", any(4900 < v < 5100 for v in got.values()), got)
    near = events("proximity", proximity=1000)
    far = events("proximity", proximity=0)
    check("proximity sensor", near and far and near != far, (near, far))
    a.shell("for c in green blue; do echo 0 > /sys/class/leds/$c/brightness; "
            "done; echo 200 > /sys/class/leds/red/brightness")
    time.sleep(0.5)
    got = p.cmd("qom-get", path="/machine", property="led-color")
    check("notification light", got == 200 << 16, hex(got))
    a.shell("for s in /sys/class/sensors/*; do echo 0 > $s/enable; done")
    # The drivers get back what they started with
    put(acceleration_x=0, acceleration_y=0, rotation_x=0, rotation_y=0,
        rotation_z=0, magnetic_x=0, magnetic_y=24000, light=421)


def skipping(p, a):
    """Idle time is skipped; afterwards the clock loses its lead"""
    def clock():
        # Not time.time(), which WSL now and then sets back by a second
        return float(a.shell("cat /proc/uptime").split()[0]), time.monotonic()

    def limit(seconds):
        p.cmd("qom-set", path="/machine", property="skip-idle-seconds",
              value=seconds)

    a.shell("kill -STOP $(pidof recovery)")     # It draws all the time
    guest, host = clock()
    limit(600)
    a.shell("sleep 60")
    limit(0)
    guest2, host2 = clock()
    check("a sleep of a minute is skipped", guest2 - guest >= 60 and
          host2 - host < 30, (guest2 - guest, host2 - host))
    guest, host = clock()
    time.sleep(16)
    guest2, host2 = clock()
    a.shell("kill -CONT $(pidof recovery)")
    speed = (guest2 - guest) / (host2 - host)
    check("then the clock runs 1/16 slower", 0.92 < speed < 0.955, speed)


BLUE, DARK = (0, 144, 202), (27, 27, 27)

with tempfile.TemporaryDirectory() as tmp:
    subprocess.check_call(["bash", f"{HERE}/../firmware/pbl/build.sh",
                           f"{tmp}/pbl.elf"])
    disk = overlay(EMMC, f"{tmp}/emmc.qcow2")
    with open(TWRP, "rb") as f:
        twrp = f.read()
    with Phone(tmp, disk, pbl_args(f"{tmp}/pbl.elf"), snapshot=False,
               fmt="qcow2") as p:
        p.key("volumedown", True)
        n = p.wait("udc_start")
        p.key("volumedown", False)
        usbip.Fastboot(p.port).flash("recovery", twrp)
        check("Fastboot flashes TWRP", True)

        keys = "volumeup", "volumedown", "power"
        p.reset(*keys)
        p.wait("booting linux", start=n)
        for k in keys:
            p.key(k, False)
        a = usbip.twrp(p.port)
        ok = wait_screen(p, lambda px: share(px, BLUE) > 0.05 and
                         share(px, DARK) > 0.3, 30)
        # First the screen: TWRP turns it off after a minute
        before = shot(p, "start")
        if check("TWRP's screen", ok, share(before, DARK)):
            p.swipe(*SLIDER)
            time.sleep(3)
            after = shot(p, "menu")
            diff = sum(before[i] != after[i]
                       for i in range(0, len(before), 111)) * 111
            check("swiping opens the menu", diff > len(before) * 0.1, diff)
        check("ADB", a.banner.startswith("recovery::") and
              "wt88047" in a.banner, a.banner)
        got = a.shell("id")
        check("shell", got.startswith("uid=0(root)"), got)
        got = a.shell("dd if=/dev/block/bootdevice/by-name/recovery of=/tmp/r "
                      f"bs=1024 count={len(twrp) // 1024} && "
                      "sha256sum /tmp/r", 180)
        want = hashlib.sha256(twrp[:len(twrp) // 1024 * 1024]).hexdigest()
        check("recovery partition holds the file", want in got, got)
        now = int(a.shell("date +%s"))
        check("real-time clock", abs(now - time.time()) < 60,
              now - time.time())
        got = a.shell("cat /sys/class/power_supply/battery/capacity").strip()
        check("battery level", got == "80", got)
        surroundings(p, a)
        # Without this, Linux writes metadata sector by sector and ext4 hangs
        got = a.shell("mount -t debugfs none /sys/kernel/debug 2>/dev/null; "
                      "cat /sys/kernel/debug/mmc0/mmc0:0001/ext_csd").strip()
        check("eMMC: reliable writes of any length", len(got) == 1024 and
              int(got[2 * 166:2 * 167], 16) & 4, got[-200:])
        data = os.urandom(300000)
        a.push(data, "/tmp/x")
        got = a.shell("sha256sum /tmp/x")
        check("adb push", hashlib.sha256(data).hexdigest() in got, got)
        skipping(p, a)
        p.cmd("qom-set", path="/machine", property="battery-percent", value=64)
        before = shot(p, "saved")
        a.s.close()
        p.save("test")
        p.quit()
        p.start("-loadvm", "test")
        check("a saved phone shows the same picture",
              shot(p, "resumed") == before)
        a = usbip.twrp(p.port)
        got = a.shell("sha256sum /tmp/x")
        check("and goes on where it was",
              hashlib.sha256(data).hexdigest() in got, got)
        got = a.shell("cat /sys/class/power_supply/battery/capacity").strip()
        check("with the same battery level", got == "64", got)
        if SHOTS:
            print(a.shell("grep -n . /tmp/recovery.log | tail -40"))
        # Restart from software, without a power cycle in between
        n = len(p.console())
        a.open("shell:reboot bootloader")
        try:
            p.wait("udc_start", 60, start=n)
            f = usbip.Fastboot(p.port)
            got = f.cmd("getvar:product")[0]
            check("TWRP restarts into Fastboot", got, got)
            n = len(p.console())
            f.cmd("reboot")
            f.s.close()
            p.wait("booting linux", 60, start=n)
            check("Fastboot restarts the phone", True)
        except (TimeoutError, OSError, usbip.UsbError) as e:
            check("restart from software", False, e)
        p.quit()
sys.exit(bad != 0)

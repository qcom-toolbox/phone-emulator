"""Minimal USB/IP client, Fastboot and ADB hosts, needing no kernel driver.

Also attaches the emulated phone to the Linux kernel, for the real tools:
  sudo python3 usbip.py attach [port]
"""
import base64, glob, os, re, socket, struct, subprocess, sys, time

HDR = ">IIIII"


class UsbError(Exception):
    pass


class Usbip:
    def __init__(self, port, timeout=20):
        end = time.time() + timeout
        while True:
            try:
                self.s = socket.create_connection(("127.0.0.1", port), 10)
                self.s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
                self.s.sendall(struct.pack(">HHI32s", 0x111, 0x8003, 0, b"1-1"))
                code, status = struct.unpack(">2xHI", self.read(8))
                if code == 3 and status == 0:
                    break
                self.s.close()
            except OSError:
                pass
            if time.time() > end:
                raise UsbError("no device")
            time.sleep(0.2)
        dev = self.read(312)
        self.speed, self.vid, self.pid = struct.unpack(">IHH", dev[296:304])
        self.seq = 0

    def read(self, n):
        buf = b""
        while len(buf) < n:
            part = self.s.recv(n - len(buf))
            if not part:
                raise OSError("disconnected")
            buf += part
        return buf

    def urb(self, ep, inp, data=b"", length=0, setup=bytes(8)):
        self.seq += 1
        n = length if inp else len(data)
        self.s.sendall(struct.pack(HDR, 1, self.seq, 0x10002, inp, ep) +
                       struct.pack(">IIIII", 0, n, 0, 0, 0) + setup +
                       (b"" if inp else data))
        hdr = self.read(48)
        assert struct.unpack(">II", hdr[:8]) == (3, self.seq), hdr
        status, actual = struct.unpack(">iI", hdr[20:28])
        out = self.read(actual) if inp else b""
        if status:
            raise UsbError(status)
        return out

    def control(self, typ, req, value, index=0, length=0):
        inp = typ >> 7
        return self.urb(0, inp, length=length,
                        setup=struct.pack("<BBHHH", typ, req, value, index,
                                          length))

    def string(self, index):
        d = self.control(0x80, 6, 0x300 | index, 0x409, 255)
        return d[2:].decode("utf-16-le")


class Fastboot(Usbip):
    def __init__(self, port, timeout=20):
        super().__init__(port, timeout)
        self.control(0, 9, 1)

    def cmd(self, text, data=None):
        """Return (final word, info lines)."""
        self.urb(1, 0, text.encode())
        lines = []
        while True:
            r = self.urb(1, 1, length=256).decode(errors="replace")
            r = r.rstrip("\0")
            kind, rest = r[:4], r[4:]
            if kind == "INFO":
                lines.append(rest)
            elif kind == "DATA":
                assert int(rest, 16) == len(data)
                for i in range(0, len(data), 1 << 20):
                    self.urb(1, 0, data[i:i + (1 << 20)])
            elif kind == "OKAY":
                return rest, lines
            else:
                raise UsbError(r)

    def flash(self, part, data):
        self.cmd(f"download:{len(data):08x}", data)
        return self.cmd(f"flash:{part}")


class AdbKey:
    """An RSA key like the one adb keeps in ~/.android. Needs openssl."""

    def __init__(self, path):
        self.path = path
        if not os.path.exists(path):
            subprocess.check_call(["openssl", "genrsa", "-out", path, "2048"],
                                  stderr=subprocess.DEVNULL)

    def public(self):
        """The line for /data/misc/adb/adb_keys: Android's own layout"""
        out = subprocess.check_output(["openssl", "rsa", "-in", self.path,
                                       "-noout", "-modulus"], text=True,
                                      stderr=subprocess.DEVNULL)
        n = int(re.search("=([0-9A-F]+)", out)[1], 16)
        blob = struct.pack("<II", 64, -pow(n, -1, 1 << 32) % (1 << 32))
        blob += n.to_bytes(256, "little")
        blob += pow(2, 4096, n).to_bytes(256, "little")
        blob += struct.pack("<I", 65537)
        return base64.b64encode(blob) + b" test@emulator\n"

    def sign(self, token):
        return subprocess.run(["openssl", "pkeyutl", "-sign", "-inkey",
                               self.path, "-pkeyopt", "digest:sha1"],
                              input=token, stdout=subprocess.PIPE,
                              check=True).stdout


class Adb(Usbip):
    """Enough of ADB for shell commands and copying files to the device"""
    CHUNK = 256 * 1024

    def __init__(self, port, timeout=20, key=None):
        super().__init__(port, timeout)
        size = struct.unpack("<H", self.control(0x80, 6, 0x200, 0, 9)[2:4])[0]
        conf = self.control(0x80, 6, 0x200, 0, size)
        self.ep, self.interfaces = {}, conf[4]
        pos, ours = 0, False
        while pos < len(conf):
            d = conf[pos:pos + conf[pos]]
            if d[1] == 4:
                ours = tuple(d[5:8]) == (0xff, 0x42, 1)
            elif d[1] == 5 and ours:
                self.ep[d[2] >> 7] = d[2] & 15
            pos += d[0]
        if len(self.ep) != 2:
            raise UsbError("no ADB interface")
        self.control(0, 9, conf[5])
        self.next_id = 1
        self.send(b"CNXN", 0x01000001, self.CHUNK, b"host::\0")
        signed = False
        while True:
            cmd, kind, size, data = self.recv()
            if cmd == b"CNXN":
                self.CHUNK = min(self.CHUNK, size)
                self.banner = data.rstrip(b"\0").decode()
                break
            if cmd == b"AUTH":
                if not key or kind != 1 or signed:
                    raise UsbError("the device wants authorization")
                self.send(b"AUTH", 2, 0, key.sign(data))
                signed = True

    def send(self, cmd, a, b, data=b""):
        magic = struct.unpack("<I", cmd)[0] ^ 0xffffffff
        self.urb(self.ep[0], 0, cmd + struct.pack(
            "<5I", a, b, len(data), sum(data) & 0xffffffff, magic))
        if data:
            self.urb(self.ep[0], 0, data)

    def recv(self):
        hdr = self.urb(self.ep[1], 1, length=24)
        a, b, size = struct.unpack("<3I", hdr[4:16])
        data = b""
        while len(data) < size:
            data += self.urb(self.ep[1], 1, length=size - len(data))
        return hdr[:4], a, b, data

    def open(self, service):
        local, self.next_id = self.next_id, self.next_id + 1
        self.send(b"OPEN", local, 0, service.encode() + b"\0")
        while True:
            cmd, a, b, _ = self.recv()
            if b == local:
                if cmd != b"OKAY":
                    raise UsbError(f"{service} refused")
                return local, a

    def shell(self, command, timeout=60):
        """Returns what the command prints"""
        self.s.settimeout(timeout)
        local, remote = self.open("shell:" + command)
        out = b""
        while True:
            cmd, _, b, data = self.recv()
            if b != local:
                continue
            if cmd == b"WRTE":
                out += data
                self.send(b"OKAY", local, remote)
            elif cmd == b"CLSE":
                self.send(b"CLSE", local, remote)
                return out.decode(errors="replace").replace("\r", "")

    def push(self, data, path):
        """Copy bytes to a file"""
        self.s.settimeout(120)
        local, remote = self.open("sync:")
        dest = f"{path},33188".encode()
        out = b"SEND" + struct.pack("<I", len(dest)) + dest
        parts = [out]
        for i in range(0, len(data), 65536):
            part = data[i:i + 65536]
            parts += [b"DATA" + struct.pack("<I", len(part)), part]
        parts.append(b"DONE" + struct.pack("<I", int(time.time())))
        stream = b"".join(parts)
        for i in range(0, len(stream), self.CHUNK):
            self.send(b"WRTE", local, remote, stream[i:i + self.CHUNK])
            while True:
                cmd, _, b, reply = self.recv()
                if cmd == b"OKAY" and b == local:
                    break
        reply = b""
        while len(reply) < 8:
            cmd, _, b, part = self.recv()
            if cmd == b"WRTE" and b == local:
                reply += part
                self.send(b"OKAY", local, remote)
        self.send(b"CLSE", local, remote)
        if reply[:4] != b"OKAY":
            raise UsbError(f"push: {reply!r}")


# For TWRP's shell: what "USB debugging" in Android's settings and "Always
# allow from this computer" change, for the public key in /tmp/adb_keys
ENABLE_ADB = """
mount | grep -q " /data " || mount /data
P=/data/property/persist.sys.usb.config
mkdir -p /data/property /data/misc/adb
chmod 700 /data/property
chown system:misc /data/misc; chmod 1771 /data/misc
printf mtp,adb > $P; chmod 600 $P
cp /tmp/adb_keys /data/misc/adb/adb_keys
chown system:shell /data/misc/adb /data/misc/adb/adb_keys
chmod 640 /data/misc/adb/adb_keys
chcon u:object_r:property_data_file:s0 /data/property $P
chcon u:object_r:system_data_file:s0 /data/misc
chcon u:object_r:adb_keys_file:s0 /data/misc/adb /data/misc/adb/adb_keys
sync; grep -q adb $P && [ -s /data/misc/adb/adb_keys ] && echo enabled
"""


def twrp(port, secs=300):
    """ADB to TWRP, once it shows its first page.

    It then adds MTP to its USB functions, which cuts off anyone already
    connected, so wait until the phone offers that too.
    """
    end = time.time() + secs
    while True:
        try:
            a = Adb(port, 5)
            if a.interfaces > 1 and "Set page: 'system_readonly'" in a.shell(
                    "cat /tmp/recovery.log"):
                return a
            a.s.close()
        except (OSError, UsbError):
            pass
        if time.time() > end:
            raise TimeoutError("TWRP did not start")
        time.sleep(3)


def attach(port):
    """Hand a connection over to the vhci-hcd driver. Needs root."""
    dev = Usbip(port)
    vhci = glob.glob("/sys/devices/platform/vhci_hcd.0")[0]
    with open(f"{vhci}/status") as f:
        for line in f.readlines()[1:]:
            hub, num, status = line.split()[:3]
            if hub == "hs" and int(status) == 4:
                break
        else:
            raise SystemExit("no free port")
    dev.s.settimeout(None)
    with open(f"{vhci}/attach", "w") as f:
        f.write(f"{int(num)} {dev.s.fileno()} {0x10002} {dev.speed}")
    print(f"attached {dev.vid:04x}:{dev.pid:04x} on port {int(num)}")


if __name__ == "__main__":
    if sys.argv[1:2] != ["attach"]:
        raise SystemExit(__doc__)
    attach(int(sys.argv[2]) if len(sys.argv) > 2 else 3240)

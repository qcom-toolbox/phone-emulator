"""The computer at the other end of the phone's USB cable.

Adb and fastboot reach the phone over the network of this computer, which
needs no driver on Windows or Linux:
  adb connect 127.0.0.1:8917
  fastboot -s tcp:127.0.0.1:8918 ...
Both speak the protocols of the original tools; this passes them on to the
USB endpoints of the phone, whose software does not notice a difference.
"""
import itertools, queue, socket, struct, threading, time

ADB, FASTBOOT = (0xff, 0x42, 1), (0xff, 0x42, 3)    # USB interfaces
BIGGEST = 1 << 20           # Of one USB transfer, and of ADB's messages
LONGEST = 1 << 30           # More than the phone's memory can take


def read(s, n):
    buf = bytearray()
    while len(buf) < n:
        part = s.recv(min(n - len(buf), 1 << 20))
        if not part:
            raise OSError("disconnected")
        buf += part
    return bytes(buf)


class Device:
    """A phone on a USB/IP connection, for several threads"""

    def __init__(self, port):
        self.numbers = itertools.count(1)
        # Answers must be taken while a long message is still being sent
        self.lock, self.sending = threading.Lock(), threading.Lock()
        self.waiting, self.gone = {}, False
        self.s = socket.create_connection(("127.0.0.1", port), 5)
        try:
            self.s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            self.s.sendall(struct.pack(">HHI32s", 0x111, 0x8003, 0, b"1-1"))
            if struct.unpack(">2xHI", read(self.s, 8)) != (3, 0):
                raise OSError("the phone's USB is off")
            read(self.s, 312)
            self.s.settimeout(None)
        except OSError:
            self.s.close()
            raise
        threading.Thread(target=self.receive, daemon=True).start()

    def receive(self):
        try:
            while True:
                head = read(self.s, 48)
                number, status, size = struct.unpack(">4xI12xiI20x", head)
                with self.lock:
                    into, answer = self.waiting.pop(number)
                answer.put((status, read(self.s, size) if into else b""))
        except (OSError, KeyError):
            self.close()

    def close(self):
        with self.lock:
            self.gone = True
            left, self.waiting = self.waiting, {}
        for _, answer in left.values():
            answer.put((-1, b""))
        try:
            self.s.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass
        self.s.close()

    def urb(self, ep, into, data=b"", size=0, setup=bytes(8), secs=None):
        """One transfer; into is 1 from the phone to the computer"""
        answer = queue.SimpleQueue()
        with self.lock:
            if self.gone:
                raise OSError("disconnected")
            number = next(self.numbers)
            self.waiting[number] = into, answer
        with self.sending:
            self.s.sendall(struct.pack(
                ">10I", 1, number, 0x10002, into, ep, 0,
                size if into else len(data), 0, 0, 0) + setup + data)
        try:
            status, got = answer.get(timeout=secs)
        except queue.Empty:
            self.close()
            raise OSError("the phone does not answer") from None
        if status:
            raise OSError(f"USB error {status}")
        return got

    def control(self, kind, request, value, size=0):
        return self.urb(0, kind >> 7, size=size, secs=10, setup=struct.pack(
            "<BBHHH", kind, request, value, 0, size))

    def configure(self):
        """Like any computer; returns the endpoints of each interface"""
        size = struct.unpack("<2xH", self.control(0x80, 6, 0x200, 9)[:4])[0]
        conf = self.control(0x80, 6, 0x200, size)
        found, ends, pos = {}, {}, 0
        while pos + 2 <= len(conf) and conf[pos]:
            d = conf[pos:pos + conf[pos]]
            if d[1] == 4:
                ends = found.setdefault(tuple(d[5:8]), {})
            elif d[1] == 5:
                ends[d[2] >> 7] = d[2] & 15
            pos += d[0]
        self.control(0, 9, conf[5])
        return found


class Link:
    """Stays connected while the phone runs, and serves adb and fastboot"""

    def __init__(self, phone, replug, adb_port, fastboot_port):
        """phone() gives the USB/IP port or None, replug() moves the cable"""
        self.phone, self.replug = phone, replug
        self.ports = {"adb": adb_port, "fastboot": fastboot_port}
        self.on, self.mode, self.device = True, None, None
        self.held = threading.Lock()        # Taken while it must stay away
        self.ends, self.client, self.fresh = {}, None, False
        self.asked = None           # When to give up waiting and replug
        self.problem = None
        for name, serve in ("adb", self.adb), ("fastboot", self.fastboot):
            try:
                s = socket.create_server(("127.0.0.1", self.ports[name]))
            except OSError as e:
                self.problem = f"Port {self.ports[name]}: {e.strerror}"
                continue
            threading.Thread(target=self.listen, args=(s, name, serve),
                             daemon=True).start()
        threading.Thread(target=self.run, daemon=True).start()

    def expect(self, secs=6):
        """Android looks at the cable when it is plugged in, not later"""
        self.asked = time.time() + secs

    def drop(self):
        device = self.device
        if device:
            device.close()

    def run(self):
        while True:
            port = self.on and self.phone()
            if port:
                with self.held:
                    try:
                        self.device = Device(port)
                        found = self.device.configure()
                    except (OSError, IndexError, struct.error):
                        self.drop()
                        self.device = None
            if self.device:
                self.asked = None
                self.session(self.device, found)
                self.device = self.mode = None
            elif port and self.asked and time.time() > self.asked:
                self.asked = None
                self.replug()
            time.sleep(0.3)

    def session(self, device, found):
        try:
            if ADB in found and len(found[ADB]) == 2:
                self.ends, self.mode = found[ADB], "adb"
                while True:
                    self.from_phone(device)
            if FASTBOOT in found and len(found[FASTBOOT]) == 2:
                self.ends, self.mode = found[FASTBOOT], "fastboot"
            else:
                self.mode = "other"         # Without USB debugging
            while not device.gone and self.on:
                time.sleep(0.2)
        except OSError:
            pass
        device.close()
        client = self.client
        if client:
            self.hang_up(client)

    @staticmethod
    def hang_up(client):
        try:
            client.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass

    def listen(self, server, mode, serve):
        while True:
            client, _ = server.accept()
            threading.Thread(target=self.welcome, args=(client, mode, serve),
                             daemon=True).start()

    def welcome(self, client, mode, serve):
        with client:
            device = self.device
            if self.mode != mode or not device or self.client:
                return
            self.client, self.fresh = client, True
            try:
                client.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
                serve(client, device)
            except OSError:
                pass
            finally:
                self.client = None

    # ADB: messages of 24 bytes and what belongs to them, both ways at once

    @staticmethod
    def size(head):
        command, size, _, magic = struct.unpack("<I8x3I", head)
        if command ^ magic != 0xffffffff or size > BIGGEST:
            raise OSError("not ADB")
        return size

    def adb(self, client, device):
        while True:
            head = read(client, 24)
            data = read(client, self.size(head))
            device.urb(self.ends[0], 0, head)
            if data:
                device.urb(self.ends[0], 0, data)

    def from_phone(self, device):
        head = device.urb(self.ends[1], 1, size=24)
        if len(head) != 24:
            return
        left, data = self.size(head), b""
        while len(data) < left:
            data += device.urb(self.ends[1], 1, size=left - len(data))
        client = self.client
        if self.fresh and head[:4] not in (b"CNXN", b"AUTH", b"STLS"):
            return                  # Left over from the one before
        self.fresh = False
        if client:
            try:
                client.sendall(head + data)
            except OSError:
                pass                # Its own thread notices as well

    # Fastboot: over TCP each message has its length in front of it

    def fastboot(self, client, device):
        def message(data):
            client.sendall(struct.pack(">Q", len(data)) + data)

        hello = read(client, 4)
        if hello[:2] != b"FB" or not hello[2:].isdigit():
            return
        client.sendall(b"FB01")
        while True:
            size = struct.unpack(">Q", read(client, 8))[0]
            if size > 4096:
                return
            device.urb(self.ends[0], 0, read(client, size))
            while True:
                answer = device.urb(self.ends[1], 1, size=256)
                message(answer)
                if answer[:4] in (b"OKAY", b"FAIL"):
                    break
                if answer[:4] == b"DATA":
                    left = int(answer[4:12], 16)
                    while left:
                        size = struct.unpack(">Q", read(client, 8))[0]
                        if size > min(left, LONGEST):
                            return
                        left -= size
                        while size:
                            part = read(client, min(size, BIGGEST))
                            device.urb(self.ends[0], 0, part)
                            size -= len(part)

    def command(self, text):
        """One Fastboot command from the app itself; False if it cannot"""
        device = self.device
        if self.mode != "fastboot" or not device or self.client:
            return False
        try:
            device.urb(self.ends[0], 0, text.encode(), secs=5)
            return device.urb(self.ends[1], 1, size=256, secs=5)[:4] == b"OKAY"
        except OSError:
            return False

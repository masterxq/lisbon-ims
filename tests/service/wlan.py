#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""lisbon-wlan against a simulated modem, tunnel service and far end.

wlan.py PROGRAM SHIM.SO [CASE ...]
"""
import os
import pwd
import select
import shutil
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import time

PROGRAM, SHIM = (os.path.abspath(p) for p in sys.argv[1:3])
CASES, checks, failures = [], 0, []


def case(f):
    CASES.append(f)
    return f


def check(what, good, extra=""):
    global checks
    checks += 1
    if not good:
        failures.append(what)
        print(f"FAIL {current}: {what} {extra}")
    return good


def packet(n, size=33):
    return struct.pack(">BBHII", 0x80, 104, n & 0xffff, 160 * n, 7) + bytes(size)


class Port:
    """A device of the modem: who opens it gets a connection."""

    def __init__(self, path):
        self.listener = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
        self.listener.bind(path)
        self.listener.listen(4)
        self.sock = None

    def accept(self, timeout=5):
        self.listener.settimeout(timeout)
        self.sock, _ = self.listener.accept()
        self.sock.send(b"y")

    def read(self, timeout=1.0):
        return self.sock.recv(4096) if select.select([self.sock], [], [], timeout)[0] else None

    def all(self, seconds=0.2):
        out, end = [], time.monotonic() + seconds
        while (left := end - time.monotonic()) > 0:
            b = self.read(left)
            if b:
                out.append(b)
        return out


class Phone:
    def __init__(self, tunnel=True, state=10):
        self.dir = tempfile.mkdtemp(prefix="lisbon-wlan-")
        for d in "dev", "run", "tunnel":
            os.mkdir(f"{self.dir}/{d}")
        self.imsa, self.woa, self.state = (Port(f"{self.dir}/dev/{n}") for n in ("imsa", "woa", "state"))
        self.log = open(f"{self.dir}/log", "w+")
        self.boot, self.process, self.tunnel, self.offered = 1, None, None, None
        if tunnel:
            self.offer()
        self.start(state)
        if tunnel:
            self.connect()

    def offer(self):
        path = f"{self.dir}/tunnel/sim1"
        if self.offered:
            self.offered.close()
        self.offered = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
        if os.path.exists(path):
            os.unlink(path)
        self.offered.bind(path + ".new")
        self.offered.listen(4)
        os.rename(path + ".new", path)

    def connect(self):
        self.offered.settimeout(5)
        self.tunnel, _ = self.offered.accept()
        self.tunnel.settimeout(2)
        check("greets", self.tunnel.recv(1000) == b"imsd-tunnel 1 hello 1 0\n")
        self.tunnel_is("down")

    def tunnel_is(self, state, **keys):
        self.tunnel.send((f"imsd-tunnel 1 tunnel 1 77\nstate={state}\n" + "".join(f"{k}={v}\n" for k, v in keys.items())).encode())

    def start(self, state=10):
        me = pwd.getpwuid(os.getuid()).pw_name
        d = self.dir
        self.process = subprocess.Popen(
            [PROGRAM, "--imsa", f"{d}/dev/imsa", "--woa", f"{d}/dev/woa", "--state", f"{d}/dev/state", "--tunnels", f"{d}/tunnel",
             "--run", f"{d}/run", "--peer", me], env=dict(os.environ, LD_PRELOAD=SHIM, MODEM_DIR=f"{d}/dev"), stderr=self.log)
        self.state.accept()
        self.modem(state)
        self.woa.accept()
        self.imsa.accept()          # the last one is the port the shim watches

    def modem(self, kind):
        self.state.sock.send(struct.pack("<qqii32s", 1700000000 + self.boot, 5, 0, kind, b"----"))

    def text(self):
        self.log.flush()
        return open(self.log.name).read()

    def filter(self, kind, tid, local, remote, tail=b""):
        v6 = ":" in local[0]
        a = [socket.inet_pton(socket.AF_INET6 if v6 else socket.AF_INET, x[0]).ljust(16, b"\0") for x in (local, remote)]
        self.imsa.sock.send(bytes([kind, 0, 0, 0]) + struct.pack("<IIBB", tid, 7, 0, 1 + v6) + a[0] + a[1] +
                            struct.pack("<HHBBI", local[1], remote[1], 40, 5, 0) + tail)

    def says(self, *lines):
        self.woa.sock.send(b"".join(x.encode() + b"\0" for x in lines))

    def stop(self, how=signal.SIGTERM):
        self.process.send_signal(how)
        return self.process.wait(5)

    def __enter__(self):
        return self

    def __exit__(self, kind, value, trace):
        try:
            if self.process.poll() is None:
                check("ends in order", self.stop() == 0)
            elif kind:
                print("ended with", self.process.returncode)
            text = self.text()
            check("nothing private in the log", not [x for x in ("127.0.0", "::1", "192.0.2") if x in text], text)
            check("no complaint", "Sanitizer" not in text and "runtime error" not in text, text)
            if kind or os.environ.get("KEEP"):
                print(text)
        finally:
            shutil.rmtree(self.dir, ignore_errors=True)


def far(address="127.0.0.1"):
    s = socket.socket(socket.AF_INET6 if ":" in address else socket.AF_INET, socket.SOCK_DGRAM)
    s.bind((address, 0))
    s.settimeout(1)
    return s


def free(address="127.0.0.1"):
    s = far(address)
    port = s.getsockname()[1]
    s.close()
    return address, port


@case
def voice():
    """Both ways, IPv4 and IPv6; start, change and end of a filter."""
    with Phone() as p:
        check("the host is there", p.imsa.read() == b"\x08\0\0\0")
        for tid, address in enumerate(("127.0.0.1", "::1")):
            f, here = far(address), free(address)
            f.setsockopt(*((socket.IPPROTO_IPV6, socket.IPV6_RECVTCLASS) if tid else (socket.IPPROTO_IP, socket.IP_RECVTOS)), 1)
            there = f.getsockname()[:2]
            p.filter(1, tid, here, there)
            check("started", p.imsa.read() == struct.pack("<III", 2, tid, tid))
            for n in range(5):
                p.filter(0x80, tid, here, there, struct.pack("<I", 45) + packet(n))
                data, more, _, source = f.recvmsg(2000, 100)
                check("arrives as it was", data == packet(n) and source[:2] == here)
                check("marked", more and more[0][2][0] == 40 << 2, more)
                f.sendto(packet(n + 100), here)
                check("and back", p.imsa.read() == struct.pack("<III", 0x81, tid, 45) + packet(n + 100))
            # not RTP, too large
            f.sendto(b"hello, I am no packet of this kind", here)
            f.sendto(packet(1, 1200), here)
            f.sendto(packet(2), here)
            check("only what can be voice", p.imsa.read() == struct.pack("<III", 0x81, tid, 45) + packet(2))
            # the other side moves
            g = far(address)
            p.filter(5, tid, here, g.getsockname()[:2])
            check("changed", p.imsa.read() == struct.pack("<III", 6, tid, tid))
            p.filter(0x80, tid, here, g.getsockname()[:2], struct.pack("<I", 45) + packet(9))
            check("goes to the new one", g.recv(2000) == packet(9))
            p.imsa.sock.send(struct.pack("<III", 4, tid, tid))
            check("ended", p.imsa.read() == struct.pack("<III", 3, tid, tid))
            f.sendto(packet(3), here)
            check("nothing after that", not p.imsa.all(0.1))
        check("counted", "flow 0: 6 packets sent, 0 not, 6 received, 2 from elsewhere" in p.text(), p.text())


@case
def stranger():
    """A packet from another address goes nowhere."""
    with Phone() as p:
        p.imsa.read()
        f, here, other = far(), free(), far("127.0.0.2")
        p.filter(1, 3, here, f.getsockname())
        p.imsa.read()
        other.sendto(packet(1), here)
        check("not taken", not p.imsa.all(0.1))


@case
def address_missing():
    """No tunnel: the packets go nowhere, and once the address is there they go."""
    with Phone() as p:
        p.imsa.read()
        f, here = far(), free()
        taken = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        taken.bind(here)                        # stands for an address that cannot be used yet
        p.filter(1, 0, here, f.getsockname())
        check("answered all the same", p.imsa.read() == struct.pack("<III", 2, 0, 0))
        p.filter(0x80, 0, here, f.getsockname(), struct.pack("<I", 45) + packet(1))
        f.settimeout(0.2)
        try:
            f.recv(2000)
            check("goes nowhere", False)
        except TimeoutError:
            pass
        taken.close()
        time.sleep(1)
        p.filter(0x80, 0, here, f.getsockname(), struct.pack("<I", 45) + packet(2))
        check("goes now", f.recv(2000) == packet(2))


def device(name, *addresses):
    for args in (["link", "add", name, "type", "dummy"], *(["address", "add", a, "dev", name, *(["nodad"] if ":" in a else [])] for a in addresses), ["link", "set", name, "up"]):
        subprocess.run(["ip", *args], check=True)


@case
def tunnel_lost():
    """The tunnel goes away in a call: nothing of the voice goes over the WLAN. It goes on in a new tunnel with the same address."""
    if "WLAN_TEST_NET" not in os.environ:       # a network of its own
        command = ["unshare", "-rn", sys.executable, "-B", os.path.abspath(__file__), PROGRAM, SHIM, "tunnel_lost"]
        if subprocess.run(["unshare", "-rn", "true"], stderr=subprocess.DEVNULL).returncode:
            print("tunnel_lost: skipped, needs a network namespace")
            return
        check("in its own network", not subprocess.run(command, env=dict(os.environ, WLAN_TEST_NET="1")).returncode)
        return
    device("wlan9", "192.0.2.2/24", "2001:db8:1::2/64")
    for v, gateway in ("-4", "192.0.2.1"), ("-6", "2001:db8:1::1"):
        subprocess.run(["ip", "neigh", "add", gateway, "lladdr", "02:00:00:00:00:01", "dev", "wlan9"], check=True)
        subprocess.run(["ip", v, "route", "add", "default", "via", gateway, "dev", "wlan9"], check=True)
    for here, there in (("10.77.0.2", 40000), ("10.78.0.1", 40002)), (("2001:db8:5::2", 40000), ("2001:db8:6::1", 40002)):
        v6 = ":" in here[0]

        def tunnel():
            device("ims-wlan9", here[0] + ("/128" if v6 else "/32"))
            subprocess.run(["ip", "-6" if v6 else "-4", "route", "add", there[0], "dev", "ims-wlan9"], check=True)
            subprocess.run(["ip", "neigh", "add", there[0], "lladdr", "02:00:00:00:00:02", "dev", "ims-wlan9"], check=True)
            return sniffer("ims-wlan9")

        def send(numbers):
            for n in numbers:
                p.filter(0x80, 0, here, there, struct.pack("<I", 45) + packet(n))
                time.sleep(0.02)

        def sniffer(name):
            s = socket.socket(socket.AF_PACKET, socket.SOCK_RAW, socket.htons(3))
            s.bind((name, 0))
            return s

        def seen(s):
            out = []
            while select.select([s], [], [], 0.1)[0]:
                data = s.recv(4096)
                out += [n for n in range(40) if packet(n) in data]
            return out

        with Phone() as p:
            p.imsa.read()
            air, inside = sniffer("wlan9"), tunnel()
            p.filter(1, 0, here, there)
            p.imsa.read()
            send(range(5))
            check("through the tunnel", seen(inside) == list(range(5)))
            subprocess.run(["ip", "link", "del", "ims-wlan9"], check=True)
            send(range(5, 15))
            check("nothing in the clear", not seen(air), here[0])
            time.sleep(1)
            inside = tunnel()
            time.sleep(2)           # the kernel takes up to a second to report a new device
            send(range(20, 25))
            got = seen(inside)
            check("goes on in the new one", got == list(range(20, 25)), got)
            check("nothing in the clear at all", not seen(air))
            subprocess.run(["ip", "link", "del", "ims-wlan9"], check=True)


@case
def crowd():
    """Many at once: the modem gets a few at a time, and what is late not at all."""
    with Phone() as p:
        p.imsa.read()
        f, here = far(), free()
        p.filter(1, 0, here, f.getsockname())
        p.imsa.read()
        for n in range(20):
            f.sendto(packet(n), here)
        times, got = [], []
        while (b := p.imsa.read(0.3)):
            times.append(time.monotonic())
            got.append(b[12:])
        check("all, in order", got == [packet(n) for n in range(20)], len(got))
        check("not too much at once", all(times[i + 4] - times[i] > 0.008 for i in range(len(times) - 4)))
        # the port is full for a while
        open(f"{p.dir}/dev/full", "w").close()
        for n in range(100, 110):               # the device counts only large ones as full
            f.sendto(packet(n, 80), here)
            time.sleep(0.03)
        os.unlink(f"{p.dir}/dev/full")
        got = [struct.unpack_from(">H", b, 14)[0] for b in p.imsa.all(0.3)]
        check("the latest ones only", got and got[-1] == 109 and got[0] > 100 and got == sorted(got), got)


@case
def answers_stay():
    """The port is full, and packets come all the time: they go, an answer the modem waits for does not."""
    with Phone() as p:
        p.imsa.read()
        f, here = far(), free()
        p.filter(1, 0, here, f.getsockname())
        p.imsa.read()
        open(f"{p.dir}/dev/full", "w").close()
        for n in range(3):
            f.sendto(packet(n, 80), here)
        time.sleep(0.05)
        p.filter(5, 0, here, f.getsockname())
        time.sleep(0.05)
        for n in range(3, 60):
            f.sendto(packet(n, 80), here)
            time.sleep(0.001)
        os.unlink(f"{p.dir}/dev/full")
        got = p.imsa.all(0.5)
        numbers = [struct.unpack_from(">H", b, 14)[0] for b in got if b[0] == 0x81]
        check("the answer", struct.pack("<III", 6, 0, 0) in got, len(got))
        check("the latest packets, in order", len(numbers) > 20 and numbers[-1] == 59 and numbers == sorted(numbers), numbers)


@case
def minute():
    """A call of some seconds with all its packets, two streams at once; nothing is lost, and nearly no time passes."""
    with Phone() as p:
        p.imsa.read()
        f, here = far(), free()
        p.filter(1, 0, here, f.getsockname())
        p.imsa.read()
        up, down, most, start = 0, 0, 0, time.monotonic()
        for n in range(150):
            p.filter(0x80, 0, here, f.getsockname(), struct.pack("<I", 45) + packet(n))
            t = time.monotonic()
            up += f.recv(2000) == packet(n)
            f.sendto(packet(n), here)
            down += p.imsa.read()[12:] == packet(n)
            most = max(most, time.monotonic() - t)
            time.sleep(max(0, start + 0.02 * n - time.monotonic()))
        check("all of them", up == down == 150, (up, down))
        check("at once", most < 0.05, most)


@case
def modem_restarts():
    with Phone() as p:
        p.imsa.read()
        f, here = far(), free()
        p.filter(1, 0, here, f.getsockname())
        p.imsa.read()
        p.woa.all(0.1)
        # voice alone starts afresh
        p.imsa.sock.send(b"\x07\0\0\0")
        check("there again", p.imsa.read() == b"\x08\0\0\0")
        check("the port is free", socket.socket(socket.AF_INET, socket.SOCK_DGRAM).bind(here) is None)
        p.says('woattach=0,"ims",1,"ccmni3",1,0,0,0')
        check("ordered", p.tunnel.recv(1000) == b"imsd-tunnel 1 request 1 0\nwant=yes\n")
        p.modem(12)
        check("given back", p.tunnel.recv(1000) == b"imsd-tunnel 1 request 1 0\nwant=no\n")
        p.boot += 1
        p.modem(10)
        check("there again", p.imsa.read() == b"\x08\0\0\0")
        check("and tunnels", p.woa.read() == b"wostatusget=1\0")


@case
def not_yet():
    """Started before the modem and before the tunnel service: neither hears anything until both are there."""
    with Phone(tunnel=False, state=12) as p:
        check("silent", not p.imsa.all(0.2) and not p.woa.all(0.1))
        p.modem(10)
        check("the host is there", p.imsa.read() == b"\x08\0\0\0")
        p.says("wostatusget=0")
        check("but no tunnels", not p.woa.all(0.2))
        p.says('woattach=0,"ims",1,"ccmni3",1,0,0,0')
        check("refused at once", p.woa.read() == b'+woattach:0,"ims",1,1,0,-1\0')
        p.offer()
        p.connect()
        check("now", p.woa.read() == b"wostatusget=1\0")
        p.says("wostatusget=0")
        check("answered", p.woa.read() == b"wostatusget:0,0\0")
        # and with another one after it has ended
        p.tunnel.close()
        p.offer()
        p.connect()
        check("the modem knows it", not p.woa.all(0.1))


@case
def dies():
    """Killed with a call and a tunnel: the next one tells the modem that the tunnel is over, and the voice goes on."""
    with Phone() as p:
        p.imsa.read()
        p.woa.all(0.1)
        f, here = far(), free()
        p.filter(1, 0, here, f.getsockname())
        p.imsa.read()
        p.says('wohol=0,"ims",2,"ccmni3",1,0,0,0,"192.0.2.7",""')
        check("ordered", b"address=192.0.2.7\n" in p.tunnel.recv(1000))
        p.tunnel_is("up", address="192.0.2.7", mtu=1300)
        check("stands", p.woa.read() == b'+wohol:0,"ims",2,0,"","192.0.2.7","",0,1300,0\0')
        time.sleep(0.05)
        p.stop(signal.SIGKILL)
        p.start()
        p.connect()
        check("there again", p.imsa.read() == b"\x08\0\0\0")
        lines = b"".join(p.woa.all(0.2)).split(b"\0")
        check("the tunnel is over", b'+wodisconnect:0,"ims",2,0,0' in lines and b"wostatusget=1" in lines, lines)
        p.filter(0x80, 0, here, f.getsockname(), struct.pack("<I", 45) + packet(4))
        check("the voice goes on", f.recv(2000) == packet(4))
        # an orderly end says so itself
        p.says('woattach=0,"ims",1,"ccmni3",1,0,0,0')
        p.tunnel.recv(1000)
        p.stop()
        check("refused at the end", p.woa.read() == b'+woattach:0,"ims",1,1,0,-1\0')
        p.boot += 1
        p.start()
        p.connect()
        check("nothing old for a new modem", p.woa.all(0.2) == [b"wostatusget=1\0"])


@case
def quiet():
    """Nothing to do: it does nothing."""
    with Phone() as p:
        time.sleep(0.3)
        stat = lambda: [int(x.split()[1]) for x in open(f"/proc/{p.process.pid}/status") if "ctxt" in x]
        a = stat()
        time.sleep(2)
        check("does not wake", stat() == a, (a, stat()))


def main():
    global current
    names = sys.argv[3:]
    for f in CASES:
        if names and f.__name__ not in names:
            continue
        current, t = f.__name__, time.monotonic()
        try:
            f()
        except Exception as e:
            check("no exception", False, repr(e))
        print(f"{current}: {time.monotonic() - t:.1f} s")
    print(f"{checks} checks, {len(failures)} failures")
    return bool(failures)


if __name__ == "__main__":
    sys.exit(main())

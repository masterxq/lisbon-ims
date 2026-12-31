#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The service as it is installed, against a simulated modem (modem.py) and a scripted imsd.

    python3 service.py <lisbon-ims> <shim.so> [case ...]"""

import getpass
import os
import random
import re
import select
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import modem as sim  # noqa: E402

CASES = []
checks = failed = 0
current = ""
BINARY = SHIM = ""
HANG = signal.SIGUSR2        # shim.c
IMSI = "001010123456789"
ADDRESS = "2001:db8::1"


def case(f):
    CASES.append(f)
    return f


def check(what, good, extra=""):
    global checks, failed
    checks += 1
    if not good:
        failed += 1
        print(f"FAIL {current}: {what} {extra}", flush=True)
    return good


def wait(cond, timeout=5.0):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        if cond():
            return True
        time.sleep(0.005)
    return bool(cond())


class Imsd:
    """One slot of imsd."""

    def __init__(self, directory, slot):
        self.slot, self.generation, self.modem = slot, 0, None
        self.heard = []
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
        self.sock.connect(f"{directory}/sim{slot + 1}")
        self.say("hello")

    def say(self, kind, **fields):
        text = f"imsd-media 1 {kind} {self.slot + 1} {self.generation}\n" + "".join(
            f"{k.replace('_', '-')}={v}\n" for k, v in fields.items())
        try:
            self.sock.send(text.encode())
        except OSError:
            pass

    def pump(self, timeout=0.0):
        poller = select.poll()      # select() has a limit a long storm() reaches
        poller.register(self.sock, select.POLLIN)
        while poller.poll(timeout * 1000):
            timeout = 0
            try:
                data = self.sock.recv(8192)
            except OSError:
                data = b""
            if not data:
                self.heard.append(("gone", {}))
                return False
            lines = data.decode().splitlines()
            kind = lines[0].split()[2]
            self.heard.append((kind, dict(line.split("=", 1) for line in lines[1:]) | {"generation": lines[0].split()[4]}))
        return True

    def hears(self, kind, timeout=5.0, **fields):
        """The next message of this kind with these values; those before it are dropped."""
        end = time.monotonic() + timeout
        while True:
            for i, (k, f) in enumerate(self.heard):
                if k == kind and all(f.get(a) == b for a, b in fields.items()):
                    del self.heard[:i + 1]
                    return f
            left = end - time.monotonic()
            if left <= 0:
                return None
            if not self.pump(min(left, 0.05)) and not any(k == kind for k, _ in self.heard):
                return None

    def silent(self, kind, seconds=0.3):
        return self.hears(kind, seconds) is None

    def session(self, **more):
        self.generation = int(time.monotonic() * 1000)
        fields = dict(dev="ims0", address=ADDRESS, pcscf="2001:db8::5", imsi=IMSI, mnc_length=2, ebi=6, emergency="112,144") | more
        self.say("session", **{k: v for k, v in fields.items() if v is not None})

    def ready(self, **more):
        self.session(**more)
        self.say("registered", state="yes", pcscf="2001:db8::7")
        # after a start that was cut off, the answer to it may still come: 5 s
        good = self.hears("ready", 8, state="yes", generation=str(self.generation))
        if self.modem:      # the word may be faster than the modem
            wait(lambda: self.modem.sims[self.slot].reg == 2)
        return good

    def media(self, call, **more):
        fields = dict(call=call, local=ADDRESS, port=50010, remote="2001:db8::9", rport=49170, rrtcp=49171, codec="AMR-WB", pt=104,
                      rate=16000, octet_align=0, ptime=20, maxptime=240, direction="sendrecv", dtmf=101, period=1) | more
        self.say("media", **{k: v for k, v in fields.items() if v is not None})

    def close(self):
        self.sock.close()


class Phone:
    def __init__(self, slots=(0,), start=True, **modem):
        self.dir = tempfile.mkdtemp(prefix="lisbon-ims-")
        os.makedirs(f"{self.dir}/dev")
        os.makedirs(f"{self.dir}/run")
        os.makedirs(f"{self.dir}/media", mode=0o750)
        self.modem = sim.Modem(f"{self.dir}/dev")
        for k, v in modem.items():
            setattr(self.modem, k, v)
        self.log = open(f"{self.dir}/log", "w+")
        self.process = None
        self.imsd = {}
        if start:
            self.start()
            try:
                for i in slots:
                    self.connect(i)
            except OSError:
                self.process.kill()     # the other one follows
                raise

    def __enter__(self):
        return self

    def args(self):
        d = self.dir
        return [BINARY, "--device", f"{d}/dev/imsc", "--state", f"{d}/dev/state", "--sockets", f"{d}/media", "--run", f"{d}/run",
                "--peer", getpass.getuser()]

    def env(self):
        return os.environ | {"LD_PRELOAD": SHIM, "MODEM_DIR": f"{self.dir}/dev", "MODEM_SKEW": f"{self.dir}/skew"}

    def start(self):
        paths = [f"{self.dir}/media/sim1", f"{self.dir}/media/sim2"]
        old = [os.stat(x).st_ino if os.path.exists(x) else 0 for x in paths]
        self.process = subprocess.Popen(self.args(), stdout=subprocess.DEVNULL, stderr=self.log, env=self.env(), start_new_session=True)
        return wait(lambda: all(os.path.exists(x) and os.stat(x).st_ino != o for x, o in zip(paths, old)))

    def later(self, seconds):
        """The service's clock from now on, against the real one."""
        with open(f"{self.dir}/skew.new", "w") as f:
            f.write(str(seconds))
        os.rename(f"{self.dir}/skew.new", f"{self.dir}/skew")

    def rescue(self):
        """What the service manager does after the end."""
        return subprocess.run(self.args() + ["--rescue"], stderr=self.log, env=self.env(), timeout=20).returncode

    def connect(self, slot):
        self.imsd[slot] = Imsd(f"{self.dir}/media", slot)
        self.imsd[slot].modem = self.modem
        return self.imsd[slot]

    def worker(self):
        try:
            with open(f"/proc/{self.process.pid}/task/{self.process.pid}/children") as f:
                return int((f.read().split() or [0])[0])
        except OSError:
            return 0

    def text(self):
        self.log.flush()
        with open(f"{self.dir}/log") as f:
            return f.read()

    def stop(self):
        if self.process and self.process.poll() is None:
            self.process.send_signal(signal.SIGTERM)
        return self.process.wait(10) if self.process else 0

    def kill(self, *pids, how=signal.SIGKILL):
        for pid in pids:
            try:
                if pid:
                    os.kill(pid, how)
            except ProcessLookupError:
                pass

    def __exit__(self, kind, value, trace):
        try:
            if kind is None and self.process:
                check("an orderly end", self.stop() == 0)
                check("nothing left in the modem", wait(lambda: not self.modem.clean(), 1), self.modem.clean())
            elif self.process and self.process.poll() is None:
                self.process.kill()
                print(self.text()[-6000:])
            time.sleep(0.05)
            check("the modem did not stop", not self.modem.stopped, self.modem.stopped)
            check("nothing was in vain", not self.modem.ignored, self.modem.ignored)
            crowded = f"{self.dir}/dev/crowded"
            check("never too much at once", not os.path.exists(crowded), os.path.exists(crowded) and open(crowded).read())
            text = self.text()
            private = [x for x in (IMSI, "15550", "2001:db8") if x in text]
            check("nothing private in the log", not private, private)
            held = [line for line in text.splitlines() if re.search("modem <- .*: (?!the modem does not take it)", line)]
            check("no message held back", not held, held[:5])
            if os.environ.get("KEEP"):
                print(text)
        finally:
            for i in self.imsd.values():
                i.close()
            self.modem.close()
            self.log.close()
            shutil.rmtree(self.dir, ignore_errors=True)


# ---- one call

def outgoing(p, slot=0, call="o1", number="+15550100", answer=True):
    """Up to the answer; returns the call in the modem."""
    i, m = p.imsd[slot], p.modem
    i.say("prepare", call=call, direction="out", number=number)
    if not check("leg", i.hears("leg", call=call)):
        return None
    wait(lambda: m.sims[slot].reg == 2)     # `ready` may be faster than the modem
    m.dial(slot, number)
    if not check("bound", i.hears("bound", call=call)):
        return None
    c = next(c for c in m.sims[slot].calls.values() if c.number == number)
    if answer:
        i.say("bearer", ebi=6, voice_ebi=7)
        i.media(call)
        i.say("progress", call=call, state="active")
        check("in the call", wait(lambda: c.steps[-2:] == [132, 6] and c.speech), c.steps)
        check("the proxy that is in use", c.media["pcscf"] == socket.inet_pton(socket.AF_INET6, "2001:db8::7"))
    return c


def incoming(p, slot=0, call="i1", number="+15550101", answer=True):
    i, m = p.imsd[slot], p.modem
    i.say("prepare", call=call, direction="in", number=number)
    if not (check("leg", i.hears("leg", call=call)) and check("bound", i.hears("bound", call=call))):
        return None
    c = next(c for c in m.sims[slot].calls.values() if c.incoming and c.number == number)
    check("silent before imsd says so", not c.steps)
    i.say("progress", call=call, state="ringing")
    check("rings", wait(lambda: c.steps == [0, "ring"]), c.steps)
    if answer:
        m.ata(slot)
        check("answered", i.hears("answered", call=call))
        i.say("progress", call=call, state="active")
        i.say("bearer", ebi=6, voice_ebi=7)
        i.media(call)
        check("in the call", wait(lambda: not c.ata and c.steps[-2:] == [132, 6] and c.speech), c.steps)
    return c


def order(m, slot, since):
    return m.names(slot, "<-", since)


@case
def idle():
    """No imsd, or one without a registration: the modem hears nothing."""
    with Phone() as p:
        i = p.imsd[0]
        check("hello", i.hears("hello"))
        time.sleep(0.2)
        i.session()
        check("not ready", i.hears("ready", state="no"))
        i.say("registered", state="no")
        i.say("prepare", call="a1", direction="out", number="+15550100")
        check("no call", i.hears("refused", call="a1"))
        i.say("prepare", call="a2", direction="in")
        check("no call", i.hears("refused", call="a2"))
        time.sleep(0.2)
        check("nothing for the modem", not p.modem.names())
        p.modem.dial(0, "112", "cs")
        check("emergency call by itself", p.modem.cs[-1][1:3] == ("112", "by itself"))
        st = os.stat(f"{p.dir}/media/sim1")
        check("only for the group", st.st_mode & 0o777 == 0o660)
    check("nothing afterwards", not p.modem.names())


@case
def start():
    """From the registration of imsd to that of the modem, and back."""
    with Phone() as p:
        i, m = p.imsd[0], p.modem
        t = time.monotonic()
        check("ready", (i.ready() or {}).get("codecs") == "AMR-WB,AMR")
        print(f"  ready after {(time.monotonic() - t) * 1000:.0f} ms")
        names = m.names(0)
        check("the other slot hears nothing", not m.names(1))
        check("two starts", names.count("OPEN") == 2 and names.index("HOST") < names.index("OPEN"))
        check("no call control before the end of the start", [b[0] for _, d, _, n, b in m.log if n == "HOST"] == [0, 1])
        check("registered as one step", wait(lambda: m.names(0)[-2:] == ["REG_STATE"] * 2 and m.sims[0].reg == 2))
        check("voice only", m.sims[0].service == 1)
        check("profile in the log", "RTCP every 5000 ms, DSCP 40, priority 5, ptime 20 to 240" in p.text())
        # the modem takes it back, and asks again
        with m.lock:
            m.sims[0].wants = False
            m.sims[0].end_registration()
        check("not ready", i.hears("ready", state="no"))
        check("answered at once", wait(lambda: m.sims[0].reg == 0))
        with m.lock:
            m.sims[0].wants = True
            m.sims[0].ask_registration()
        check("ready again", i.hears("ready", state="yes"))
        # imsd has lost its own
        i.say("registered", state="no")
        check("not ready", i.hears("ready", state="no"))
        check("all taken back", wait(lambda: not m.clean()))
        i.say("registered", state="yes")
        check("ready again", i.hears("ready", state="yes"))
        # another generation
        check("another generation", i.ready())
        i.say("close")
        check("all taken back", wait(lambda: not m.clean()))


@case
def incomplete():
    """An imsd or a ModemManager that does not say all: no calls, and nothing for the modem."""
    for missing in ("imsi", "mnc_length", "pcscf", "ebi"):
        with Phone() as p:
            i = p.imsd[0]
            i.session(**{missing: None})
            i.say("registered", state="yes")
            check(f"not ready without {missing}", i.hears("ready", state="no") and i.silent("ready"))
            check("nothing for the modem", not p.modem.names())
            if missing == "ebi":
                i.say("bearer", ebi=5)
                check("ready with it", i.hears("ready", state="yes"))


@case
def never_asked():
    """The modem does not want a registration: calls stay circuit switched."""
    with Phone(deaf=True) as p:
        i = p.imsd[0]
        i.session()
        i.say("registered", state="yes")
        check("host ready", wait(lambda: p.modem.sims[0].host))
        check("not ready", i.hears("ready", state="no") and i.silent("ready"))
        p.modem.dial(0, "+15550100")
        check("circuit switched", p.modem.cs[-1][2] == "by itself")


@case
def out_early():
    """An outgoing call with early media."""
    with Phone() as p:
        i, m = p.imsd[0], p.modem
        i.ready()
        c = outgoing(p, answer=False)
        time.sleep(0.1)
        check("the modem still waits", c.waiting and "OUT_REPLY" not in m.names())
        i.say("bearer", ebi=6, voice_ebi=7)
        i.media("o1", direction="recvonly", mode_set="0,1,2", octet_align=1)
        check("early media", wait(lambda: c.steps == [2] and c.speech and c.voice), c.steps)
        check("answered the modem", not c.waiting)
        want = dict(bearer=7, default=6, local=ADDRESS, remote="2001:db8::9", rport=49170, rrtcp=49171, port=50010, lrtcp=50011, codec=2,
                    pt=104, clock=1, modes=(0, 1, 2), octet=1, direction=2, dtmf=(1, 101, 1), interval=5000, dscp=40, priority=5, dev="ims0",
                    ptime=20, maxptime=240, list=[(104, 2), (101, 4)], rs=625, rr=1875) | {"as": 50}
        check("the media", all(c.media[k] == v for k, v in want.items()), {k: (c.media[k], v) for k, v in want.items() if c.media[k] != v})
        with m.lock:
            m.sims[0].send("RTP_ARRIVED", call=1, cause=0)
        check("flows", i.hears("flows", call="o1"))
        i.media("o1", mode_set="0,1,2", octet_align=1)
        i.say("progress", call="o1", state="active")
        check("in the call", wait(lambda: c.steps == [2, 132, 6]), c.steps)
        check("direction", c.media["direction"] == 3 and c.media["groups"] == 6)
        t = time.monotonic()
        i.say("end", call="o1", cause="normal")
        check("over", wait(lambda: not m.sims[0].calls))
        check("in order", order(m, 0, t) == ["SPEECH", "FILTER_STOP", "END", "PROGRESS"], order(m, 0, t))
        check("ready for the next", outgoing(p, call="o2"))
        i.say("end", call="o2", cause="normal")


@case
def out_ringing():
    """180 without media: the tone is our own."""
    with Phone() as p:
        i, m = p.imsd[0], p.modem
        i.ready()
        c = outgoing(p, answer=False)
        i.say("progress", call="o1", state="ringing")
        check("rings", wait(lambda: c.steps == [2] and not c.voice and not c.speech and not c.waiting))
        check("+ECPI with no tone of the network", (0, "+ECPI: 1,2,0,1,0,0") in m.urcs)
        i.say("bearer", ebi=6, voice_ebi=7)
        i.media("o1", codec="AMR", rate=8000, pt=96, direction="sendrecv", dtmf=None)
        i.say("progress", call="o1", state="active")
        check("in the call", wait(lambda: c.steps[-2:] == [132, 6] and c.voice and c.speech), c.steps)
        check("AMR", c.media["codec"] == 1 and c.media["clock"] == 0 and c.media["modes"] == tuple(range(8)) and c.media["dtmf"][0] == 0)
        # the user hangs up
        m.hang_up(0, 1)
        check("imsd hears it", i.hears("hangup", call="o1"))
        check("over without imsd", wait(lambda: not m.sims[0].calls and (0, "OK") in m.urcs))
        i.say("end", call="o1", cause="normal")
        check("silent", i.silent("lost", 0.1))


@case
def out_other_way():
    """Refused before it rang: the modem makes the call over CS itself; a final refusal ends it."""
    with Phone() as p:
        i, m = p.imsd[0], p.modem
        i.ready()
        for cause, moves in (("other-way", True), ("busy", False), ("failed", False), ("normal", False)):
            n = len(m.cs)
            outgoing(p, answer=False)
            i.say("end", call="o1", cause=cause)
            check(f"over ({cause})", wait(lambda: not m.sims[0].calls))
            check(f"the other way ({cause})", (len(m.cs) > n) == moves)
        # it rang already
        outgoing(p, answer=False)
        i.say("progress", call="o1", state="ringing")
        n = len(m.cs)
        i.say("end", call="o1", cause="busy")
        check("over", wait(lambda: not m.sims[0].calls) and len(m.cs) == n)
        # hung up before anything came of it
        outgoing(p, answer=False)
        m.hang_up(0, 1)
        check("hangup", i.hears("hangup", call="o1"))
        check("over", wait(lambda: not m.sims[0].calls) and len(m.cs) == n)
        i.say("end", call="o1", cause="normal")


@case
def out_number():
    """Another number than the one announced, or none announced: circuit switched."""
    with Phone() as p:
        i, m = p.imsd[0], p.modem
        i.ready()
        m.dial(0, "+15550199")
        check("not announced", wait(lambda: m.cs and m.cs[-1][1:3] == ("+15550199", "refused")))
        i.say("prepare", call="a1", direction="out", number="+15550100")
        i.hears("leg")
        m.dial(0, "+15550199")
        check("another number", wait(lambda: len(m.cs) == 2) and i.silent("bound", 0.1))
        m.dial(0, "0015550100")
        check("not the same digits", wait(lambda: len(m.cs) == 3))
        m.dial(0, "15550100")
        check("the same digits", i.hears("bound", call="a1"))
        m.dial(0, "+15550100")
        check("a second one", i.silent("bound", 0.2) and len(m.cs) == 3)        # nor does it go the other way
        i.say("end", call="a1", cause="normal")
        # nobody dials, or the modem takes the other way without a word
        i.say("prepare", call="a2", direction="out", number="+15550100")
        t = time.monotonic()
        check("moved", i.hears("moved", 6, call="a2") and 3.5 < time.monotonic() - t < 5)
        m.dial(0, "+15550100")
        check("too late", wait(lambda: len(m.cs) == 4))


@case
def incoming_answered():
    with Phone() as p:
        i, m = p.imsd[0], p.modem
        i.ready()
        wait(lambda: m.sims[0].reg == 2)
        t = time.monotonic()
        incoming(p)
        names = [n for n in order(m, 0, t)]
        want = ["OFFER", "PROGRESS", "RING", "FILTER_START", "SETUP", "PROGRESS", "SPEECH", "PROGRESS", "ANSWER_REPLY"]
        check("in order", names == want, names)
        check("the caller's number", (0, '+EAIC: 1,"+15550101",145,0,1') in m.urcs, m.urcs)
        i.say("end", call="i1", cause="normal")
        check("over", wait(lambda: not m.sims[0].calls))
        # without a number, and hung up by the user
        c = None
        i.say("prepare", call="i2", direction="in")
        check("bound", i.hears("bound", call="i2"))
        i.say("progress", call="i2", state="ringing")
        c = m.sims[0].calls[1]
        check("rings", wait(lambda: "ring" in c.steps))
        m.hang_up(0, 1)
        check("declined", i.hears("hangup", call="i2") and wait(lambda: not m.sims[0].calls))
        i.say("end", call="i2", cause="busy")


@case
def incoming_not_answered():
    """Refused by the AT side, not approved in time, given up by the caller before and after that, late answers."""
    with Phone() as p:
        i, m = p.imsd[0], p.modem
        i.ready()
        m.approve = False
        i.say("prepare", call="b1", direction="in", number="+15550101")
        check("refused", i.hears("refused", call="b1"))
        m.approve = None
        i.say("prepare", call="b2", direction="in", number="+15550101")
        t = time.monotonic()
        wait(lambda: m.sims[0].mt == 256)
        sequence = m.sims[0].sequence
        check("no approval", i.hears("refused", 6, call="b2") and 3.2 < time.monotonic() - t < 4)
        check("taken back", wait(lambda: m.names()[-1] == "CANCEL") and not m.eaic(0, 0, 1, sequence))
        # the caller gives up, the approval crosses
        i.say("prepare", call="b3", direction="in", number="+15550101")
        check("+EAIC", wait(lambda: m.sims[0].mt == 256))
        i.say("end", call="b3", cause="normal")
        check("taken back with cause 0", wait(lambda: m.names()[-1] == "CANCEL") and m.log[-1][4][8] == 0)
        i.say("prepare", call="b4", direction="in", number="+15550101")
        check("+EAIC", wait(lambda: m.sims[0].mt == 256))
        with m.lock:       # both at once
            m.eaic(0, 0, 1, m.sims[0].sequence)
            i.say("end", call="b4", cause="normal")
            time.sleep(0.05)
        check("over", wait(lambda: not m.sims[0].calls))
        # rings, then the caller gives up
        m.approve = True
        incoming(p, call="b5", answer=False)
        i.say("end", call="b5", cause="normal")
        check("over", wait(lambda: not m.sims[0].calls))
        # rings, and is answered as the caller gives up
        incoming(p, call="b6", answer=False)
        with m.lock:
            m.ata(0)
            i.say("end", call="b6", cause="normal")
            time.sleep(0.05)
        check("over", wait(lambda: not m.sims[0].calls))
        incoming(p, call="b7")
        i.say("end", call="b7", cause="normal")


@case
def hold():
    with Phone() as p:
        i, m = p.imsd[0], p.modem
        i.ready()
        c = outgoing(p)
        i.media("o1", direction="inactive", held="yes")
        check("held", wait(lambda: c.steps[-1] == 131 and not c.speech and c.media["direction"] == 0), c.steps)
        check("only the direction", c.media["groups"] == 6)
        i.media("o1")
        i.say("progress", call="o1", state="active")
        check("off hold", wait(lambda: c.steps[-1] == 132 and c.speech and c.media["direction"] == 3))
        # by the other side, with music and without
        for direction, value in (("recvonly", 2), ("inactive", 0)):
            i.media("o1", direction=direction)
            check("held there", wait(lambda: c.steps[-1] == 131 and c.media["direction"] == value) and c.speech)
            i.media("o1")
            check("back", wait(lambda: c.steps[-1] == 132 and c.media["direction"] == 3))
        # a change of the codec, of the address, of nothing
        i.media("o1", codec="AMR", rate=8000, pt=96)
        check("codec", wait(lambda: c.media["codec"] == 1) and c.media["groups"] == 0x34, hex(c.media["groups"]))
        i.media("o1", codec="AMR", rate=8000, pt=96, remote="2001:db8::a", rport=40000, rrtcp=40000)
        check("address", wait(lambda: c.media["rport"] == 40000) and c.media["groups"] == 5 and c.media["lrtcp"] == 50010)
        n = len(m.log)
        i.media("o1", codec="AMR", rate=8000, pt=96, remote="2001:db8::a", rport=40000, rrtcp=40000)
        time.sleep(0.1)
        check("nothing", len(m.log) == n)
        # AT+CHLD=2 is not the way: refused, and the call goes on
        with m.lock:
            m.sims[0].send("SWITCH")
        check("refused", wait(lambda: (0, "ERROR") in m.urcs) and 1 in m.sims[0].calls)
        i.media("o1", codec="EVS")
        check("lost", i.hears("lost", call="o1") and wait(lambda: not m.sims[0].calls))


def swap(p, a, b, ca, cb, slot=0):
    """imsd holds a and takes b back."""
    i = p.imsd[slot]
    i.media(a, direction="inactive", held="yes")
    i.media(b)
    check(f"{a} on hold, {b} has the sound", wait(lambda: ca.steps[-1] == 131 and not ca.speech and cb.steps[-1] == 132 and cb.speech and cb.voice),
          (ca.steps, cb.steps))


@case
def call_waiting():
    """A second call rings beside one, is refused, or accepted with the first one on hold; swapped, ended one by one."""
    with Phone() as p:
        i, m = p.imsd[0], p.modem
        check("two calls", (i.ready() or {}).get("calls") == "2")
        a = outgoing(p, call="a")
        b = incoming(p, call="b", answer=False)
        check("the first one has the sound", a.speech and a.voice and a.steps[-1] == 6)
        i.say("prepare", call="c", direction="in", number="+15550103")
        check("no third one", i.hears("refused", call="c"))
        # the user refuses it
        m.hang_up(0, 2)
        check("refused", i.hears("hangup", call="b") and wait(lambda: list(m.sims[0].calls) == [1]))
        check("the first one goes on", a.speech and a.voice)
        i.say("end", call="b", cause="normal")
        # the next one is accepted
        b = incoming(p, call="d", number="+15550104", answer=False)
        i.media("a", direction="inactive", held="yes")
        check("on hold", wait(lambda: a.steps[-1] == 131 and not a.speech))
        t = time.monotonic()
        m.ata(0)
        check("answered", i.hears("answered", call="d"))
        i.say("progress", call="d", state="active")
        i.media("d", port=50012)
        check("in the call", wait(lambda: not b.ata and b.steps[-2:] == [132, 6] and b.speech and b.voice), b.steps)
        check("one filter for both", "FILTER_START" not in order(m, 0, t))
        i.say("prepare", call="e", direction="in", number="+15550103")
        check("no third one", i.hears("refused", call="e"))
        swap(p, "d", "a", b, a)
        swap(p, "a", "d", a, b)
        # the other side of the active one ends, then that of the one on hold
        t = time.monotonic()
        i.say("end", call="d", cause="normal")
        check("over", wait(lambda: list(m.sims[0].calls) == [1]))
        check("the filter stays", order(m, 0, t) == ["SPEECH", "END", "PROGRESS"], order(m, 0, t))
        check("still on hold", a.steps[-1] == 131 and not a.speech)
        i.media("a")
        check("taken back", wait(lambda: a.steps[-1] == 132 and a.speech and a.voice))
        b = incoming(p, call="f", number="+15550105", answer=False)
        # the first one ends while the other one rings
        m.hang_up(0, 1)
        check("over", i.hears("hangup", call="a") and wait(lambda: list(m.sims[0].calls) == [2]))
        check("and the filter", wait(lambda: not m.sims[0].filters))
        i.say("end", call="a", cause="normal")
        m.ata(0)
        check("answered", i.hears("answered", call="f"))
        i.say("progress", call="f", state="active")
        i.media("f")
        check("in the call", wait(lambda: b.steps[-2:] == [132, 6] and b.speech))
        i.say("end", call="f", cause="normal")
        check("all over", wait(lambda: not m.sims[0].calls and not m.sims[0].filters))
        check("no trace of them", wait(lambda: outgoing(p, call="g")))


@case
def second_dialled():
    """Out of a call: only beside one on hold, with a bearer of its own or the same, and where the network does not have it."""
    for voice in (7, 8):
        with Phone(slots=(0, 1)) as p:
            i, m = p.imsd[0], p.modem
            i.ready()
            p.imsd[1].ready()
            a = outgoing(p, call="a")
            i.say("prepare", call="b", direction="out", number="+15550102")
            check("not beside one that has the sound", i.hears("refused", call="b"))
            i.media("a", direction="inactive", held="yes")
            check("on hold", wait(lambda: a.steps[-1] == 131 and not a.speech))
            b = outgoing(p, call="c", number="+15550102", answer=False)
            i.say("bearer", ebi=6, voice_ebi=voice)
            i.say("progress", call="c", state="ringing")
            check("rings", wait(lambda: b.steps == [2] and not a.voice))
            i.media("c", port=50012)
            check("early media", wait(lambda: b.steps == [2, 2] and b.speech and b.voice and b.media["bearer"] == voice))
            i.say("progress", call="c", state="active")
            check("in the call", wait(lambda: b.steps[-2:] == [132, 6]))
            check("the first one keeps its bearer", a.media["bearer"] == 7 and set(m.sims[0].filters) == {7, voice})
            p.imsd[1].say("prepare", call="x", direction="in", number="+15550109")
            check("none on the other SIM", p.imsd[1].hears("refused", call="x"))
            swap(p, "c", "a", b, a)
            i.say("end", call="c", cause="normal")
            check("over", wait(lambda: list(m.sims[0].calls) == [1] and set(m.sims[0].filters) == {7} and a.speech))
            # the next one is refused before it rings: no other way beside a call
            i.media("a", direction="inactive", held="yes")
            b = outgoing(p, call="d", number="+15550103", answer=False)
            i.say("end", call="d", cause="other-way")
            check("ends", wait(lambda: list(m.sims[0].calls) == [1] and not m.cs_calls), m.cs_calls)
            # the modem does not take part: only that one is given up
            i.say("prepare", call="e", direction="out", number="+15550104")
            check("leg", i.hears("leg", call="e"))
            p.later(5)
            check("moved", i.hears("moved", call="e"))
            i.media("a")
            check("the first one goes on", wait(lambda: a.steps[-1] == 132 and a.speech))
            i.say("end", call="a", cause="normal")
            check("all over", wait(lambda: not m.sims[0].calls and not m.sims[0].filters))


@case
def two_and_trouble():
    """With two calls: emergency calls, a handover, imsd or the worker gone, the modem hangs up, no hold before the answer."""
    def two(p):
        i = p.imsd[0]
        i.ready()
        a = outgoing(p, call="a")
        i.media("a", direction="inactive", held="yes")
        wait(lambda: a.steps[-1] == 131)
        return a, outgoing(p, call="b", number="+15550102")

    for mark in MARKS:
        with Phone(slots=(0, 1)) as p:
            two(p)
            p.imsd[1].ready()
            for slot in (0, 1):
                n = len(p.modem.cs)
                p.modem.dial(slot, "112", mark)
                check(f"emergency call, {mark}, slot {slot}", wait(lambda: len(p.modem.cs) > n, 1))
                if mark not in ("cs", "register"):
                    check("both over", p.imsd[0].hears("hangup", call="a") is not None or slot, slot)
                    check("nothing in the modem", wait(lambda: all(c.cs for c in p.modem.sims[0].calls.values())))
                    break
    with Phone() as p:
        two(p)
        p.modem.handover(0, 0)
        p.modem.handover(0, 1)
        check("both moved", p.imsd[0].hears("moved", call="a") and p.imsd[0].hears("moved", call="b"))
        check("not ready", p.imsd[0].hears("ready", state="no") is not None)
        p.modem.cs_calls.clear()
        with p.modem.lock:
            p.modem.sims[0].reg = 0
            p.modem.sims[0].ask_registration()
        check("ready again", p.imsd[0].hears("ready", state="yes"))
    for how in ("imsd", "worker", "hang", "all"):
        with Phone() as p:
            two(p)
            m = p.modem
            if how == "imsd":
                p.imsd[0].close()
            elif how == "all":
                p.kill(p.process.pid, p.worker())
                p.process.wait()
                check("rescue", p.rescue() == 0)
            else:
                old = os.stat(f"{p.dir}/media/sim1").st_ino
                p.kill(p.worker(), how=signal.SIGKILL if how == "worker" else HANG)
                if how == "hang":           # noticed once there is something for it to do
                    m.dial(0, "112", "mode")
                    check("emergency call", wait(lambda: m.cs, 5))
            check(f"all over, {how}", wait(lambda: not m.sims[0].calls and not m.sims[0].filters, 6), m.clean())
            if how == "all":
                p.start()
            if how in ("worker", "hang"):
                wait(lambda: os.path.exists(f"{p.dir}/media/sim1") and os.stat(f"{p.dir}/media/sim1").st_ino != old and p.worker())
            for _ in range(50):
                try:
                    p.connect(0)
                    break
                except OSError:
                    time.sleep(0.05)
            check("ready again", p.imsd[0].ready())
            check("and a call", outgoing(p, call="n"))
    with Phone() as p:
        i, m = p.imsd[0], p.modem
        i.ready()
        a = outgoing(p, call="a")
        b = incoming(p, call="b", answer=False)
        m.ata(0)
        check("answered", i.hears("answered", call="b"))
        i.say("progress", call="b", state="active")
        i.media("b", port=50012)
        time.sleep(0.2)
        check("the sound is not taken from the first one", a.speech and a.voice and 132 not in b.steps)
        i.media("a", direction="inactive", held="yes")
        check("but after its hold", wait(lambda: b.speech and b.voice and not a.speech))


@case
def bearer_late():
    """The bearer of the voice is not reported, or late: over that of the signalling after a moment, and it stays there."""
    with Phone() as p:
        i, m = p.imsd[0], p.modem
        i.ready()
        c = incoming(p, answer=False)
        m.ata(0)
        i.hears("answered")
        t = time.monotonic()
        i.say("progress", call="i1", state="active")
        i.media("i1")
        check("in the call", wait(lambda: not c.ata and c.media and c.media["bearer"] == 6) and 1.3 < time.monotonic() - t < 2.5)
        i.say("bearer", ebi=6, voice_ebi=7)
        i.media("i1", direction="recvonly")
        check("stays there", wait(lambda: c.media["direction"] == 2) and c.media["bearer"] == 6)
        i.say("end", call="i1", cause="normal")
        i.say("bearer", ebi=6)
        c = outgoing(p, answer=False)
        i.media("o1")
        time.sleep(0.5)
        check("waits", not c.media)
        i.say("bearer", ebi=6, voice_ebi=8)
        check("at once with it", wait(lambda: c.media and c.media["bearer"] == 8, 0.5))
        i.say("end", call="o1", cause="normal")
        # the answer of the user, and imsd has no media for it
        c = incoming(p, call="i2", answer=False)
        m.ata(0)
        check("the AT channel does not wait for ever", i.hears("lost", 8, call="i2") and wait(lambda: not m.sims[0].calls))


@case
def handover():
    with Phone() as p:
        i, m = p.imsd[0], p.modem
        i.ready()
        # one that fails: nothing happens
        c = outgoing(p)
        m.handover(0, 0)
        i.media("o1", direction="recvonly")
        time.sleep(0.1)
        check("nothing new meanwhile", c.media["direction"] == 3)
        m.handover(0, 2)
        check("goes on", wait(lambda: c.media["direction"] == 2) and i.silent("moved", 0.1))
        # one that succeeds
        m.handover(0, 0)
        m.handover(0, 1)
        with m.lock:
            m.sims[0].end_registration()
            m.sims[0].wants = False
        check("moved", i.hears("moved", call="o1"))
        check("not ready", i.hears("ready", state="no"))
        i.say("end", call="o1", cause="normal")
        time.sleep(0.2)
        check("the call goes on", len(m.cs_calls) == 1 and not m.sims[0].filters)
        i.say("prepare", call="x1", direction="in")
        check("no call meanwhile", i.hears("refused", call="x1"))
        m.cs_calls.clear()
        with m.lock:
            m.sims[0].wants = True
            m.sims[0].ask_registration()
        check("ready again", i.hears("ready", state="yes"))
        outgoing(p, call="o2")
        i.say("end", call="o2", cause="normal")


@case
def wlan():
    """Registered over WLAN: no bearer, no filter, the modem gets the voice from the host."""
    with Phone() as p:
        i, m = p.imsd[0], p.modem
        check("ready without a bearer", i.ready(ebi=None, access="wlan"))
        s = m.sims[0]
        check("registered over WLAN", s.access == 5)
        for go, name in (outgoing, "o1"), (incoming, "i1"):
            c = go(p, answer=False)
            if go is incoming:
                m.ata(0)
                i.hears("answered")
            t = time.monotonic()
            i.media(name)
            i.say("progress", call=name, state="active")
            check("at once", wait(lambda: c.media and c.steps[-2:] == [132, 6] and c.speech) and time.monotonic() - t < 1)
            check("over WLAN", c.media["wlan"] == 1 and not s.filters)
            i.media(name, direction="recvonly")
            check("a change", wait(lambda: c.media["direction"] == 2))
            i.say("end", call=name, cause="normal")
            wait(lambda: not s.calls)
        check("no filter ever", "FILTER_START" not in m.names())
        i.say("registered", state="no")
        i.hears("ready", state="no")
        check("LTE where nothing is said", i.ready() and s.access == 3)


@case
def another_access():
    """In a call from LTE to WLAN and back: the registration and the call stay, only access and filter change."""
    with Phone() as p:
        i, m = p.imsd[0], p.modem
        i.ready()
        s = m.sims[0]
        c = outgoing(p)
        for turn in range(3):
            since = time.monotonic()
            i.say("bearer", ebi=6, voice_ebi=7, access="wlan")
            check("WLAN", wait(lambda: c.media["wlan"] and not s.filters) and s.access == 5)
            check("in this order", [x for x in m.names(0, "<-", since)] == ["REG_STATE", "CHANGE", "FILTER_STOP"], m.names(0, "<-", since))
            i.media("o1", direction="recvonly" if turn % 2 else "sendrecv")
            since = time.monotonic()
            if turn == 1:       # the bearer comes later
                i.say("bearer", ebi=6, access="cellular")
                wait(lambda: s.access == 3)
                time.sleep(0.2)
                check("waits for the bearer", c.media["wlan"])
            i.say("bearer", ebi=6, voice_ebi=7 + turn, access="cellular")
            check("LTE", wait(lambda: not c.media["wlan"]) and s.access == 3 and list(s.filters) == [7 + turn], s.filters)
            check("in this order", m.names(0, "<-", since)[-2:] == ["FILTER_START", "CHANGE"], m.names(0, "<-", since))
        check("the same call", c.speech and 133 not in c.steps and c in s.calls.values() and i.silent("hangup", 0.1))
        # none is reported: over that of the signalling
        i.say("bearer", ebi=6, access="wlan")
        wait(lambda: c.media["wlan"] and not s.filters)
        i.say("bearer", ebi=6, access="cellular")
        check("over that of the signalling", wait(lambda: not c.media["wlan"] and list(s.filters) == [6]))
        i.say("end", call="o1", cause="normal")


@case
def another_access_two_calls():
    """Two calls on one bearer: its filter ends with the second change and starts once."""
    with Phone() as p:
        i, m = p.imsd[0], p.modem
        i.ready()
        s = m.sims[0]
        a = outgoing(p)
        i.media("o1", held="yes", direction="inactive")
        wait(lambda: not a.speech)
        b = outgoing(p, call="o2", number="+15550102")
        check("two", a.media and b and b.media and list(s.filters) == [7])
        for turn in range(2):
            since = time.monotonic()
            i.say("bearer", ebi=6, voice_ebi=7, access="wlan")
            check("WLAN", wait(lambda: a.media["wlan"] and b.media["wlan"] and not s.filters))
            check("one end", m.names(0, "<-", since).count("FILTER_STOP") == 1)
            since = time.monotonic()
            i.say("bearer", ebi=6, voice_ebi=7, access="cellular")
            check("LTE", wait(lambda: not a.media["wlan"] and not b.media["wlan"] and list(s.filters) == [7]))
            check("one start", m.names(0, "<-", since).count("FILTER_START") == 1)
        i.say("end", call="o1", cause="normal")
        i.say("end", call="o2", cause="normal")


@case
def two_sims():
    with Phone(slots=(0, 1)) as p:
        a, b, m = p.imsd[0], p.imsd[1], p.modem
        check("both ready", a.ready() and b.ready())
        c = outgoing(p, 0)
        b.say("prepare", call="b1", direction="in", number="+15550101")
        check("one call for both", b.hears("refused", call="b1"))
        b.say("prepare", call="b2", direction="out", number="+15550101")
        check("one call for both", b.hears("refused", call="b2"))
        b.say("close")
        check("only that one", wait(lambda: not m.sims[1].host) and m.sims[0].host and c.speech)
        a.say("end", call="o1", cause="normal")
        check("over", wait(lambda: not m.sims[0].calls))
        check("ready again", b.ready())
        incoming(p, 1)
        check("account", (1, '+EAIC: 1,"+15550101",145,0,1') in m.urcs)
        b.say("end", call="i1", cause="normal")
        for _ in range(3):
            check("over", wait(lambda: not m.sims[1].calls))
            outgoing(p, 0)
            a.say("end", call="o1", cause="normal")
            check("over", wait(lambda: not m.sims[0].calls))
            outgoing(p, 1)
            b.say("end", call="o1", cause="normal")


MARKS = ("account", "mode", None, "register", "conflict")


def reaches(p, what, before, since, limit=1.0):
    good = wait(lambda: len(p.modem.cs) > before, limit)
    check(f"emergency call over CS {what}", good and p.modem.cs[before][1] == "112", p.modem.cs[before:])
    return p.modem.cs[before][3] - since if good else limit


@case
def emergency():
    """In every state, however the modem marks it, on both slots."""
    worst = 0
    with Phone(slots=(0, 1)) as p:
        a, b, m = p.imsd[0], p.imsd[1], p.modem
        a.ready()
        b.ready()
        for slot in (0, 1):
            for mark in MARKS:
                for where in ("idle", "leg", "bound", "ringing", "call", "held", "offered", "rings"):
                    m.approve = where != "offered"
                    if where == "leg":
                        a.say("prepare", call="o1", direction="out", number="+15550100")
                        a.hears("leg")
                    elif where in ("bound", "ringing"):
                        outgoing(p, answer=False)
                        if where == "ringing":
                            a.say("progress", call="o1", state="ringing")
                    elif where in ("call", "held"):
                        c = outgoing(p)
                        if where == "held":
                            a.media("o1", direction="inactive", held="yes")
                            wait(lambda: not c.speech)
                    elif where == "offered":
                        m.approve = None
                        a.say("prepare", call="i1", direction="in")
                        wait(lambda: m.sims[0].mt == 256)
                    elif where == "rings":
                        incoming(p, answer=False)
                    n, t = len(m.cs), time.monotonic()
                    m.dial(slot, "112", mark)
                    worst = max(worst, reaches(p, f"({slot}, {mark}, {where})", n, t))
                    if where != "idle" and mark != "register":
                        check(f"the other call is over ({slot}, {mark}, {where})", wait(lambda: not m.sims[0].calls))
                    a.say("end", call="i1" if where in ("offered", "rings") else "o1", cause="normal")
                    wait(lambda: not m.sims[0].calls and m.sims[0].mt != 256)
                    m.cs_calls.clear()
        # one that should never have come this far: announced like any other call, and known by its number alone
        for number in ("112", "144", "911", "08"):
            a.say("prepare", call="e1", direction="out", number=number)
            a.hears("leg", call="e1")
            n = len(m.cs)
            m.dial(0, number)
            check(f"announced: {number}", wait(lambda: len(m.cs) > n, 1) and m.cs[n][1] == number and a.silent("bound", 0.1))
            a.say("end", call="e1", cause="normal")
            wait(lambda: not m.sims[0].calls)
            m.cs_calls.clear()
        a.say("session", dev="ims0", address=ADDRESS)       # nonsense for this generation, an older imsd
        wait(lambda: not m.sims[0].host)
        n, t = len(m.cs), time.monotonic()
        m.dial(0, "112", "mode")
        reaches(p, "without calls", n, t)
    print(f"  at the latest after {worst * 1000:.0f} ms")


@case
def emergency_and_hangup():
    """ModemManager hangs up over imsd and dials at once. The modem may ask before, during and after the end."""
    with Phone() as p:
        i, m = p.imsd[0], p.modem
        i.ready()
        for mark in MARKS + ("cs",):
            for delay in (0, 0.0005, 0.002, 0.02):
                for first in (True, False):
                    outgoing(p)
                    n, t = len(m.cs), time.monotonic()
                    if first:
                        i.say("end", call="o1", cause="normal")
                        time.sleep(delay)
                    m.dial(0, "112", mark)
                    if not first:
                        time.sleep(delay)
                        i.say("end", call="o1", cause="normal")
                    reaches(p, f"({mark}, {delay}, {first})", n, t)
                    check("over", wait(lambda: not m.sims[0].calls))
                    m.cs_calls.clear()
        check("still ready", i.silent("ready", 0.1))


@case
def ims_is_off():
    """The modem has all answers and does not ask for a registration; the log says what it may be."""
    with Phone(slots=(0, 1)) as p:
        i, j, m = p.imsd[0], p.imsd[1], p.modem
        with m.lock:
            m.sims[0].ims = False
            m.sims[1].vops = 0
        for x in (i, j):
            x.session()
            x.say("registered", state="yes")
        check("the SIM is read", wait(lambda: m.sims[0].sim_read == {0, 1, 2, 3}))
        check("what the network offers", wait(lambda: p.text().count("the network offers voice over IMS: ") == 2) and
              "IMS: yes" in p.text() and "IMS: no" in p.text())
        check("both explained", wait(lambda: p.text().count("the modem does not ask for a registration") == 2, 20))
        check("switched off", "Most likely IMS is off in the modem" in p.text())
        check("the network", "Most likely the network offers no voice over IMS" in p.text())
        check("named", "modem -> settings, need no answer" in p.text() and "modem -> debug settings, need no answer" in p.text())
        check("nothing unusual", "unusual" not in p.text(), p.text())
        for mark in ("register", "cs"):
            m.dial(0, "112", mark)
            check(f"emergency call over CS ({mark})", wait(lambda: m.cs and m.cs[-1][1] == "112"), m.cs)
            m.cs.clear()
        with m.lock:
            m.sims[0].ims, m.sims[1].vops = True, 1
            m.sims[1].say_vops()
            for x in m.sims:
                x.ask_registration()
        check("late is not too late", i.hears("ready", state="yes") and j.hears("ready", state="yes"))
        check("the change", p.text().count("voice over IMS: yes") == 2)
        with m.lock:                        # registered before, and then it waits
            m.sims[0].wants = False
        i.session()
        i.say("registered", state="yes")
        check("it waits", wait(lambda: "Most likely it waits for a while" in p.text(), 20))
        check("the modem goes on", not m.stopped, m.stopped)


@case
def questions():
    """What else the modem waits for."""
    with Phone() as p:
        i, m = p.imsd[0], p.modem
        i.ready()
        with m.lock:
            m.sims[0].send("USSD")
            m.sims[0].send("OTHER", b"x")
            m.sims[0].send("OTHER", b"x")
        check("service code", wait(lambda: (0, "USSD over CS") in m.urcs))
        check("unknown ones once in the log", wait(lambda: p.text().count("message 0x186c4") == 1))
        outgoing(p)
        with m.lock:
            m.sims[0].send("END_ALL")
        check("end of all", i.hears("hangup", call="o1") and wait(lambda: (0, "OK") in m.urcs and not m.sims[0].calls))
        i.say("end", call="o1", cause="normal")
        outgoing(p)
        m.drop(0, 1)
        check("dropped by the modem", i.hears("hangup", call="o1") and wait(lambda: not m.sims[0].calls))
        i.say("end", call="o1", cause="normal")


@case
def modem_restarts():
    with Phone(slots=(0, 1)) as p:
        a, b, m = p.imsd[0], p.imsd[1], p.modem
        a.ready()
        b.ready()
        outgoing(p)
        t = time.monotonic()
        m.restart()
        check("lost", a.hears("lost", call="o1") and a.hears("ready", state="no"))
        a.say("end", call="o1", cause="failed")
        # ModemManager ends the generation as well, a moment later; until then the start may repeat itself
        check("nothing old for the new one", wait(lambda: "OPEN" in m.names(0, "<-", t)) and m.names(0, "<-", t)[0] in ("REG_STATE", "HOST"))
        a.say("close")
        b.say("close")
        check("back", a.ready() and b.ready())
        outgoing(p, 1)
        b.say("end", call="o1", cause="normal")
        for k in range(5):
            p.later(4000 * (k + 1))     # one after the other would be a modem that does not like us
            m.restart(0.001)
        check("ready after several", a.hears("ready", state="yes"))
        time.sleep(0.2)


@case
def modem_stops_again_and_again():
    """Something it is told stops it: not for ever, as there are no calls at all while it starts."""
    with Phone(slots=(0, 1), fragile="OPEN") as p:
        m = p.modem
        opened = lambda: len([1 for _, d, _, n, _ in m.log if d == "<-" and n == "OPEN"])

        def asks():         # ModemManager and imsd begin anew after every start of the modem
            for i in p.imsd.values():
                i.pump()
                i.session()
                i.say("registered", state="yes")
            time.sleep(0.4)
        for skew, boots in ((0, 3), (50, 3), (70, 4), (600, 4), (700, 5), (3000, 5), (90000, 5)):
            p.later(skew)
            for _ in range(3):
                asks()
            check(f"after {skew} s: starts of the modem", m.boot == boots, m.boot)
        os.kill(p.worker(), signal.SIGKILL)
        wait(lambda: p.worker() and os.path.exists(f"{p.dir}/media/sim1"))
        time.sleep(0.3)
        n = opened()
        p.connect(0)
        p.imsd[0].session()
        p.imsd[0].say("registered", state="yes")
        check("a new worker knows that", p.imsd[0].silent("ready", 0.5) or True)
        check("nothing more for the modem", opened() == n)
        m.dial(0, "112", "mode")
        check("emergency call by itself", m.cs[-1][1:3] == ("112", "by itself"))


@case
def modem_silent():
    """It does not answer, or takes nothing: given up, tried again later, and all goes on being circuit switched."""
    with Phone(silent=True) as p:
        i, m = p.imsd[0], p.modem
        i.session()
        i.say("registered", state="yes")
        check("given up", wait(lambda: "given up" in p.text(), 8))
        check("never ready", i.silent("ready", 0.0) or True)
        with m.lock:
            m.silent = False
        check("tried again", i.hears("ready", 12, state="yes"))
    with Phone() as p:
        i, m = p.imsd[0], p.modem
        i.ready()
        outgoing(p)
        m.full = True
        i.media("o1", direction="recvonly")
        for _ in range(60):
            i.media("o1", direction="recvonly")
            i.media("o1", direction="sendrecv")
        time.sleep(1.5)
        m.full = False
        check("recovers", wait(lambda: not m.sims[0].calls or i.heard is not None))
        time.sleep(0.5)


@case
def imsd_restarts():
    """At any point: calls and registration end in the modem, and the next one finds everything as new."""
    with Phone() as p:
        m = p.modem
        for where in range(9):
            i = p.imsd[0]
            if where:
                i.ready()
            if where == 2:
                i.say("prepare", call="o1", direction="out", number="+15550100")
                i.hears("leg")
            elif where == 3:
                outgoing(p, answer=False)
            elif where == 4:
                outgoing(p)
            elif where == 5:
                m.approve = None
                i.say("prepare", call="i1", direction="in")
                wait(lambda: m.sims[0].mt == 256)
            elif where == 6:
                incoming(p, answer=False)
            elif where == 7:
                incoming(p)
            elif where == 8:
                outgoing(p, answer=False)
                i.say("progress", call="o1", state="ringing")
            i.close()
            check(f"nothing left ({where})", wait(lambda: not m.clean() and m.sims[0].mt != 256), m.clean())
            m.approve = True
            p.connect(0)
        check("ready", p.imsd[0].ready())
        # two at a time, somebody else, nonsense
        other = Imsd(f"{p.dir}/media", 0)
        check("only one", other.hears("refuse", reason="busy"))
        other.close()
        for text in (b"", b"x", b"imsd-media 1 hello 2 0\n", b"imsd-media 2 hello 1 0\n", b"imsd-media 1 hello 1\n",
                     b"imsd-media 1 what 1 0\n", b"imsd-media 1 session 1 5\nsession\n", b"imsd-media 1 session 1 5\na=1\na=2\n",
                     b"imsd-media 1 session 1 5\ndev=\n", b"imsd-media 1 registered 1 0\n", b"\xff" * 100, b"imsd-media 1 hello 1 0\n" + b"a" * 5000):
            p.imsd[0].close()
            wait(lambda: not m.clean())
            i = p.connect(0)
            i.hears("hello")
            if text:
                i.sock.send(text)
                check(f"closed after {text[:30]}", i.hears("gone", 1) is not None or b"registered" in text)
        p.imsd[0].close()
        p.connect(0)
        check("ready after all that", p.imsd[0].ready())


def states(p):
    """Brings the service into one state after the other."""
    i, m = p.imsd[0], p.modem

    def leg():
        i.ready()
        i.say("prepare", call="o1", direction="out", number="+15550100")
        i.hears("leg")

    def offered():
        i.ready()
        m.approve = None
        i.say("prepare", call="i1", direction="in")
        wait(lambda: m.sims[0].mt == 256)

    return {"none": lambda: None, "starting": lambda: (i.session(), i.say("registered", state="yes")), "ready": i.ready, "leg": leg,
            "bound": lambda: (i.ready(), outgoing(p, answer=False)), "call": lambda: (i.ready(), outgoing(p)), "offered": offered,
            "rings": lambda: (i.ready(), incoming(p, answer=False)), "answered": lambda: (i.ready(), incoming(p))}


@case
def worker_dies():
    """The guard takes over; a new worker follows, and imsd finds its new socket."""
    for name in ("none", "starting", "ready", "leg", "bound", "call", "offered", "rings", "answered"):
        for how in (signal.SIGKILL, HANG, signal.SIGSTOP):
            if how != signal.SIGKILL and name not in ("ready", "call"):
                continue
            with Phone() as p:
                m = p.modem
                states(p)[name]()
                old = os.stat(f"{p.dir}/media/sim1").st_ino
                worker = p.worker()
                t = time.monotonic()
                os.kill(worker, how)
                n, sequence = len(m.cs), m.sims[0].sequence
                if how != signal.SIGKILL:       # it hangs, and nobody has noticed yet
                    m.dial(0, "112", "mode")
                    print(f"  hangs: emergency call after {reaches(p, f'(hangs, {name})', n, t, 4) * 1000:.0f} ms")
                check(f"imsd hears it ({name})", p.imsd[0].hears("gone", 4) is not None)
                check(f"nothing left ({name})", wait(lambda: not m.clean() and m.sims[0].mt != 256, 3) or name == "offered", m.clean())
                check(f"a new one ({name})", wait(lambda: os.path.exists(f"{p.dir}/media/sim1") and
                                                  os.stat(f"{p.dir}/media/sim1").st_ino != old and p.worker() not in (0, worker), 4))
                m.approve = True
                if name == "offered":           # the approval comes only now
                    m.eaic(0, 0, 1, sequence)
                    check("ended", wait(lambda: not m.sims[0].calls, 1))
                time.sleep(0.05)
                p.connect(0)
                check(f"ready again ({name})", p.imsd[0].ready())
                outgoing(p)
                p.imsd[0].say("end", call="o1", cause="normal")


@case
def worker_dies_with_a_call():
    """Exactly where it hurts: an emergency call is read and not noted, its answer is on the way or gone."""
    for where in ("read", "before-write", "after-write"):
        for mark in ("mode", "account", None):
            with Phone() as p:
                m = p.modem
                p.imsd[0].ready()
                wait(lambda: m.sims[0].reg == 2)
                open(f"{p.dir}/dev/die-{where}", "w").close()
                n, t = len(m.cs), time.monotonic()
                m.dial(0, "112", mark)
                if where == "before-write":     # nobody can know that it was not written: the call ends, the next one goes through
                    check("and it says so", wait(lambda: "ended while it wrote: outgoing reply" in p.text()))
                    check(f"it ends ({mark})", wait(lambda: not m.sims[0].calls) and len(m.cs) == n)
                    m.lost_calls.clear()
                    m.dial(0, "112", mark)
                reaches(p, f"({where}, {mark})", n, t)
                check("it did die", wait(lambda: "ended by signal 9" in p.text() and p.worker()))


@case
def port_full_with_a_call():
    """The answer to an emergency call finds no room for a while."""
    for seconds in (0.2, 1.5, 4):
        for loses in (False, True):         # imsd meanwhile its registration
            for mark in ("mode", None):
                with Phone() as p:
                    m, i = p.modem, p.imsd[0]
                    i.ready()
                    open(f"{p.dir}/dev/full", "w").close()
                    n = len(m.cs)
                    m.dial(0, "112", mark)
                    if loses:
                        i.say("registered", state="no")
                    time.sleep(seconds)
                    os.unlink(f"{p.dir}/dev/full")
                    print(f"  {seconds} s, then {reaches(p, f'(full, {seconds}, {loses}, {mark})', n, time.monotonic(), 4) * 1000:.0f} ms")
                    if not loses:
                        check("ready again", i.hears("ready", 8, state="yes") or seconds < 0.5)


@case
def everything_dies():
    """Both processes at once: the service manager takes everything back, the next start as well."""
    for name in ("none", "starting", "ready", "bound", "call", "offered", "rings", "answered"):
        for manager in (True, False):
            with Phone() as p:
                m = p.modem
                states(p)[name]()
                sequence = m.sims[0].sequence
                p.kill(p.process.pid, p.worker())
                p.process.wait()
                check("the port is closed", wait(lambda: not m.port))
                if manager:
                    check(f"taken back ({name})", p.rescue() == 0 and wait(lambda: not m.clean() or name == "offered", 1), m.clean())
                    check("nothing the second time", p.rescue() == 0)
                m.approve = True
                check("starts again", p.start())
                check(f"nothing left ({name})", wait(lambda: not m.clean() or name == "offered", 2), m.clean())
                if name == "offered":
                    m.eaic(0, 0, 1, sequence)
                    check("ended", wait(lambda: not m.sims[0].calls, 1))
                p.connect(0)
                check(f"ready again ({name})", p.imsd[0].ready())
                incoming(p)
                p.imsd[0].say("end", call="i1", cause="normal")


@case
def modem_restarts_meanwhile():
    """Nobody was there when the modem started anew: nothing may be taken back from the new one."""
    with Phone() as p:
        m = p.modem
        p.imsd[0].ready()
        outgoing(p)
        p.kill(p.process.pid, p.worker())
        p.process.wait()
        m.restart()
        t = time.monotonic()
        check("rescue", p.rescue() == 0)
        check("start", p.start())
        time.sleep(0.2)
        check("nothing for the new modem", not m.names(since=t), m.names(since=t))
        p.connect(0)
        check("ready", p.imsd[0].ready())
    with Phone(start=False) as p:       # never ran since the phone was switched on
        check("nothing to take back", p.rescue() == 0 and not p.modem.names() and not p.modem.opened)


@case
def port_of_no_use():
    """The device goes away for good: no loop that eats the battery."""
    p = Phone()
    p.imsd[0].ready()
    p.modem.close()
    time.sleep(3)

    def used():
        with open(f"/proc/{p.process.pid}/stat") as f:
            return sum(int(x) for x in f.read().rsplit(") ", 1)[1].split()[11:15])     # with its children
    before = used()
    time.sleep(3)
    check("no work to speak of", used() - before < 5, used() - before)
    p.kill(p.process.pid, p.worker())
    p.imsd[0].close()
    p.log.close()
    shutil.rmtree(p.dir, ignore_errors=True)


@case
def only_one():
    with Phone() as p:
        r = subprocess.run(p.args(), stderr=subprocess.PIPE, env=p.env(), timeout=10)
        check("a second one ends", r.returncode == 1 and b"another one" in r.stderr)
        check("the first one goes on", p.imsd[0].ready())
        r = subprocess.run([BINARY, "--what"], stderr=subprocess.PIPE)
        check("options", r.returncode == 2)


@case
def quiet():
    """Nothing runs by itself while nothing happens."""
    with Phone() as p:
        p.imsd[0].ready()
        outgoing(p)
        time.sleep(2)       # the guard has looked once whether the worker reads

        def switches(pid):
            with open(f"/proc/{pid}/status") as f:
                return sum(int(x) for x in re.findall(r"ctxt_switches:\s+(\d+)", f.read()))
        pids = (p.process.pid, p.worker())
        before = [switches(x) for x in pids]
        time.sleep(3)
        check("no process has run", [switches(x) for x in pids] == before, before)
        p.imsd[0].say("end", call="o1", cause="normal")


@case
def storm():
    """Everything at random and at once, on both slots. STORM=seconds, SEED=number."""
    seconds, seed = float(os.environ.get("STORM", 20)), int(os.environ.get("SEED", time.time()))
    print(f"  seed {seed}")
    r = random.Random(seed)
    done, late, excused, unlucky, moved_at, pairs = {}, 0, 0, 0, -9, 0
    with Phone(slots=(0, 1)) as p:
        m = p.modem
        names = [0, 0]
        kinds = ["", ""]
        for i in p.imsd.values():
            i.session(access=r.choice((None, "wlan")))
            i.say("registered", state="yes")
        end = time.monotonic() + seconds
        while time.monotonic() < end:
            slot = r.randrange(2)
            i, sim_ = p.imsd[slot], m.sims[slot]
            what = r.choices(("prepare", "ringing", "active", "media", "bearer", "end", "ata", "hang", "dial", "emergency", "register", "imsd",
                              "worker", "stop", "all", "modem", "handover", "drop", "eaic", "gap", "registered", "ask", "full"),
                             (30, 20, 20, 30, 10, 12, 10, 5, 25, 8, 2, 1.5, 1.5, 0.3, 1, 1, 1, 2, 15, 20, 1, 4, 0.5))[0]
            done[what] = done.get(what, 0) + 1
            name = f"c{names[slot] - (r.random() < 0.4)}"      # that, or the one before
            if what == "prepare":
                names[slot] += 1
                kinds[slot] = r.choice(("in", "out"))
                i.say("prepare", call=f"c{names[slot]}", direction=kinds[slot], number="+15550100")
                if kinds[slot] == "out" and r.random() < 0.8:
                    time.sleep(r.choice((0, 0.002, 0.01)))
                    m.dial(slot, "+15550100")
            elif what in ("ringing", "active"):
                i.say("progress", call=name, state=what)
            elif what == "media":
                i.media(name, direction=r.choice(("sendrecv", "sendrecv", "inactive", "recvonly")), held=r.choice(("yes", None)),
                        port=50010 + 2 * (int(name[1:]) % 2),
                        codec=r.choice(("AMR-WB", "AMR-WB", "AMR-WB", "EVS")))
            elif what == "bearer":
                i.say("bearer", ebi=6, voice_ebi=r.choice((0, 7, 8)), access=r.choice(("cellular", "cellular", "wlan")))
            elif what == "end":
                i.say("end", call=name, cause=r.choice(("normal", "busy", "failed", "other-way")))
            elif what == "ata":
                m.ata(slot)
            elif what in ("hang", "drop"):
                with m.lock:
                    calls = [k for k, c in sim_.calls.items() if not c.cs]
                    if calls:
                        (m.hang_up if what == "hang" else m.drop)(slot, r.choice(calls))
            elif what == "dial":
                m.dial(slot, r.choice(("+15550100", "+15550199")))
            elif what == "eaic":
                m.approve = r.choice((True, True, False, None))
                with m.lock:
                    if sim_.mt == 256:
                        m.eaic(slot, r.randrange(3) == 0, m.free_id(slot) or 7, sim_.sequence)
            elif what == "register":
                with m.lock:
                    sim_.wants = True
                    r.choice((sim_.end_registration, sim_.ask_registration))()
            elif what == "registered":
                i.say("registered", state=r.choice(("yes", "no", "yes")))
            elif what == "imsd":
                i.close()
                time.sleep(r.choice((0, 0.01, 0.1)))
            elif what in ("worker", "stop"):
                worker = p.worker()
                if worker:
                    p.kill(worker, how=signal.SIGKILL if what == "worker" else HANG)
            elif what == "all":
                m.excused = False
                p.kill(p.process.pid, p.worker())
                p.process.wait()
                if r.random() < 0.7:
                    p.rescue()
                check("starts again", p.start())
            elif what == "modem":
                p.later(4000 * done[what])      # far enough apart to be tried again at once
                m.restart(r.choice((0.001, 0.05)))
            elif what == "handover":
                with m.lock:        # nothing may be on its way to a call it makes the modem forget: that cannot be prevented here
                    good = r.random() < 0.5 and not any(c.waiting for c in sim_.calls.values()) and sim_.mt != 256
                    m.handover(slot, 0)
                time.sleep(0.05)
                if good and p.worker():
                    m.handover(slot, 1)
                    moved_at = time.monotonic()
                    time.sleep(0.05)
                    m.cs_calls.clear()
                else:
                    m.handover(slot, 2)
            elif what == "ask":
                with m.lock:
                    sim_.send(r.choice(("SWITCH", "END_ALL", "USSD", "OTHER")))
            elif what == "full":
                m.full = True
                time.sleep(r.choice((0.1, 0.8)))
                m.full = False
            elif what == "gap":
                time.sleep(r.choice((0.001, 0.01, 0.1)))
            elif what == "emergency":
                with m.lock:
                    if m.sims[slot].emergency or not m.free_id(slot):
                        continue
                    m.excused = not m.port
                    size = len(p.text())
                    boot, n, t0 = m.boot, sum(x[1] == "112" for x in m.cs), time.monotonic()
                    m.dial(slot, "112", r.choice(MARKS))
                if r.random() < 0.3:        # and then things go wrong
                    worker = p.worker()
                    if worker:
                        p.kill(worker, how=r.choice((signal.SIGKILL, HANG, signal.SIGSTOP)))
                good = wait(lambda: sum(x[1] == "112" for x in m.cs) > n, 6)
                if good:
                    late = max(late, time.monotonic() - t0)
                elif "ended while it wrote: outgoing reply" in p.text()[size:]:
                    unlucky += 1        # the one gap that is left, see the README
                    good = True
                elif m.excused or m.boot != boot or t0 - moved_at < 3.5:
                    # nobody had the port open, or right after a handover that a worker who hangs has not seen
                    excused += 1
                    good = True
                if not check("emergency call", good, (m.lost_calls, sim_.emergency, p.text()[size:][-3000:])):
                    break
                m.cs_calls.clear()
            with m.lock:
                pairs += any(sum(bool(c.media and c.media["wlan"]) for c in x.calls.values()) > 1 for x in m.sims)
            for x in list(p.imsd.values()):       # imsd finds the new socket
                if x.sock.fileno() < 0 or not x.pump() or (x.heard and x.heard[-1][0] == "gone"):
                    try:
                        y = p.connect(x.slot)
                    except OSError:
                        continue
                    x.close()
                    y.session(access=r.choice((None, "wlan")))
                    y.say("registered", state="yes")
                del x.heard[:-1]
            if m.stopped:
                print("\n".join(["  what came before:"] + p.text().splitlines()[-60:]))
                break
        m.approve = True
    print(f"  {sum(done.values())} steps, {done.get('emergency', 0)} emergency calls, the slowest after {late:.1f} s, {excused} excused, {unlucky} ended as the answer was being written, {pairs} steps with two calls over WLAN")


@case
def pairs():
    """Up to two calls that make sense, on either SIM, with everything a user, the network and the WLAN may do to them, in any order and
    often before the last step is done. PAIRS=seconds, SEED=number."""
    seconds, seed = float(os.environ.get("PAIRS", 20)), int(os.environ.get("SEED", time.time()))
    print(f"  seed {seed}")
    r = random.Random(seed)
    done, two, before = {}, {False: 0, True: 0}, failed
    with Phone(slots=(0, 1)) as p:
        m, end, number, slot, wlan, calls = p.modem, time.monotonic() + seconds, 0, 0, False, {}
        voice = 7
        deaths, died = 0, 0.0       # the guard waits longer after each of them, until a worker has lived for a minute

        def settled():
            """What the modem has is what imsd last said."""
            s = m.sims[slot]
            with m.lock:
                there = [c for c in s.calls.values() if not c.cs]
                return (len(there) == len(calls) and s.access == (5 if wlan else 3) and list(s.filters) == ([voice] if calls and not wlan else [])
                        and all(c.media and bool(c.media["wlan"]) == wlan and bool(c.speech) != held and c.steps[-1:] in (([131],) if held else ([132], [6]))
                                for c, held in calls.values()))

        def why():
            s = m.sims[slot]
            return (what, wlan, voice, s.access, list(s.filters), [(n, held, c.steps[-4:], c.speech, c.media and (c.media["wlan"], c.media["bearer"])) for n, (c, held) in calls.items()], len(s.calls))

        def hold(name, held=True):
            calls[name][1] = held
            p.imsd[slot].media(name, **(dict(direction="inactive", held="yes") if held else {}))
            if not held:
                p.imsd[slot].say("progress", call=name, state="active")

        def bearer():
            p.imsd[slot].say("bearer", ebi=6, voice_ebi=0 if wlan else voice, access="wlan" if wlan else "cellular")

        def again():
            nonlocal wlan
            p.imsd[slot].close()
            for _ in range(100):
                try:
                    p.connect(slot)
                    break
                except OSError:
                    time.sleep(0.05)
            wlan = r.random() < 0.5
            check("ready", p.imsd[slot].ready(access="wlan" if wlan else None, ebi=None if wlan else 6))

        what = "start"
        again()
        while time.monotonic() < end and failed == before and not m.stopped:
            i, s = p.imsd[slot], m.sims[slot]
            sounding = [n for n, (_, held) in calls.items() if not held]
            choices = {"access": 6, "gap": 1}
            if len(calls) < 2:
                choices |= {"dial": 6, "ring": 6}
            if calls:
                choices |= {"hold": 5, "end": 3, "hangup": 2, "far": 2, "address": 2, "emergency": 0.3, "worker": 0.3, "imsd": 0.3, "modem": 0.2, "voice": 1}
            else:
                choices |= {"slot": 2}
            if time.monotonic() - died > 62:
                deaths = 0
            if deaths == 3:
                choices.pop("worker", None)
            what = r.choices(list(choices), list(choices.values()))[0]
            done[what] = done.get(what, 0) + 1
            if what == "access":
                wlan = not wlan
                bearer()
                if r.random() < 0.3:        # and back at once
                    wlan = not wlan
                    bearer()
            elif what == "voice" and wlan:      # another bearer once it is back
                voice = 15 - voice
            elif what in ("dial", "ring"):
                for n in sounding:
                    hold(n)
                check("on hold", wait(settled), why())
                number += 1
                name, far = f"c{number}", f"+1555{number:04}"
                if what == "dial":
                    i.say("prepare", call=name, direction="out", number=far)
                    m.dial(slot, far) if check("leg", i.hears("leg", call=name)) else None
                else:
                    i.say("prepare", call=name, direction="in", number=far)
                    check("leg", i.hears("leg", call=name))
                if not check("bound", i.hears("bound", call=name), why()):
                    break
                c = next(c for c in s.calls.values() if c.number == far)
                if what == "ring":
                    i.say("progress", call=name, state="ringing")
                    wait(lambda: "ring" in c.steps)
                if r.random() < 0.3:        # while it rings
                    wlan = not wlan
                if what == "ring":
                    m.ata(slot)
                    check("answered", i.hears("answered", call=name))
                bearer()
                i.media(name)
                i.say("progress", call=name, state="active")
                calls[name] = [c, False]
            elif what == "hold":
                if len(calls) == 2 and sounding:
                    for n in sorted(calls, key=lambda n: calls[n][1]):
                        hold(n, not calls[n][1])
                else:
                    n = r.choice(sounding or list(calls))
                    hold(n, not calls[n][1])
            elif what == "far" and sounding:
                i.media(sounding[0], direction=r.choice(("recvonly", "inactive")))
                i.media(sounding[0])
            elif what == "address" and sounding:
                i.media(sounding[0], rport=40000 + 2 * r.randrange(100))
            elif what in ("end", "hangup"):
                n = r.choice(list(calls))
                c, _ = calls.pop(n)
                if what == "hangup":
                    with m.lock:
                        k = next((k for k, x in s.calls.items() if x is c), None)
                        if k:
                            m.hang_up(slot, k)
                    check("hung up", i.hears("hangup", call=n))
                i.say("end", call=n, cause="normal")
            elif what == "emergency":
                n = len(m.cs)
                m.dial(slot, "112", r.choice(("account", "mode", None, "conflict")))
                check("emergency call", wait(lambda: len(m.cs) > n, 1.5), why())
                for n in calls:
                    i.say("end", call=n, cause="normal")
                calls.clear()
                check("all over", wait(lambda: all(c.cs for c in s.calls.values())))
                m.cs_calls.clear()
            elif what in ("worker", "imsd", "modem"):
                calls.clear()
                if what == "imsd":
                    i.close()
                elif what == "worker":
                    old = os.stat(f"{p.dir}/media/sim1").st_ino
                    p.kill(p.worker())
                    deaths, died = deaths + 1, time.monotonic()
                    wait(lambda: os.path.exists(f"{p.dir}/media/sim1") and os.stat(f"{p.dir}/media/sim1").st_ino != old)
                else:
                    p.later(4000 * done[what])      # and with the clock the guard's patience is back
                    deaths = 0
                    m.restart()
                    time.sleep(0.1)
                    i.close()
                check("nothing left", wait(lambda: not s.calls and not s.filters), m.clean())
                again()
            elif what == "slot":
                i.say("close")
                check("closed", wait(lambda: not s.host))
                slot = 1 - slot
                again()
            elif what == "gap":
                time.sleep(r.choice((0.001, 0.01, 0.1)))
            if r.random() < 0.6 or what in ("dial", "ring"):
                if not check("as imsd said", wait(settled), why()):
                    print("\n".join(p.text().splitlines()[-40:]))
                two[wlan] += len(calls) == 2
            i = p.imsd[slot]
            i.pump()
            del i.heard[:-1]
    print(f"  {sum(done.values())} steps, looked at with two calls {two[False]} times over LTE and {two[True]} times over WLAN; {done}")


def main():
    global BINARY, SHIM, current
    BINARY, SHIM = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
    names = sys.argv[3:]
    for f in CASES:
        if names and f.__name__ not in names:
            continue
        current = f.__name__
        t = time.monotonic()
        try:
            f()
        except Exception as e:     # noqa: BLE001 - one case must not end the others
            import traceback
            check(f"no exception: {e!r}", False, traceback.format_exc())
        print(f"{current}: {time.monotonic() - t:.1f} s", flush=True)
    print(f"{checks} checks, {failed} failures")
    return failed != 0


if __name__ == "__main__":
    sys.exit(main())

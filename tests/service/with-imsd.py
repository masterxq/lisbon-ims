#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The service between the real imsd and the simulated modem (modem.py), for two SIMs, with the network of imsd's own test bench.

    python3 with-imsd.py <imsd> <imsd's tests/Bench/bench.py> <lisbon-ims> <shim.so> [case ...]

Runs as root in a virtual machine, see bench.py. What is left out is ModemManager: the case dials, answers and hangs up on the
AT side of the modem as the plugin has to, and speaks its part of the channel to imsd."""

import os
import pwd
import re
import signal
import subprocess
import sys
import tempfile
import time
import types

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import modem as sim  # noqa: E402

IMSD, BENCH, BINARY, SHIM = (os.path.abspath(x) for x in sys.argv[1:5])
OWN = 2901          # the account of the service; that of imsd is the bench's
FAR, NUMBER = "+99900000003", "+99900000002"
CASES = []


def bench(slot):
    """The bench of imsd for one slot. Namespaces and the channel have fixed names there, so the second one gets others."""
    text = open(BENCH).read()
    if slot:
        for a, b in (('"ue"', '"ue2"'), ('"net"', '"net2"'), ('"--slot", "1"', '"--slot", "2"'), ("slot=1", "slot=2"), ('IMSI, IMSI2', 'IMSI2, IMSI')):
            assert a in text
            text = text.replace(a, b)
    b = types.ModuleType(f"bench{slot}")
    exec(compile(text, BENCH, "exec"), b.__dict__)
    b.IMSD = IMSD
    return b


B = (bench(0), bench(1))
check, wait = B[0].check, B[0].wait


def case(f):
    CASES.append(f)
    return f


class Both:
    """The service, the modem, and imsd with its network for the slots asked for."""

    def __init__(self, slots=(0,)):
        self.dir = tempfile.mkdtemp(prefix="lisbon-ims-")
        os.chmod(self.dir, 0o755)
        for name, uid, gid, mode in (("dev", OWN, OWN, 0o700), ("run", OWN, OWN, 0o700), ("media", OWN, B[0].UID, 0o2750)):
            os.mkdir(f"{self.dir}/{name}")
            os.chown(f"{self.dir}/{name}", uid, gid)
            os.chmod(f"{self.dir}/{name}", mode)
        self.modem = sim.Modem(f"{self.dir}/dev")
        for name in ("imsc", "state"):
            os.chown(f"{self.dir}/dev/{name}", OWN, OWN)
        self.log = open(f"{self.dir}/log", "w+")
        self.start()
        self.line = {}
        for s in slots:
            p = B[s].Line(media=False, env={"IMSD_MEDIA_DIR": f"{self.dir}/media"})
            p.owner.net["ebi"] = 5 + s
            p.owner.send("net", p.owner.generation, id=0, **p.owner.net)
            self.line[s] = p
        for s in slots:
            check(f"SIM {s + 1}: calls can be made", self.line[s].can("yes") and self.modem.sims[s].reg == 2)

    def run(self, *more):
        d = self.dir
        return ["/usr/bin/setpriv", f"--reuid={OWN}", f"--regid={OWN}", "--clear-groups", "--no-new-privs", BINARY, "--device", f"{d}/dev/imsc", "--state", f"{d}/dev/state",
                "--sockets", f"{d}/media", "--run", f"{d}/run", "--peer", "imsd", *more], {"LD_PRELOAD": SHIM, "MODEM_DIR": f"{d}/dev"}

    def start(self):
        args, env = self.run()
        self.process = subprocess.Popen(args, stderr=self.log, env=env, start_new_session=True)
        return wait(lambda: os.path.exists(f"{self.dir}/media/sim2"))

    def rescue(self):
        args, env = self.run("--rescue")
        return subprocess.run(args, stderr=self.log, env=env, timeout=20).returncode

    def worker(self):
        with open(f"/proc/{self.process.pid}/task/{self.process.pid}/children") as f:
            return int((f.read().split() or [0])[0])

    def text(self):
        self.log.flush()
        with open(f"{self.dir}/log") as f:
            return f.read()

    def finish(self):
        for p in self.line.values():
            p.finish()
        check("nothing left in the modem", wait(lambda: not self.modem.clean(), 3), self.modem.clean())
        self.process.send_signal(signal.SIGTERM)
        check("the service ended by itself", self.process.wait(10) == 0)
        check("the modem did not stop, nothing was in vain", not self.modem.stopped and not self.modem.ignored, (self.modem.stopped, self.modem.ignored))
        text = self.text()
        held = [x for x in text.splitlines() if re.search("modem <- .*: (?!the modem does not take it)", x)]
        check("no message held back", not held, held[:3])
        crowded = f"{self.dir}/dev/crowded"
        check("never too much at once", not os.path.exists(crowded), os.path.exists(crowded) and open(crowded).read())
        check("nothing private in its log", not [x for x in ("00101000", "9990000", "fd00:1") if x in text])
        if os.environ.get("KEEP") or B[0].failed or B[1].failed:
            print("  the service:\n    " + text.replace("\n", "\n    "))
        self.modem.close()

    # ---- the AT side, as ModemManager has to use it

    def calls(self, slot):
        return self.modem.sims[slot].calls

    def dial(self, slot, name, number=NUMBER):
        """Over imsd, then ATD once it says `leg`; the INVITE and the modem's call."""
        p = self.line[slot]
        p.tell("dial", name, number=number)
        if not wait(lambda: p.states(name)[-1:] == ["leg"], 3):
            return "", None
        self.modem.dial(slot, number)
        invite = p.flow.until("INVITE", 3)
        return invite, next((c for c in self.calls(slot).values() if c.number == number), None)

    def active(self, slot, name, early=False):
        p = self.line[slot]
        inv, c = self.dial(slot, name)
        if not check("INVITE and a call in the modem", inv and c, (inv[:20], c, p.states(name))):
            raise RuntimeError("no call")
        if early:
            p.respond(inv, 183, sdp=True)
            check("early media", wait(lambda: c.media and c.steps[-1:] == [2] and c.voice), c.steps)
        p.owner.send("net", p.owner.generation, id=0, **{**p.owner.net, "voice-ebi": 9})
        p.respond(inv, 200, sdp=True)
        check("answered", bool(p.flow.until("ACK")) and wait(lambda: c.steps[-1:] == [6] and c.speech and c.voice), c.steps)
        return inv, c

    def bye(self, slot, inv, n=1):
        """From the far side, in the dialog of our INVITE."""
        p, h = self.line[slot], B[slot].header
        p.flow.send(f"BYE {p.contact} SIP/2.0\r\nVia: SIP/2.0/TCP [{p.at}]:{B[slot].PORT_PS};branch=z9hG4bKbye{n}{time.monotonic_ns()}\r\nFrom: {h(inv, 'To')};tag=net1\r\nTo: {h(inv, 'From')}\r\n"
                    f"Call-ID: {h(inv, 'Call-ID')}\r\nCSeq: {n} BYE\r\nContent-Length: 0\r\n\r\n")
        return bool(p.flow.until("SIP/2.0 200", 3))

    def ring(self, slot):
        """An incoming call up to the ringing: (name, call in the modem)."""
        p, before = self.line[slot], set(self.calls(slot))
        name, ringing = p.ring()
        c = next((c for i, c in self.calls(slot).items() if i not in before), None)
        check("180, and the phone rings", bool(ringing) and c and wait(lambda: "ring" in c.steps) and p.owner.all("call")[-1]["leg"] == "yes", ringing[:20])
        return name, c

    def answer(self, slot):
        p = self.line[slot]
        self.modem.ata(slot)
        ok = p.flow.until("SIP/2.0 200", 3)
        p.request("ACK", to=B[slot].header(ok, "To"))
        return ok

    def id(self, slot, c):
        return next((i for i, x in self.calls(slot).items() if x is c), None)

    def over(self, slot, name, reason=None):
        p = self.line[slot]
        return wait(lambda: not self.calls(slot)) and wait(lambda: p.states(name)[-1:] == ["ended"]) and (not reason or next(m for m in p.owner.all("call") if m["call"] == name and m["state"] == "ended")["reason"] == reason)


@case
def outgoing():
    """early media, answer, both ends; refused before and after it rang"""
    b = Both()
    p, m = b.line[0], b.modem
    inv, c = b.active(0, "m1", early=True)
    check("the media of the description", (c.media["remote"], c.media["rport"], c.media["local"], c.media["port"], c.media["codec"], c.media["pt"], c.media["dtmf"][:2], c.media["dev"]) ==
          (B[0].MEDIA, 7000, B[0].UE, 50004, 2, 97, (1, 98), "ims0"), c.media)
    check("the far side hangs up", b.bye(0, inv) and b.over(0, "m1", "remote-hangup") and (0, "+ECPI: 1,133") in m.urcs)
    inv, c = b.active(0, "m2")
    check("over the bearer for voice", c.media["bearer"] == 9, c.media["bearer"])
    m.hang_up(0, b.id(0, c))
    p.respond(p.flow.until("BYE", 3), 200)
    check("hung up on the AT channel", b.over(0, "m2", "local-hangup"))
    # not before it rang: the modem goes the other way by itself
    n = len(m.cs)
    inv, c = b.dial(0, "m3")
    p.respond(inv, 183)
    p.respond(inv, 503)
    p.flow.until("ACK")
    check("refused: the modem goes on circuit switched", wait(lambda: len(m.cs) == n + 1 and p.states("m3")[-1:] == ["moved"]), (m.cs, p.states("m3")))
    m.cs_calls.clear()
    inv, c = b.dial(0, "m4")
    p.respond(inv, 486)
    p.flow.until("ACK")
    check("busy: over", b.over(0, "m4", "refused") and len(m.cs) == n + 1)
    inv, c = b.dial(0, "m5")
    p.respond(inv, 180)
    check("rings", wait(lambda: c.steps[-1:] == [2]) and not c.media)
    p.respond(inv, 503)
    p.flow.until("ACK")
    check("refused after it rang: over", b.over(0, "m5", "error") and len(m.cs) == n + 1)
    # given up while it rings
    inv, c = b.dial(0, "m6")
    p.respond(inv, 180)
    wait(lambda: c.steps[-1:] == [2])
    m.hang_up(0, b.id(0, c))
    p.respond(p.flow.until("CANCEL", 3), 200)
    p.respond(inv, 487)
    check("given up", b.over(0, "m6", "local-hangup"))
    # the modem goes the other way at once, and one that ModemManager never announced
    p.tell("dial", "m7", number=NUMBER)
    wait(lambda: p.states("m7") == ["leg"])
    check("nobody dials: moved", wait(lambda: p.states("m7")[-1:] == ["moved"], 6))
    n = len(m.cs)
    m.dial(0, NUMBER)
    check("a call nobody announced", wait(lambda: len(m.cs) == n + 1) and p.silent(0.5))
    b.finish()


@case
def incoming():
    """answered, declined, given up, refused on the AT channel, beside another call"""
    b = Both()
    p, m = b.line[0], b.modem
    name, c = b.ring(0)
    check("with its number", any(t.startswith(f'+EAIC: 1,"{FAR}"') for _, t in m.urcs), m.urcs)
    ok = b.answer(0)
    check("answered", bool(ok) and wait(lambda: c.steps[-1:] == [6] and c.speech and not c.ata) and p.states(name) == ["incoming", "active"], (c.steps, p.states(name)))
    p.request("INVITE", B[0].SDP % ("107 111", 107, 107, 111))
    check("a second one: rings", bool(p.flow.until("SIP/2.0 180", 3)) and len(b.calls(0)) == 2)
    p.request("CANCEL")
    check("given up beside the first", bool(p.flow.until("SIP/2.0 487", 3)) and wait(lambda: len(b.calls(0)) == 1) and c.speech)
    p.count -= 1
    p.request("BYE", to=B[0].header(ok, "To"), n=2)
    check("the caller's BYE", bool(p.flow.until("SIP/2.0 200", 3)) and b.over(0, name, "remote-hangup"))
    p.count = 10
    name, c = b.ring(0)
    m.hang_up(0, b.id(0, c))
    check("declined: 486", bool(p.flow.until("SIP/2.0 486", 3)) and b.over(0, name, "local-hangup"))
    name, c = b.ring(0)
    p.request("CANCEL")
    check("given up", bool(p.flow.until("SIP/2.0 200", 3)) and bool(p.flow.until("SIP/2.0 487", 3)) and b.over(0, name, "remote-hangup"))
    m.approve, n = False, len(p.owner.all("call"))
    p.request("INVITE", B[0].SDP % ("107 111", 107, 107, 111))
    check("AT+EAIC=1: 480, and nobody hears of it", bool(p.flow.until("SIP/2.0 480", 3)) and len(p.owner.all("call")) == n)
    m.approve = None
    p.request("INVITE", B[0].SDP % ("107 111", 107, 107, 111))
    check("no AT+EAIC: 480", bool(p.flow.until("SIP/2.0 480", 5)) and wait(lambda: m.sims[0].mt == 0))
    m.approve = True
    name, c = b.ring(0)
    ok = b.answer(0)
    check("the next one", bool(ok) and wait(lambda: c.steps[-1:] == [6]))
    m.hang_up(0, b.id(0, c))
    p.respond(p.flow.until("BYE", 3), 200)
    check("hung up", b.over(0, name, "local-hangup"))
    b.finish()


@case
def hold():
    """here over the channel, there with a re-INVITE, another address"""
    b = Both()
    p, m = b.line[0], b.modem
    b.line[0].id = 0
    two = B[0].Two
    inv, c = b.active(0, "m1")
    two.switch(p, "m1")
    way, _ = two.change(p, "recvonly")
    check("held", way == "sendonly" and two.done(p) and wait(lambda: c.steps[-1] == 131 and not c.speech and c.media["direction"] == 0) and p.states("m1")[-1] == "held", (way, c.steps, c.media["direction"]))
    two.switch(p, to="m1")
    way, _ = two.change(p, "sendrecv")
    check("off hold", way == "sendrecv" and two.done(p) and wait(lambda: c.steps[-1] == 132 and c.speech and c.media["direction"] == 3), (way, c.steps, c.media["direction"]))
    # the far side, in our dialog
    h = B[0].header

    def again(n, sdp):
        p.flow.send(f"INVITE {p.contact} SIP/2.0\r\nVia: SIP/2.0/TCP [{p.at}]:{B[0].PORT_PS};branch=z9hG4bKre{n}\r\nFrom: {h(inv, 'To')};tag=net1\r\nTo: {h(inv, 'From')}\r\nCall-ID: {h(inv, 'Call-ID')}\r\n"
                    f"CSeq: {n} INVITE\r\nContact: <sip:net@[{p.at}]:{B[0].PORT_PS}>\r\nContent-Type: application/sdp\r\nContent-Length: {len(sdp)}\r\n\r\n{sdp}")
        return bool(p.flow.until("SIP/2.0 200", 3))
    check("held there", again(1, B[0].HELD) and wait(lambda: c.steps[-1] == 131 and c.media["direction"] == 2) and c.speech, (c.steps, c.media["direction"]))
    back = (B[0].SDP % ("97 98", 97, 97, 98)).replace("m=audio 7000", "m=audio 7100")
    check("back, to another port", again(2, back) and wait(lambda: c.steps[-1] == 132 and c.media["direction"] == 3 and c.media["rport"] == 7100), (c.steps, c.media["rport"]))
    check("over", b.bye(0, inv, 3) and b.over(0, "m1"))
    b.finish()


def sound(*calls):
    """The first one has the sound, and no other."""
    return wait(lambda: calls[0].speech and calls[0].voice and not any(c.speech or c.voice for c in calls[1:]))


def two(b, waiting):
    """m1 is answered and held, the second one, from there or from here, has the sound: the names, the calls, the INVITE or 200."""
    p, m, t = b.line[0], b.modem, B[0].Two
    p.id = 0
    inv, c = b.active(0, "m1")
    if waiting:
        name, d = b.ring(0)
        check("it rings beside the call", c.speech and len(b.calls(0)) == 2)
    t.switch(p, "m1")
    way, _ = t.change(p, "recvonly")
    check("the first one is held", way == "sendonly" and t.done(p) and wait(lambda: c.steps[-1] == 131 and not c.speech), c.steps)
    if waiting:
        other = b.answer(0)
    else:
        name = "m2"
        other, d = b.dial(0, name, "+99900000005")
        if not check("INVITE and a call in the modem", other and d, (other[:20], d, p.states(name))):
            raise RuntimeError("no call")
        p.respond(other, 180)
        p.respond(other, 200, sdp=True)
        p.flow.until("ACK")
    check("the second one has the sound", bool(other) and wait(lambda: d.steps[-1:] == [6]) and sound(d, c), (d.steps, c.steps))
    return inv, c, name, d, other


@case
def two_calls():
    """on one SIM: waiting, dialled beside one on hold, changing places, either end first"""
    b = Both()
    p, m, t = b.line[0], b.modem, B[0].Two
    for waiting in (True, False):
        for first in (True, False):
            inv, c, name, d, other = two(b, waiting)
            p.request("INVITE")
            check("a third one: busy", bool(p.flow.until("SIP/2.0 486", 3)) and len(b.calls(0)) == 2)
            p.count -= 1
            t.switch(p, name, "m1")
            way, _ = t.change(p, "recvonly")
            back, _ = t.change(p, "sendrecv")
            check("they change places", (way, back) == ("sendonly", "sendrecv") and t.done(p) and sound(c, d) and p.states("m1")[-1] == "active" and p.states(name)[-1] == "held", (way, back, c.steps, d.steps))
            gone, stays, x = ("m1", name, c) if first else (name, "m1", d)
            m.hang_up(0, b.id(0, x))
            p.respond(p.flow.until("BYE", 3), 200)
            check("one is hung up, the other one stays", wait(lambda: p.states(gone)[-1:] == ["ended"]) and len(b.calls(0)) == 1 and p.states(stays)[-1] == ("held" if first else "active"), (p.states(gone), p.states(stays)))
            y = d if first else c
            if first:
                t.switch(p, to=stays)
                t.change(p, "sendrecv")
                check("off hold", t.done(p) and sound(y), y.steps)
            m.hang_up(0, b.id(0, y))
            p.respond(p.flow.until("BYE", 3), 200)
            check("over", b.over(0, stays, "local-hangup"))
            for k in "m1", "m2":        # the names again
                p.owner.got = [x for x in p.owner.got if x.get("call") != k]
            p.owner.got = [x for x in p.owner.got if x["type"] != "done"]
    b.finish()


@case
def two_and_the_end():
    """hung up and answered in one; an emergency call and a handover beside two calls"""
    b = Both()
    p, m, t = b.line[0], b.modem, B[0].Two
    p.id = 0
    inv, c = b.active(0, "m1")
    name, d = b.ring(0)
    t.switch(p, "m1", end="yes")
    p.respond(p.flow.until("BYE", 3), 200)
    check("the first one ends", t.done(p) and wait(lambda: len(b.calls(0)) == 1) and p.states(name) == ["incoming"], p.states(name))
    check("and the second one is answered", bool(b.answer(0)) and wait(lambda: d.steps[-1:] == [6]) and sound(d))
    m.hang_up(0, b.id(0, d))
    p.respond(p.flow.until("BYE", 3), 200)
    check("over", b.over(0, name, "local-hangup"))
    p.owner.got = [x for x in p.owner.got if x.get("call") != "m1" and x["type"] != "done"]
    inv, c, name, d, other = two(b, True)
    n, start = len(m.cs), time.monotonic()
    m.dial(0, "112")
    check("an emergency call goes at once", wait(lambda: len(m.cs) > n, 1) and time.monotonic() - start < 0.5, m.cs[n:])
    for k in "m1", name:
        p.tell("hangup", k)
        p.respond(p.flow.until("BYE", 3), 200)
    check("both are over", wait(lambda: not b.calls(0)) and p.states("m1")[-1] == p.states(name)[-1] == "ended")
    m.cs_calls.clear()
    p.owner.got = [x for x in p.owner.got if x.get("call") != "m1" and x["type"] != "done"]
    inv, c, name, d, other = two(b, True)
    m.handover(0, 0)
    m.handover(0, 1)
    with m.lock:
        m.sims[0].end_registration()
        m.sims[0].wants = False
    check("both have moved, without a BYE", wait(lambda: p.states("m1")[-1:] == p.states(name)[-1:] == ["moved"]) and not p.flow.until("BYE", 1.5) and len(m.cs_calls) == 2, (p.states("m1"), p.states(name)))
    m.cs_calls.clear()
    b.finish()


@case
def emergency():
    """beside a call, on either SIM, however the modem marks it: hung up over imsd and dialled at once"""
    b = Both((0, 1))
    m, worst, k = b.modem, 0, 0
    for slot in (0, 1):
        for mark in ("account", "mode", None, "register", "conflict", "cs"):
            for state in ("rings", "active"):
                for hangup in (True, False):
                    k += 1
                    p, name = b.line[0], f"m{k}"
                    if state == "active":
                        inv, _ = b.active(0, name)
                    else:
                        inv, c = b.dial(0, name)
                        p.respond(inv, 180)
                        wait(lambda: c.steps[-1:] == [2])
                    n, t = len(m.cs), time.monotonic()
                    if hangup:
                        p.tell("hangup", name)
                    m.dial(slot, "112", mark)
                    good = wait(lambda: len(m.cs) > n, 1)
                    check(f"circuit switched ({slot}, {mark}, {state}, {hangup})", good and m.cs[n][1] == "112", m.cs[n:])
                    worst = max(worst, m.cs[n][3] - t if good else 9)
                    if not hangup and mark in ("register", "cs"):       # nothing tells the service what the modem does there
                        p.tell("hangup", name)
                    if state == "active":
                        p.respond(p.flow.until("BYE", 3), 200)
                    else:
                        p.respond(p.flow.until("CANCEL", 3), 200)
                        p.respond(inv, 487)
                    check("the call is over", b.over(0, name), p.states(name))
                    m.cs_calls.clear()
    print(f"    the slowest after {worst * 1000:.0f} ms")
    b.finish()


@case
def moved():
    """a handover to the circuit switched network, in a call"""
    b = Both()
    p, m = b.line[0], b.modem
    b.active(0, "m1")
    m.handover(0, 0)
    m.handover(0, 1)
    with m.lock:
        m.sims[0].end_registration()
        m.sims[0].wants = False
    check("moved, without a BYE", wait(lambda: p.states("m1")[-1:] == ["moved"]) and not p.flow.until("BYE", 1.5) and len(m.cs_calls) == 1, p.states("m1"))
    check("no calls meanwhile", p.can("no"))
    m.cs_calls.clear()
    with m.lock:
        m.sims[0].wants = True
        m.sims[0].ask_registration()
    check("ready again", p.can("yes"))
    inv, _ = b.active(0, "m2")
    check("over", b.bye(0, inv) and b.over(0, "m2"))
    b.finish()


@case
def restarts():
    """the modem, the worker, the whole service and imsd, each in a call"""
    b = Both()
    p, m = b.line[0], b.modem

    def again(what, name, lost=True):
        if lost:
            p.respond(p.flow.until("BYE", 5), 200)
            check(f"{what}: BYE, and the owner hears it", wait(lambda: p.states(name)[-1:] == ["ended"]), p.states(name))
        check(f"{what}: ready again", wait(lambda: p.can("yes") and m.sims[0].reg == 2 and not m.sims[0].calls, 15))
        inv, _ = b.active(0, name + "x")
        check(f"{what}: a call", b.bye(0, inv) and b.over(0, name + "x"))
    b.active(0, "a1")
    m.restart()
    again("the modem", "a1")
    b.active(0, "a2")
    os.kill(b.worker(), signal.SIGKILL)
    again("the worker", "a2")
    b.active(0, "a3")
    pids = b.process.pid, b.worker()
    for pid in pids:
        os.kill(pid, signal.SIGKILL)
    b.process.wait()
    os.unlink(f"{b.dir}/media/sim2")
    check("taken back", b.rescue() == 0 and wait(lambda: not m.clean()), m.clean())
    b.start()
    again("the service", "a3")
    b.active(0, "a4")
    p.stop(signal.SIGKILL)
    p.flow.sock.close()
    check("imsd is gone: nothing left in the modem", wait(lambda: not m.clean()), m.clean())
    p.start()
    p.flow = p.network.accept(p.at)
    reg = p.flow.until("REGISTER")
    p.flow.send(p.network.ok(reg, p.at))
    p.owner.status("yes")
    again("imsd", "a4", False)
    b.finish()


@case
def two_sims():
    """registered at once, one call at a time, in turn"""
    b = Both((0, 1))
    m = b.modem
    for r in range(2):
        for slot in (0, 1):
            p, q = b.line[slot], b.line[1 - slot]
            inv, c = b.active(slot, f"r{r}")
            q.request("INVITE", B[1 - slot].SDP % ("107 111", 107, 107, 111))
            check(f"SIM {2 - slot}: an incoming call meanwhile is refused", bool(q.flow.until("SIP/2.0 480", 3)) and not b.calls(1 - slot))
            q.tell("dial", f"q{r}", number=NUMBER)
            check(f"SIM {2 - slot}: an outgoing one, too", wait(lambda: q.states(f"q{r}")[-1:] == ["ended"]) and q.silent(0.3), q.states(f"q{r}"))
            check("the call goes on", c.speech and b.id(slot, c))
            check("over", b.bye(slot, inv) and b.over(slot, f"r{r}"))
            name, c = b.ring(1 - slot)
            check(f"SIM {2 - slot}: answered", bool(b.answer(1 - slot)) and wait(lambda: c.steps[-1:] == [6]))
            m.hang_up(1 - slot, b.id(1 - slot, c))
            q.respond(q.flow.until("BYE", 3), 200)
            check("over", b.over(1 - slot, name))
    b.line[1].owner.stop("disabled", "yes")
    check("one goes, the other stays", wait(lambda: not m.sims[1].host) and m.sims[0].reg == 2)
    # what comes for the stop, a SUBSCRIBE or REGISTER, is imsd's own matter
    reg = b.line[1].flow.until("REGISTER", 3)
    b.line[1].flow.send(b.line[1].network.ok(reg, b.line[1].at, 0))
    inv, _ = b.active(0, "z1")
    check("over", b.bye(0, inv) and b.over(0, "z1"))
    b.finish()


def main():
    for name, uid in (("imsd", B[0].UID), ("lisbon-ims", OWN)):
        try:
            pwd.getpwnam(name)
        except KeyError:
            with open("/etc/passwd", "a") as f:
                f.write(f"{name}:x:{uid}:{uid}::/:/bin/false\n")
    names = sys.argv[5:]
    for f in CASES:
        if names and f.__name__ not in names:
            continue
        print(f"{f.__name__}: {f.__doc__}", flush=True)
        start = time.monotonic()
        try:
            f()
        except Exception as e:      # noqa: BLE001 - one case must not end the others
            import traceback
            check(f"no exception: {e!r}", False, traceback.format_exc())
        for ns in ("ue", "net", "ue2", "net2"):
            for pid in B[0].sh("ip", "netns", "pids", ns, ok=False).split():
                os.kill(int(pid), signal.SIGKILL)
            B[0].sh("ip", "netns", "del", ns, ok=False)
        subprocess.run(["pkill", "-KILL", "-u", str(OWN)], check=False)
        print(f"  {time.monotonic() - start:.0f} s", flush=True)
    bad = B[0].failed + B[1].failed
    print("PASS" if not bad else f"{bad} checks failed")
    return bad != 0


if __name__ == "__main__":
    sys.exit(main())

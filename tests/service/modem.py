# SPDX-License-Identifier: GPL-3.0-or-later
"""A simulated modem behind the two devices the service opens (shim.c), with the AT side that belongs to ModemManager.

It is strict: whatever would stop the real one ends up in `stopped`, whatever it would overlook in `ignored`. Offsets and
numbers are written out here once more, apart from those of the service. What it does is what is known of the real one; that
is an assumption until a phone has shown it; the start up to the last question about the SIM has been seen on one."""

import os
import select
import socket
import struct
import threading
import time

MESSAGES = {  # number: (name, bytes of the body)
    0x186a8: ("INIT", 0xd0), 0x186ac: ("OPEN", 4), 0x186ad: ("HOST", 4), 0x186ae: ("SIM_QUERY", 4), 0x186af: ("SIM", 5),
    0x186b0: ("SIM_READ", 4), 0x186b1: ("SIM_DATA", 0x108), 0x186b6: ("PROFILE", 0xae0), 0x186b7: ("REGISTER", 0x7c),
    0x186b9: ("DEREGISTER", 0x78), 0x186ba: ("REG_STATE", 0x20), 0x186d3: ("PROGRESS", 0x228), 0x186d5: ("SPEECH", 0xc),
    0x186d6: ("OUTGOING", 0x188), 0x186d7: ("OUT_REPLY", 0x128), 0x186d8: ("CANCEL", 0xc), 0x186d9: ("OFFER", 0x108),
    0x186da: ("OFFER_REPLY", 0x88), 0x186db: ("RING", 0x208), 0x186dc: ("DROPPED", 0x80), 0x186dd: ("ANSWER", 0x80),
    0x186de: ("ANSWER_REPLY", 0x10), 0x186df: ("HANGUP", 0x80), 0x186e0: ("HANGUP_REPLY", 0x10), 0x186e1: ("HANDOVER", 8),
    0x186ea: ("SETUP", 0x9d4), 0x186eb: ("CHANGE", 0x9d0), 0x186ec: ("END", 0x9d0), 0x186f1: ("SWITCH", 0x7c),
    0x186f2: ("SWITCH_REPLY", 0x10), 0x186f7: ("END_ALL", 0x7c), 0x186f8: ("END_ALL_REPLY", 0x10), 0x18702: ("RTP_MISSING", 0x80),
    0x18708: ("RTP_ARRIVED", 0x80), 0x1870a: ("USSD", 0x498), 0x1870b: ("USSD_REPLY", 0xc), 0x1870e: ("FILTER_START", 8),
    0x1870f: ("FILTER_STOP", 8), 0x186c3: ("VOPS", 8), 0x186c4: ("OTHER", 0x40), 0x18714: ("SETTINGS", 0xd3c), 0x18716: ("DEBUG", 0x1f4), 0x18724: ("CONFLICT", 0x80), 0x18725: ("CONFLICT_REPLY", 0x10),
}
NUMBER = {name: number for number, (name, _) in MESSAGES.items()}
SIZE = {name: size for name, size in MESSAGES.values()}
OTHER_WAY = {1, 3, 6, 7, 11, 14, 23, 24, 39}      # after these the modem goes on over CS
EMERGENCY = {"112", "110", "911"}
READY, CRASHED, STOPPED, HANDSHAKE = 10, 11, 12, 9


def readable(sock):
    p = select.poll()
    p.register(sock, select.POLLIN)
    return p.poll(0)


def u32(b, at):
    return struct.unpack_from("<I", b, at)[0]


def u16(b, at):
    return struct.unpack_from("<H", b, at)[0]


class Call:
    def __init__(self, incoming=False, number=""):
        self.incoming, self.number = incoming, number
        self.waiting = not incoming      # outgoing: no answer yet
        self.emergency = False
        self.media = None                # the last block
        self.speech = 0
        self.steps = []
        self.voice = False
        self.cs = False
        self.ata = self.answered = self.hung = False


class Sim:
    """What the modem keeps for one slot."""

    def __init__(self, modem, slot):
        self.modem, self.slot, self.account = modem, slot, 2 * slot
        self.reset()

    def reset(self):
        self.host = self.reg = 0
        self.ims = True                 # AT+EIMSCFG=1,..,1; without the last field the modem never asks
        self.vops = 1
        self.kept = 0                   # settings since its start
        self.sim_read = None            # the items the host has answered
        self.mt = 0                     # as in the test of the library: 0 none, 255 refused, 256 open, or the call
        self.sequence = None
        self.number = ""
        self.filters = {}
        self.calls = {}
        self.emergency = None           # what an emergency call waits for
        self.service = None
        self.wants = True               # the conditions for a registration hold
        self.registrations = 0

    # ---- to the host

    def send(self, name, body=b"", call=None, cause=None):
        size = SIZE[name]
        b = bytearray(size)
        b[:len(body)] = body
        if not body:
            struct.pack_into("<i", b, 0, self.account)
        if call is not None:
            struct.pack_into("<I", b, 4, call)
        if cause is not None:
            struct.pack_into("<I", b, 0x7c, cause)
        self.modem.send(self.slot, name, bytes(b))

    def ask_registration(self):
        if self.host and self.sim_read == {0, 1, 2, 3} and self.reg == 0 and self.wants and self.ims and self.vops and not self.modem.deaf:
            self.reg = 1
            self.registrations += 1
            b = bytearray(b"\xa5" * SIZE["PROFILE"])
            b[0] = self.account
            struct.pack_into("<I", b, 0x8cc, 5000)
            struct.pack_into("<I", b, 0x8d8, 40)
            struct.pack_into("<I", b, 0x8dc, 5)
            b[0x91e], b[0x91f] = 240, 20
            self.send("PROFILE", bytes(b))
            self.send("SETTINGS")
            self.send("REGISTER", bytes([self.account, 3]))

    def say_vops(self):
        self.send("VOPS", struct.pack("<iI", self.account, self.vops))

    def end_registration(self):
        if self.reg:
            self.reg = 3
            self.send("DEREGISTER", bytes([self.account, 1, 2]))

    # ---- from the host

    def takes(self, name, b):
        getattr(self, "on_" + name.lower())(b)

    def on_open(self, b):
        self.modem.need(u32(b, 0) == 121, "version")
        self.reg, self.mt, self.sim_read = 0, 0, set()
        init = bytearray(SIZE["INIT"])
        struct.pack_into("<III", init, 0, 121, 1, not self.kept)
        self.kept = 1
        self.send("INIT", bytes(init))
        self.send("SIM_QUERY", b"\0")

    def on_sim(self, b):
        self.modem.need(b[0] == 1 and b[1] == 3, "SIM")
        self.sim_read = {3}             # which it wants for few networks only
        self.send("SIM_READ", b"\0")

    def on_sim_data(self, b):
        item = b[1]
        self.modem.need(item < 4, "SIM item")
        if item == 0:
            self.modem.need(b[0] == 1 and b[3] in (2, 3) and b[8:8 + b[4]].isdigit() and b[4] == 15, "IMSI")
        self.sim_read.add(item)
        rest = {0, 1, 2, 3} - self.sim_read
        if rest:
            self.send("SIM_READ", bytes([min(rest)]))
        else:
            self.ask_registration()

    def on_host(self, b):
        self.host = u32(b, 0)
        if self.host:
            self.say_vops()
            self.send("SETTINGS")
            self.send("DEBUG")
            self.ask_registration()
        else:
            if self.reg:
                self.end_registration()

    def on_reg_state(self, b):
        account, state = b[0], b[1]
        if account == self.account + 1:
            self.modem.need(state == 0, "emergency registration accepted")
            if self.emergency == "register":
                self.goes_cs("112", "register")
            return
        self.modem.need(account == self.account, "account")
        if state == 0:
            self.reg = 0
        elif self.reg == 3:
            self.send("DEREGISTER", bytes([self.account, 1, 2]))
        elif (self.reg, state) in ((0, 2), (0, 3), (1, 3), (2, 1)):
            self.modem.die(f"registration {state} in state {self.reg}")
        else:
            self.reg = state
            self.access = b[0xc]
            if state == 2:
                self.service = u32(b, 0x10)
                self.modem.need(u32(b, 4) == 200 and b[0xc] in (3, 4, 5) and b[0xf] == 1 and self.service == 1, "registration fields")
                self.modem.urc(self.slot, "+CIREGU: 1,1")

    def goes_cs(self, number, why):
        self.emergency = None if number in EMERGENCY else self.emergency
        self.modem.cs.append((self.slot, number, why, time.monotonic()))
        call = Call(number=number)
        call.waiting, call.cs = False, True
        self.modem.cs_calls.append(call)

    def on_offer(self, b):
        self.sequence = b[4]
        self.modem.need(not b[5] and not b[6] and not b[7], "offer")
        self.number = b[8:8 + 128].split(b"\0")[0].decode()
        if self.reg != 2 or self.modem.free_id(self.slot) is None:
            self.mt = 255
            self.reply_to_offer(255, 1)
            return
        self.mt = 256
        self.modem.urc(self.slot, f'+EAIC: {self.modem.free_id(self.slot)},"{self.number}",145,0,{self.sequence}')

    def reply_to_offer(self, call, failed):
        b = bytearray(SIZE["OFFER_REPLY"])
        struct.pack_into("<iIBBH", b, 0, self.account, call, self.sequence, 0, failed)
        self.send("OFFER_REPLY", bytes(b))

    def on_cancel(self, b):
        self.modem.need(u32(b, 8) in (0, 4, 13), "cause")
        if not self.mt or (self.mt < 8 and self.mt not in self.calls):
            self.modem.die("an offer taken back that is not there")
        elif self.mt < 8:
            self.over(self.mt)
        self.mt = 0
        self.sequence = None

    def known(self, b, name):
        call = u32(b, 4)
        if call not in self.calls or self.calls[call].cs:
            self.modem.die(f"{name} for call {call}, which is not there")
            return None, None
        return call, self.calls[call]

    def on_ring(self, b):
        call, c = self.known(b, "RING")
        if c:
            c.steps.append("ring")
            self.modem.urc(self.slot, "RING")

    def on_out_reply(self, b):
        call, c = self.known(b, "OUT_REPLY")
        if not c:
            return
        if not c.waiting:
            return self.modem.die("OUT_REPLY twice")
        self.modem.need(u32(b, 0) == self.account + (c.emergency == "account"), "account of the reply")
        c.waiting = False
        if not b[0xc]:
            if c.emergency:
                self.modem.wrong("an emergency call was accepted")
            return
        cause = u32(b, 8)
        self.over(call, quiet=True)
        # beside another call over IMS none but an emergency call goes the other way
        if cause in OTHER_WAY and (c.emergency or all(o.cs for o in self.calls.values())):
            self.goes_cs(c.number, "refused")
        else:
            if c.emergency:
                self.modem.lost("refused for good")
            self.modem.urc(self.slot, f"+ECPI: {call},133")

    def on_progress(self, b):
        call, step, holder = u32(b, 4), u32(b, 0x214), u32(b, 0x218)
        self.modem.need(step in (0, 2, 6, 131, 132, 133) and holder <= (2 if step == 132 else 1) and u32(b, 0x21c) == 3, "progress")
        c = self.calls.get(call)
        if not c or c.cs:
            if step != 133:
                self.modem.die(f"step {step} for call {call}, which is not there")
            return
        c.steps.append(step)
        if step == 133:
            if c.media:
                self.modem.wrong("call ended with media")
            if c.waiting and c.emergency:
                self.modem.lost("ended")
            self.over(call)
            return
        if step == 2 or (step == 132 and not holder):       # there is one voice path: from here on it is not the other call's
            for o in self.calls.values():
                if o is not c:
                    if o.speech:
                        self.modem.wrong("the voice path taken from a call that has the sound")
                    o.voice = False
        if (step == 2 and u32(b, 8)) or (step == 132 and not holder):
            if c.media:
                c.voice = True
            else:
                self.modem.wrong("voice path without media")
        self.modem.urc(self.slot, f"+ECPI: {call},{step},{u32(b, 8)},1,{int(c.incoming)},0")

    def over(self, call, quiet=False):
        c = self.calls.pop(call)
        if self.modem.waits == (self.slot, call):
            self.modem.waits = None
        if not quiet:
            self.modem.urc(self.slot, f"+ECPI: {call},133")

    def on_speech(self, b):
        call, c = self.known(b, "SPEECH")
        if c:
            c.speech = u32(b, 8)
            if sum(bool(o.speech) for o in self.calls.values()) > 1:
                self.modem.wrong("two calls with the sound")

    def on_answer_reply(self, b):
        call, c = self.known(b, "ANSWER_REPLY")
        if c:
            if not c.ata:
                self.modem.wrong("an answer nobody waits for")
            c.ata, c.answered = False, True
            self.modem.urc(self.slot, "OK")

    def on_hangup_reply(self, b):
        self.modem.urc(self.slot, "OK")

    def on_filter_start(self, b):
        ebi = u32(b, 4)
        self.modem.need(b[0] == 2 and 5 <= ebi <= 15, "filter")
        if ebi in self.filters:
            self.modem.wrong("filter twice")
        self.filters[ebi] = True

    def on_filter_stop(self, b):
        ebi = u32(b, 4)
        self.modem.need(b[0] == 2 and 5 <= ebi <= 15, "filter")
        if not self.filters.pop(ebi, None):
            self.modem.wrong("no such filter")
        if self.host and sum(bool(c.media) and not c.media["wlan"] and c.media["bearer"] == ebi for c in self.calls.values()) > 1:
            self.modem.wrong("a filter ends that another call needs")

    def media(self, p, setup):
        m = p[0x20:]
        v6 = m[0x78]
        out = {
            "call": u32(p, 0), "sid": u32(p, 4), "bearer": u32(p, 0xc), "groups": u32(p, 0x18), "default": u32(p, 0x1c),
            "wlan": u16(p, 0x14),
            "local": socket.inet_ntop(socket.AF_INET6 if v6 else socket.AF_INET, m[0:16 if v6 else 4]),
            "remote": socket.inet_ntop(socket.AF_INET6 if v6 else socket.AF_INET, m[0x24:0x24 + (16 if v6 else 4)]),
            "as": u32(m, 0x10), "rs": u32(m, 0x14), "rr": u32(m, 0x18), "rport": u16(m, 0x1c), "rrtcp": u16(m, 0x1e),
            "lrtcp": u16(m, 0x20), "port": u16(m, 0x22), "direction": m[0x79], "interval": u32(m, 0x7c), "dscp": u32(m, 0x80),
            "priority": u32(m, 0x88), "codec": m[0x90], "pt": m[0x91], "clock": m[0x92], "dtmf": (m[0x93], m[0x94], m[0x95]),
            "ptime": u32(m, 0x9c), "maxptime": u32(m, 0xa0), "modes": tuple(m[0xa4:0xb4].split(b"\xff")[0]), "octet": m[0xb4],
            "list": [(m[0x1d4 + 92 * i], m[0x1d5 + 92 * i]) for i in range(u32(m, 0x1d0))],
        }
        self.modem.need(out["wlan"] < 2 and (out["wlan"] or all(5 <= out[k] <= 15 for k in ("bearer", "default"))), "bearer of the media")
        self.modem.need(out["ptime"] % 20 == 0 and 20 <= out["ptime"] < 280 and out["codec"] in (1, 2) and m[0x128] and out["sid"] >= 1,
                        "media")
        if setup:
            out["pcscf"] = p[0x974:0x984]
            out["dev"] = p[0x984:0x994].split(b"\0")[0].decode()
            self.modem.need(any(out["pcscf"]) and out["dev"] and u32(p, 0x970) == (2 if v6 else 1), "P-CSCF")
        return out

    def on_setup(self, b):
        self.modem.need(u32(b, 0) > 1700000000, "time")
        m = self.media(b[4:], True)
        c = self.calls.get(m["call"])
        if not c or c.media or not (m["wlan"] or m["bearer"] in self.filters):
            return self.modem.wrong(f"media setup for call {m['call']}")
        c.media = m

    def on_change(self, b):
        m = self.media(b, False)
        c = self.calls.get(m["call"])
        if not c or not c.media:
            return self.modem.wrong("change without media")
        groups = {"direction": 2, "codec": 0x20, "pt": 0x20, "modes": 0x20, "dtmf": 0x10, "remote": 1, "rport": 1, "port": 1, "wlan": 0x40}
        for key, group in groups.items():
            if m[key] != c.media[key] and not m["groups"] & group:
                self.modem.wrong(f"change of {key} without its group")
        if not m["wlan"] and m["bearer"] not in self.filters:
            self.modem.wrong("no filter for the bearer")
        c.media = {**c.media, **m}

    def on_end(self, b):
        c = self.calls.get(u32(b, 0))
        if c:
            c.media, c.voice = None, False

    def on_conflict_reply(self, b):
        if self.emergency == "conflict":
            self.goes_cs(self.modem.dialled, "conflict")

    def on_switch_reply(self, b):
        self.modem.urc(self.slot, "OK" if not u32(b, 8) else "ERROR")

    on_end_all_reply = on_switch_reply

    def on_ussd_reply(self, b):
        self.modem.need(u32(b, 4) == 1, "service code")
        self.modem.urc(self.slot, "USSD over CS")


class Modem:
    def __init__(self, directory):
        self.dir = directory
        self.lock = threading.RLock()
        self.sims = [Sim(self, 0), Sim(self, 1)]
        self.stopped, self.ignored, self.lost_calls = [], [], []
        self.log = []                  # (time, direction, slot, name, body)
        self.urcs = []                 # (slot, text)
        self.cs, self.cs_calls = [], []
        self.waits = None              # the call whose answer the AT channel waits for
        self.dialled = ""
        self.deaf = False              # never asks for a registration
        self.silent = False            # answers nothing at all
        self.full = False
        self.fragile = ""              # the message that stops it
        self.approve = True            # the AT side answers +EAIC by itself: True, False (refuses), None (does nothing)
        self.boot = 1
        self.state = READY
        self.port = None
        self.watchers = []
        self.queue = []                # frames nobody has read yet
        self.opened = 0
        self.excused = False
        self.listeners = [self.listen("imsc"), self.listen("state")]
        self.running = True
        self.thread = threading.Thread(target=self.run, daemon=True)
        self.thread.start()

    def listen(self, name):
        s = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
        s.bind(f"{self.dir}/{name}")
        s.listen(8)
        return s

    def die(self, why):
        self.stopped.append(why)

    def wrong(self, why):
        self.ignored.append(why)

    def lost(self, why):
        self.lost_calls.append((why, self.excused))

    def need(self, good, what):
        if not good:
            self.die(f"wrong {what}")

    def urc(self, slot, text):
        self.urcs.append((slot, text))
        if text.startswith("+EAIC: ") and self.approve is not None:
            call, sequence = int(text[7]), int(text.rsplit(",", 1)[1])
            self.eaic(slot, 0 if self.approve else 1, call, sequence)

    def free_id(self, slot):
        return next((i for i in range(1, 8) if i not in self.sims[slot].calls), None)

    # ---- the devices

    def send(self, slot, name, body):
        if self.state != READY or self.silent:
            return
        frame = struct.pack("<IHBBIIII", NUMBER[name], len(self.log) & 0xffff, 0, 0, slot, 0, len(body), 0).ljust(64, b"\0") + body
        frame = frame.ljust(0xd80, b"\xa5")     # always the whole length
        self.log.append((time.monotonic(), "->", slot, name, body))
        if self.port:
            try:
                self.port.send(frame)
                return
            except OSError:
                pass
        # nobody has the device open: the kernel drops it
        self.excused = True

    def event(self, sock, kind):
        try:
            sock.send(struct.pack("<qqii32s", 1700000000 + self.boot, 5, 0, kind, b"----"))
        except OSError:
            self.watchers.remove(sock)      # it was closed
            sock.close()

    def run(self):
        poller = select.poll()
        for s in self.listeners:
            poller.register(s, select.POLLIN)
        while self.running:
            for fd, events in poller.poll(200):
                with self.lock:
                    if fd == self.listeners[0].fileno():
                        c, _ = self.listeners[0].accept()
                        if self.port:
                            c.send(b"n")
                            c.close()
                            continue
                        c.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 1 << 20)
                        try:
                            c.send(b"y")
                        except OSError:
                            c.close()
                            continue
                        self.port = c
                        self.opened += 1
                        poller.register(c, select.POLLIN)
                    elif fd == self.listeners[1].fileno():
                        c, _ = self.listeners[1].accept()
                        try:
                            c.send(b"y")
                        except OSError:         # ended in between
                            c.close()
                            continue
                        self.watchers.append(c)
                        self.event(c, self.state)
                    elif self.port and fd == self.port.fileno():
                        if self.full:
                            time.sleep(0.01)
                            continue
                        try:
                            frame = self.port.recv(4096, socket.MSG_DONTWAIT)
                        except BlockingIOError:         # restart() was faster
                            continue
                        except ConnectionResetError:    # closed with something unread: what was written before still counts
                            continue
                        except OSError:
                            frame = b""
                        if not frame:
                            poller.unregister(fd)
                            self.port.close()
                            self.port = None
                            continue
                        self.takes(frame)

    def takes(self, frame):
        if self.state != READY:
            return
        number, _, target, flag, slot, zero, size, data = struct.unpack_from("<IHBBIIII", frame)
        if len(frame) != 0xd80 or target != 2 or slot > 1 or data or zero or flag or number not in MESSAGES:
            return self.die("frame")
        name, want = MESSAGES[number]
        if size != want or any(frame[64 + size:]):
            return self.die(f"length of {name}")
        body = frame[64:64 + size]
        self.log.append((time.monotonic(), "<-", slot, name, body))
        if name == self.fragile:
            self.state = CRASHED        # what else is on its way is lost
            threading.Thread(target=self.restart, daemon=True).start()
        elif not self.silent:
            self.sims[slot].takes(name, body)

    def restart(self, down=0.05):
        with self.lock:
            self.state = CRASHED
            for w in list(self.watchers):
                self.event(w, CRASHED)
            for s in self.sims:
                s.reset()
            self.cs_calls.clear()
        time.sleep(down)
        with self.lock:
            # what was written to the old one never reaches the new one
            while self.port and readable(self.port):
                try:
                    if not self.port.recv(4096):
                        break
                except OSError:
                    break
            self.boot += 1
            self.state = READY
            for w in list(self.watchers):
                self.event(w, READY)

    def close(self):
        self.running = False
        self.thread.join()
        for s in self.listeners + self.watchers + ([self.port] if self.port else []):
            s.close()

    # ---- the AT side

    def eaic(self, slot, refuse, call, sequence):
        with self.lock:
            s = self.sims[slot]
            if s.mt != 256 or s.sequence != sequence:
                # call control has forgotten it, the other part has not: it still answers
                if s.sequence != sequence:
                    return False
            if refuse:
                if s.mt == 256:
                    s.mt = 255
                s.reply_to_offer(255, 1)
                return True
            if s.mt == 256:
                s.mt = call
            s.calls[call] = Call(True, s.number)
            s.reply_to_offer(call, 0)
            return True

    def dial(self, slot, number, mark=None):
        """ATD. mark: how an emergency call shows: account, mode, register, None (only the number), cs (not at all)"""
        with self.lock:
            s = self.sims[slot]
            emergency = number in EMERGENCY
            self.dialled = number
            if emergency and mark == "conflict":
                s.emergency = "conflict"
                s.send("CONFLICT", call=1)
                return
            if (emergency and mark == "cs") or not s.host or (s.reg != 2 and mark != "register"):
                return s.goes_cs(number, "by itself")
            if emergency and mark == "register":
                s.emergency = "register"
                s.send("REGISTER", bytes([s.account + 1, 3]))
                return
            call = self.free_id(slot)
            if call is None:
                return
            c = s.calls[call] = Call(number=number)
            c.emergency = (mark or "number") if emergency else False
            b = bytearray(SIZE["OUTGOING"])
            b[:len(number)] = number.encode()
            struct.pack_into("<iI", b, 0x80, s.account + (mark == "account"), call)
            b[0x89] = 81 if mark == "mode" else 0
            self.urc(slot, f"+ECPI: {call},130")
            s.send("OUTGOING", bytes(b))

    def ata(self, slot):
        with self.lock:
            s = self.sims[slot]
            if any(c.incoming and not c.steps for c in s.calls.values()):
                return                          # ATA fails: nobody has been told of a call
            for call, c in s.calls.items():
                if c.incoming and c.steps and not c.answered:       # known on the AT channel, and that is before it rings
                    c.ata = True
                    self.waits = (slot, call)
            s.send("ANSWER", call=255, cause=0)

    def hang_up(self, slot, call):
        with self.lock:
            s = self.sims[slot]
            if call in s.calls:
                self.waits = (slot, call)
                s.calls[call].hung = True
                s.send("HANGUP", call=call, cause=0)

    def drop(self, slot, call):
        with self.lock:
            self.sims[slot].send("DROPPED", call=call, cause=8)

    def handover(self, slot, status):
        with self.lock:
            s = self.sims[slot]
            s.send("HANDOVER", struct.pack("<iI", s.account, status))
            if status == 1:
                self.cs_calls += s.calls.values()
                s.calls = {}

    def forget_filters(self, slot):
        self.sims[slot].filters.clear()

    # ---- for the tests

    def names(self, slot=None, direction="<-", since=0):
        with self.lock:
            return [name for t, d, s, name, _ in self.log if d == direction and (slot is None or s == slot) and t >= since]

    def clean(self):
        """What must be true when nobody serves the modem any more."""
        with self.lock:
            left = []
            for s in self.sims:
                if s.host or s.reg == 2 or s.calls or s.filters or s.emergency:
                    left.append((s.slot, s.host, s.reg, list(s.calls), list(s.filters), s.emergency))
            return left

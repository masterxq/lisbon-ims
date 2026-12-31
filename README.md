# lisbon-ims

Adapter between an IMS service on the host and the call and media control of the modem on the Motorola Moto G60s
(lisbon, MediaTek MT6785). SIP and SDP run on the host; RTP, jitter buffer and speech codecs run in the modem, which
is told about calls and negotiated media over the CCCI port `/dev/ccci_imsc`.

**State: calls work on a phone**, over LTE and over WLAN, in both directions, with sound, out of sleep, and two at a time on one SIM.
The handover of a running call to the circuit switched network has only seen a simulated modem, and no emergency call has been made
on a phone.

## What runs

`lisbon-ims` is the only user of `/dev/ccci_imsc`. imsd connects to `/run/imsd-media/sim1` and `sim2`, one socket for each SIM;
the messages are described in imsd (`interfaces/Imsd-Media.cppm`), what becomes of them here in [src/slot.h](src/slot.h).

- Without imsd, or before imsd is registered with a network, the port is open and the modem hears nothing. All calls are made by
  the modem alone, as without the service.
- With a registration the modem is told that there is call control on the host, and asks for a registration of its own. Once it
  has that, imsd hears `ready`. When any of it ends, everything is taken back from the modem.
- The modem asks only if IMS is switched on in it, which is up to whoever has its AT channel (ModemManager): `AT+EIMSCFG` with voice
  over LTE, the first field, and IMS altogether, the last one, both 1. It answers with `+EIMS: 1`.
- It also asks only for operators it knows, which are few. Others have to be in its setting `mncmcc_whitelist`, for each SIM slot:
  `AT+ECFGSET="mncmcc_whitelist","112233262"` is one entry (`1`, `1`), an MNC of 2 digits (`2`, `23`) and an MCC of 3 (`3`, `262`).
- The log says what is most likely missing if no request comes within 15 s; a later one is served all the same.
- Two voice calls on one SIM, and none on the other one meanwhile. AMR and AMR-WB. The modem has one voice path, so one of the two
  has the sound and the other one is on hold; it answers "the call that rings" without a name, so only one may ring. A second one is
  taken beside one that is answered, dialled beside one on hold, and has the sound only once the other one is held or over.
- Two processes: a worker, and a guard that has the port open as well. If the worker ends or hangs (3 s at most), the guard
  answers what is left, takes everything back and starts a new one. If both are gone, `lisbon-ims --rescue` does it, which the
  unit runs after every end.
- What the modem was told is noted in `/run/lisbon-ims/note` before it is told. The note belongs to one start of the modem.
- A modem that stops while it has something of ours is told the same once more, then after a minute, after ten, and then not
  before the phone is started anew: while it starts there are no calls at all.
- No wake-ups: timers do not run while the phone sleeps, and none runs without a call or a start.
- The log names messages, call ids and states, never a number, an identity or an address.

## Calls over WLAN

The voice stays in the modem there, too, with the same codecs, jitter buffer and echo cancellation. Two things are different:

- imsd says `access=wlan` in `session` or `bearer`. The registration in the modem then has the access WLAN, and the media have neither
  a bearer nor a filter. If the access changes in a call, both are told to the modem and the stream goes on; back on the mobile
  network it waits for the bearer first. Without `access` all is as it was.
- `lisbon-wlan`, a process and an account of its own, carries the packets between `/dev/ccci_imsa` and UDP sockets on the address
  of the tunnel ([src/imsa.h](src/imsa.h)), and passes the modem's orders for tunnels on `/dev/ccci_woa` to the service that builds them
  ([src/woa.h](src/woa.h)). That one is part of imsd, has a socket for each SIM in `/run/imsd-tunnel` and knows nothing of the modem.

The modem orders a tunnel when a connection is asked for that is better over WLAN, and also when one that stands on the mobile network
would be: then the tunnel has to have the same address, or the connection stays where it is. The modem takes it back by itself. If no
such connection is asked for while the tunnel stands, there are no orders, and the voice does not need any.
It does so only if it thinks well of the WLAN, which it hears on its AT channel, from ModemManager. The setting there that allows calls over
WLAN alone (`AT+EWFCP=3`) must never be used: it forbids the circuit switched network, which emergency calls need.

If `lisbon-wlan` ends, only calls over WLAN are affected. The next one tells the modem which tunnels are over, and goes on with the
voice of a running call.

## Parts

- [src/imsc.h](src/imsc.h), `imsc_decode()`: checks one frame of either direction strictly and turns it into an event.
  The header describes the frame and the media block.
- [src/session.h](src/session.h), `ims_session_*()`: what the modem knows about one SIM slot and its calls.
  It takes the events of both directions and refuses what does not fit: an old generation, a foreign slot, late or double
  answers, media without a call, a voice path without media. `ims_session_may_send()` says whether a message may go out,
  `ims_session_due()` gives the next message that has to be sent, complete.
- `ims_session_note()` and `ims_rescue()`, same header: a note of 64 bits about what the modem still holds, and what has to
  be sent when the process that had the session has died or hangs.

What it takes care of:

- The call id comes from the modem alone, never from a SIP dialog or a counter in the transport.
- Several messages about an unknown call id or with an undefined value stop the modem. They are refused before they are sent.
- The modem gives the id of a call to the next one as soon as it was told that the call has ended, and stops if it was not.
  So every call has a way out in a fixed order that does not wait for the network.
- The modem does not confirm media control. The state says what the modem was told, not that voice flows.
- Emergency calls never go over IMS. The modem may offer one all the same and waits for an answer, so in every state the
  first thing due is to say that nobody is registered for it, or to refuse the call with the cause after which the modem
  makes it over the circuit switched network. An emergency call is recognised by its account, its mode (an unknown one
  counts) or its number, from a list of its own and that of imsd. Every other call that imsd has not announced goes the same way.
- Video, text and conferences are refused.
- Calls and the host state in the modem survive the end of the process. The start clears all call ids before call control
  is announced, and does not answer calls that may have been hit by that.
- During a handover to the circuit switched network (SRVCC) the call stays the same one; nothing new is started for it, and
  after the handover only its media may be ended. Then the start is repeated.
- After a reset of the modem everything is dropped and starts with a new generation.
- Numbers, identities, texts, cell and location are never copied out of a frame.

Whoever uses it is the only user of `/dev/ccci_imsc`. The sound of the phone (`/dev/ccci_aud`), the SIM and dialling
belong to other services.

## Locked fields

Only confirmed values pass. A field with another value, or one whose meaning is not confirmed, sets a bit (`IMSC_LOCK_*`), and
`ims_session_may_send()` refuses such a message. The service encodes a message, decodes the finished frame and judges that.
DSCP, priority and RTCP interval of the media are the ones the modem names in the profile of the SIM; they are in the log. Still
locked altogether are SIP status messages, the list of calls for a handover, video and text.

## Emergency calls

They never go over IMS. Known gaps, all of them short: if a process dies exactly between noting an answer and writing it, or if
both processes die at once with a call waiting, that call can only be ended, and the user has to dial again; that call goes the
other way. While the worker hangs, an emergency call waits for up to 3 s. A message to a call that crosses its handover cannot be
taken back.

## Building

    make && make check && make check-service && make check-wlan

`check` needs a C compiler with the address and undefined behaviour sanitizers and uses made up frames only. `check-service` runs the
program against a simulated modem and imsd (`tests/service`) and needs python3; `CASES="hold storm"` picks some. `storm` does
everything at random, `STORM=600 SEED=1` for longer. The case `pairs` does the
same with two calls that make sense, over LTE and WLAN (`PAIRS=600`). `tests/service/with-imsd.py` puts the real imsd and the network of its test bench in
place of the scripted one, with two SIMs; it needs root in a virtual machine.

`make install DESTDIR=...` puts the program, the unit, the account and the udev rules in place. Nothing is enabled by that.

## License

GPL-3.0-or-later.

Parts of this project were written with the help of an AI assistant.

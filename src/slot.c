/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "slot.h"

#include <arpa/inet.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* ms */
#define VERSIONS_LIMIT	5000	/* the modem answers IMSC_OPEN at once */
#define OFFER_LIMIT	3500	/* imsd gives up after 4 s; ModemManager has to approve the call meanwhile */
#define DIAL_LIMIT	4000	/* from `leg` to the call of the modem */
#define BEARER_LIMIT	1500	/* the network sets up the bearer for the voice around the answer */
#define ANSWER_LIMIT	6000	/* the AT channel waits for the answer to the user's one */
#define ASK_LIMIT	15000	/* only for the log: the modem does not ask for a registration */
#define RETRY_FIRST	5000
#define RETRY_LAST	300000

/* Emergency numbers a phone always knows (TS 22.101), whatever the lists of network and SIM say. */
#define EMERGENCY_NUMBERS "112,911,110,118,119,000,08,999"

enum plan {
	NO_CALL,
	DIAL_WAITS,		/* outgoing: `leg` said, the modem has not reported the call yet */
	OFFER_WAITS,		/* incoming: the modem has not answered yet */
	BOUND,			/* both sides have the call */
	LEAVES,			/* imsd was told that it is over, and has not confirmed it */
	MOVED,			/* circuit switched, the modem looks after it; until the modem registers anew */
};

struct wish {			/* the media as imsd wants them */
	int there;
	int held;		/* by the user here */
	int away;		/* held by the other side */
	struct imsc_media media;
};

struct call {
	enum plan plan;
	int at;				/* which one of the session, -1 none */
	char name[17];
	int incoming;
	char number[48];
	uint64_t dial_by, bearer_by, answer_by;
	int told_answered;
	int rings, active;		/* imsd's word */
	struct wish wish;
	int sent_ringing, sent_tone, sent_active;
	enum { NOT_HELD, HELD_HERE, HELD_AWAY } sent_hold;
};

#define FOR_CALLS(c, s)	for (struct call *c = (s)->calls; c < (s)->calls + IMS_CALLS; c++)

struct ims_slot {
	unsigned int index;
	struct ims_keep *keep;
	struct ims_io io;
	struct ims_slot *other;
	unsigned long mistakes;
	uint32_t unknown[4];		/* messages without a use here, logged once */
	int network_voice;		/* as the modem reported it: 0 not yet, 1 no, 2 yes */
	uint8_t items;			/* bits: the modem asked for these of the SIM */

	/* the channel */
	int connected, greeted;
	char generation[24];
	char device[16];
	char subscriber[16];
	unsigned int mnc_digits;
	int ipv6;
	uint8_t local[16], pcscf[16];
	char emergency[256];
	uint8_t bearer, voice_bearer;	/* EBI, 0 not known */
	uint8_t wlan;			/* imsd: the registration goes over WLAN */
	int registered;			/* imsd, at the network */
	int told_ready;

	/* the modem */
	int up;
	int open;			/* there is a session */
	int blocked;			/* not before the next generation of imsd */
	uint64_t retry_at, retry;
	uint64_t hold;			/* slot_hold() */
	uint64_t clear_at, clear_pause;	/* something is left that the modem did not take back */
	uint64_t ask_by;
	uint64_t epoch;
	uint32_t sequence;
	struct ims_session s;

	struct call calls[IMS_CALLS];
};

/* ---- the log ---- */

static void say(const struct ims_io *io, unsigned int slot, const char *format, ...)
{
	char text[256];
	va_list ap;

	va_start(ap, format);
	vsnprintf(text, sizeof(text), format, ap);
	va_end(ap);
	io->log(io->ctx, slot, text);
}

static const char *name(uint32_t type)
{
	switch (type) {
	case IMSC_VERSIONS: return "versions";
	case IMSC_OPEN: return "open";
	case IMSC_HOST_STATE: return "host state";
	case IMSC_CARD_QUERY: return "SIM query";
	case IMSC_CARD: return "SIM";
	case IMSC_CARD_READ: return "SIM read";
	case IMSC_CARD_DATA: return "SIM data";
	case IMSC_PROFILE: return "profile";
	case IMSC_REGISTER: return "register";
	case IMSC_DEREGISTER: return "deregister";
	case IMSC_REGISTRATION: return "registration";
	case IMSC_PROGRESS: return "progress";
	case IMSC_SIP_STATUS: return "SIP status";
	case IMSC_SPEECH: return "speech";
	case IMSC_OUTGOING: return "outgoing";
	case IMSC_OUTGOING_REPLY: return "outgoing reply";
	case IMSC_INCOMING_CANCEL: return "offer taken back";
	case IMSC_INCOMING_OFFER: return "offer";
	case IMSC_INCOMING_REPLY: return "offer reply";
	case IMSC_INCOMING_RING: return "ring";
	case IMSC_DROPPED: return "dropped";
	case IMSC_ANSWER: return "answer";
	case IMSC_ANSWER_REPLY: return "answer reply";
	case IMSC_HANGUP: return "hang up";
	case IMSC_HANGUP_REPLY: return "hang up reply";
	case IMSC_HANDOVER: return "handover";
	case IMSC_MEDIA_SETUP: return "media setup";
	case IMSC_MEDIA_CHANGE: return "media change";
	case IMSC_MEDIA_END: return "media end";
	case IMSC_CALLS_SWITCH: return "switch calls";
	case IMSC_END_WAITING: return "end waiting";
	case IMSC_END_ACTIVE: return "end active";
	case IMSC_END_ALL: return "end all";
	case IMSC_ATH: return "ATH";
	case IMSC_RTP_MISSING: return "RTP missing";
	case IMSC_RTP_ARRIVED: return "RTP arrived";
	case IMSC_USSD: return "service code";
	case IMSC_FILTER_START: return "filter start";
	case IMSC_FILTER_STOP: return "filter stop";
	case IMSC_CONFLICT: return "conflict";
	case IMSC_CONFLICT_REPLY: return "conflict reply";
	default: return "supplementary reply";
	}
}

/* one line for each message; nothing in an event names a person or a place */
static void trace(const struct ims_io *io, const struct imsc_event *ev, const char *extra)
{
	char text[200];
	size_t n = 0;

#define ADD(...) do { if (n < sizeof(text)) n += snprintf(text + n, sizeof(text) - n, __VA_ARGS__); } while (0)
	ADD("modem %s %s", ev->dir == IMSC_TO_MODEM ? "<-" : "->", name(ev->type));
	if (ev->account & 1)
		ADD(", emergency account");
	if (ev->call != IMSC_NO_CALL)
		ADD(", call %u", ev->call);
	switch (ev->type) {
	case IMSC_HOST_STATE:
	case IMSC_SPEECH:
		ADD(" %u", ev->on);
		break;
	case IMSC_CARD_READ:
	case IMSC_CARD_DATA:
		ADD(" item %u", ev->item);
		break;
	case IMSC_REGISTER:
		ADD(", access %u", ev->access);
		break;
	case IMSC_DEREGISTER:
		ADD(", reason %u", ev->reason);
		break;
	case IMSC_REGISTRATION:
		ADD(" %u, access %u", ev->registration, ev->access);
		break;
	case IMSC_PROGRESS:
		ADD(" step %u tone %u holder %u", ev->step, ev->network_tone, ev->holder);
		break;
	case IMSC_OUTGOING:
		ADD(", mode %u", ev->mode);
		break;
	case IMSC_INCOMING_OFFER:
	case IMSC_INCOMING_REPLY:
	case IMSC_INCOMING_CANCEL:
		ADD(", sequence %u", ev->sequence);
		break;
	case IMSC_HANDOVER:
		ADD(" status %u", ev->handover);
		break;
	case IMSC_FILTER_START:
	case IMSC_FILTER_STOP:
		ADD(" bearer %u", ev->bearer);
		break;
	case IMSC_MEDIA_SETUP:
	case IMSC_MEDIA_CHANGE:
		ADD(" groups 0x%x direction %u codec %u bearers %u/%u", ev->media.groups, ev->media.direction, ev->media.send.codec,
		    ev->media.voice_bearer, ev->media.default_bearer);
		break;
	default:
		break;
	}
	if (ev->failed)
		ADD(", refused");
	if (ev->cause)
		ADD(", cause %u", ev->cause);
	if (ev->sip_status)
		ADD(", SIP %u", ev->sip_status);
	if (ev->locked && (ev->dir == IMSC_FROM_MODEM || extra))
		ADD(", unusual fields 0x%x", ev->locked);
	if (extra)
		ADD(": %s", extra);
#undef ADD
	io->log(io->ctx, ev->slot, text);
}

/* ---- without a session ---- */

static void keep_note(struct ims_keep *k, uint64_t note)
{
	__atomic_store_n(&k->note, note, __ATOMIC_SEQ_CST);
}

static void keep_writing(struct ims_keep *k, uint32_t type)
{
	__atomic_store_n(&k->writing, type, __ATOMIC_SEQ_CST);
}

static void keep_live(struct ims_keep *k, uint32_t live)
{
	__atomic_store_n(&k->live, live, __ATOMIC_SEQ_CST);
}

/* The note with the frame in it. At every moment either the frame is still to be added, or `next` is right, or the note. */
static void keep_frame_noted(struct ims_keep *k, uint64_t note)
{
	__atomic_store_n(&k->next, note, __ATOMIC_SEQ_CST);
	__atomic_store_n(&k->frame, IMS_FRAME_NOTING, __ATOMIC_SEQ_CST);
	keep_note(k, note);
	__atomic_store_n(&k->frame, IMS_FRAME_NONE, __ATOMIC_SEQ_CST);
}

/* The note is `maybe` only while the write is under way, and `before` again if it failed. */
static int write_noted(const struct ims_io *io, struct ims_keep *k, const uint8_t *frame, uint64_t before, uint64_t maybe)
{
	int error;

	for (int i = 0; !io->ready(io->ctx, i); i++) {
		keep_writing(k, frame[0] | frame[1] << 8 | frame[2] << 16);
		keep_note(k, maybe);
		error = io->write(io->ctx, frame);
		if (error)
			keep_note(k, before);
		keep_writing(k, 0);
		if (!error)
			return 0;
		if (error < 0)
			break;
	}
	return -1;
}

static int write_plain(const struct ims_io *io, struct ims_keep *k, const struct imsc_event *ev, uint64_t before, uint64_t maybe)
{
	uint8_t frame[IMSC_FRAME_MAX];
	int error;

	if (imsc_encode(ev, NULL, frame)) {
		trace(io, ev, "cannot be written");
		return 0;	/* the others still have to go out */
	}
	error = write_noted(io, k, frame, before, maybe);
	trace(io, ev, error ? "the modem does not take it" : NULL);
	return error;
}

int ims_keep_needed(const struct ims_keep *k)
{
	return k->live || ims_note_open(k->note);
}

int ims_keep_rescue(struct ims_keep *k, unsigned int slot, const struct ims_io *io, int closed)
{
	struct imsc_event out[IMS_RESCUE_MAX];
	uint64_t before = k->note | (closed ? IMS_NOTE_CLOSED : 0), after = before;
	int n = ims_rescue(&after, slot, out), begun = 0;

	if (k->writing) {
		say(io, slot, "it ended while it wrote: %s. A call that waits for that ends", name(k->writing));
		keep_writing(k, 0);
	}
	keep_note(k, before);
	keep_live(k, 1);
	for (int i = 0; i < n; i++)
		if (out[i].type == IMSC_REGISTRATION)
			begun = i + 1;
	for (int i = 0; i < n; i++) {
		/* calls no note names are ended by every id there is; those of before have to be read by then, and there are no new ones */
		if (i == begun && ims_note_unknown(before) && io->unread && io->unread(io->ctx)) {
			keep_note(k, ims_rescue_left(before, after, out, n, i));
			return 1;
		}
		if (write_plain(io, k, &out[i], ims_rescue_left(before, after, out, n, i), ims_rescue_left(before, after, out, n, i + 1)))
			return -1;
	}
	keep_note(k, after);
	keep_live(k, 0);
	return 0;
}

static int salvage(const uint8_t *f, size_t len, struct imsc_event *ev);

/* 0 if it means something */
static int add(struct ims_keep *k, unsigned int slot, const struct ims_io *io, const void *frame, size_t len, struct imsc_event *ev)
{
	struct imsc_event answer;
	uint32_t live = k->live;
	int due;

	if (imsc_decode(IMSC_FROM_MODEM, frame, len, ev) && !salvage(frame, len, ev))
		return -1;
	due = ims_answer(ev, &answer);
	if (due)		/* no note says so: ims_keep_rescue() gives the answer if this process does not get to it */
		keep_live(k, 1);
	keep_frame_noted(k, ims_note_add(k->note, slot, ev));
	trace(io, ev, "nobody serves it");
	if (due && !write_plain(io, k, &answer, k->note, k->note))
		keep_live(k, live);
	return 0;
}

void ims_keep_add(struct ims_keep *k, unsigned int slot, const struct ims_io *io, const void *frame, size_t len)
{
	struct imsc_event ev;

	if (!add(k, slot, io, frame, len, &ev) && (ev.type == IMSC_REGISTER || ev.type == IMSC_OUTGOING))
		keep_live(k, 1);
}

void ims_keep_resume(struct ims_keep *k, unsigned int slot, const struct ims_io *io, const void *frame, size_t len)
{
	if (k->frame == IMS_FRAME_NOTING)
		keep_frame_noted(k, k->next);
	else if (k->frame == IMS_FRAME_READ)
		ims_keep_add(k, slot, io, frame, len);
	__atomic_store_n(&k->frame, IMS_FRAME_NONE, __ATOMIC_SEQ_CST);
}

int ims_keep_frame(struct ims_keep *k, unsigned int slot, const struct ims_io *io, const void *frame, size_t len)
{
	struct imsc_event ev;

	if (add(k, slot, io, frame, len, &ev))
		return 0;
	if (ev.type == IMSC_REGISTER || ev.type == IMSC_OUTGOING || (ev.type == IMSC_INCOMING_REPLY && !ev.failed))
		return ims_keep_rescue(k, slot, io, 0);
	return 0;
}

/* ---- the channel ---- */

static void tell(struct ims_slot *s, const char *type, const char *format, ...)
{
	char text[512];
	va_list ap;
	int n;

	if (!s->connected)
		return;
	n = snprintf(text, sizeof(text), "imsd-media 1 %s %u %s\n", type, s->index + 1,
		     *s->generation && strcmp(type, "hello") ? s->generation : "0");
	if (format) {
		va_start(ap, format);
		n += vsnprintf(text + n, sizeof(text) - n, format, ap);
		va_end(ap);
	}
	if (n < (int)sizeof(text))
		s->io.tell(s->io.ctx, s->index, text, n);
}

static void tell_call(struct ims_slot *s, const struct call *c, const char *type)
{
	say(&s->io, s->index, "imsd <- %s", type);
	tell(s, type, "call=%s\n", c->name);
}

#define KEYS 40
struct message {
	char *type, *generation;
	struct { char *key, *value; } at[KEYS];
	int n;
	char text[MESSAGE_MAX + 1];
};

static const char *get(const struct message *m, const char *key)
{
	for (int i = 0; i < m->n; i++)
		if (!strcmp(m->at[i].key, key))
			return m->at[i].value;
	return NULL;
}

/* a decimal number up to most; -1: none */
static long number_of(const char *v, long most)
{
	long n = 0;

	if (!v || !*v || strlen(v) > 9)
		return -1;
	for (; *v; v++) {
		if (*v < '0' || *v > '9')
			return -1;
		n = n * 10 + *v - '0';
	}
	return n <= most ? n : -1;
}

static int is(const char *v, const char *what)
{
	return v && !strcmp(v, what);
}

static int digits_only(const char *v)
{
	return v && *v && !v[strspn(v, "0123456789")];
}

static int copy(char *to, size_t size, const char *from)
{
	if (!from || strlen(from) >= size)
		return -1;
	strcpy(to, from);
	return 0;
}

static int parse(struct message *m, const char *text, size_t len, unsigned int slot)
{
	char *line, *next, *head[5], *at;
	int words = 0;

	m->n = 0;
	if (!len || len > MESSAGE_MAX || text[len - 1] != '\n')
		return -1;
	for (size_t i = 0; i < len; i++)
		if (text[i] != '\n' && (text[i] < 0x20 || text[i] > 0x7e))
			return -1;
	memcpy(m->text, text, len);
	m->text[len] = 0;
	next = strchr(m->text, '\n');
	*next++ = 0;
	for (at = m->text; at; ) {
		if (words == 5)
			return -1;
		head[words++] = at;
		at = strchr(at, ' ');
		if (at)
			*at++ = 0;
	}
	if (words != 5 || strcmp(head[0], "imsd-media") || strcmp(head[1], "1") || number_of(head[3], 99) != (long)slot + 1 ||
	    !digits_only(head[4]) || strlen(head[4]) > 20)
		return -1;
	m->type = head[2];
	m->generation = head[4];
	for (line = next; *line; line = next) {
		next = strchr(line, '\n');
		*next++ = 0;
		at = strchr(line, '=');
		if (!at || at == line)
			return -1;
		*at = 0;
		if (get(m, line) || m->n == KEYS)
			return -1;
		m->at[m->n].key = line;
		m->at[m->n++].value = at + 1;
	}
	return 0;
}

/* returns 0 IPv4, 1 IPv6, -1 neither */
static int address_of(const char *v, uint8_t out[16])
{
	memset(out, 0, 16);
	if (v && inet_pton(AF_INET, v, out) == 1)
		return 0;
	if (v && inet_pton(AF_INET6, v, out) == 1)
		return 1;
	return -1;
}

/* ---- the modem ---- */

static void fail(struct ims_slot *s, const char *why, uint64_t now);

/* a handover is for all calls */
static int moved(struct ims_slot *s)
{
	FOR_CALLS(c, s)
		if (c->plan == MOVED)
			return 1;
	return 0;
}

static void ready(struct ims_slot *s)
{
	int on = s->open && s->connected && ims_session_ready(&s->s) && s->s.registration == IMS_REGISTERED && !moved(s);

	if (on == s->told_ready)
		return;
	s->told_ready = on;
	say(&s->io, s->index, on ? "ready for calls" : "not ready for calls");
	tell(s, "ready", on ? "state=yes\ncodecs=AMR-WB,AMR\ncalls=2\n" : "state=no\n");
}

static void no_call(struct call *c)
{
	memset(c, 0, sizeof(*c));
	c->at = -1;
}

static void no_calls(struct ims_slot *s)
{
	FOR_CALLS(c, s)
		no_call(c);
}

/* there is no call any more: imsd hears it in the word that fits */
static void drop_call(struct ims_slot *s, struct call *c)
{
	if (c->plan == DIAL_WAITS || c->plan == OFFER_WAITS)
		tell_call(s, c, "refused");
	else if (c->plan == BOUND)
		tell_call(s, c, "lost");
	no_call(c);
}

static void drop_calls(struct ims_slot *s)
{
	FOR_CALLS(c, s)
		drop_call(s, c);
}

/* the call that waits for the modem, at most one */
static struct call *waits(struct ims_slot *s, enum plan plan)
{
	FOR_CALLS(c, s)
		if (c->plan == plan)
			return c;
	return NULL;
}

static struct call *by_name(struct ims_slot *s, const char *name)
{
	FOR_CALLS(c, s)
		if (c->plan != NO_CALL && c->plan != MOVED && name && !strcmp(c->name, name))
			return c;
	return NULL;
}

/* its part of the session */
static const struct ims_call *of(const struct ims_slot *s, const struct call *c)
{
	return &s->s.calls[c->at];
}

/* 0 sent. Everything goes through here: checked, noted, written, taken into the course of events. */
static int send_event(struct ims_slot *s, const struct imsc_event *want, uint64_t now)
{
	const struct call *offer = waits(s, OFFER_WAITS);
	struct imsc_details d = { .number = offer ? offer->number : NULL, .subscriber = s->subscriber, .mnc_digits = s->mnc_digits, .pcscf = s->pcscf,
				  .device = s->device, .cname = "ims", .time = (uint32_t)time(NULL) };
	uint8_t frame[IMSC_FRAME_MAX];
	uint64_t before = ims_session_note(&s->s);
	const struct imsc_event *ev = want;
	struct imsc_event real;
	int unwritten = imsc_encode(want, &d, frame);
	enum ims_error e;

	/* the frame itself is judged, not what it was meant to be */
	if (!unwritten && !imsc_decode(IMSC_TO_MODEM, frame, sizeof(frame), &real)) {
		if (want->type == IMSC_FILTER_START)
			real.call = want->call;
		ev = &real;
	}
	e = ims_session_may_send(&s->s, s->epoch, now, ev);
	if (e || unwritten) {
		s->mistakes++;
		trace(&s->io, ev, e ? ims_error_name(e) : "cannot be written");
		return -1;
	}
	keep_live(s->keep, 1);
	if (write_noted(&s->io, s->keep, frame, before, ims_session_note_before(&s->s, s->epoch, now, ev))) {
		trace(&s->io, ev, "the modem does not take it");
		return -1;
	}
	trace(&s->io, ev, NULL);
	ims_session_event(&s->s, s->epoch, now, ev);
	keep_note(s->keep, ims_session_note(&s->s));
	return 0;
}

static struct imsc_event message(const struct ims_slot *s, enum imsc_type type)
{
	struct imsc_event ev = { .type = type, .dir = IMSC_TO_MODEM, .slot = s->index, .call = IMSC_NO_CALL };

	ev.account = 2 * s->index;
	return ev;
}

/* these have no account */
static struct imsc_event plain(const struct ims_slot *s, enum imsc_type type)
{
	struct imsc_event ev = message(s, type);

	ev.account = 0;
	return ev;
}

static struct imsc_event about(const struct ims_slot *s, const struct call *c, enum imsc_type type)
{
	struct imsc_event ev = message(s, type);

	ev.call = of(s, c)->id;
	return ev;
}

static struct imsc_event step(const struct ims_slot *s, const struct call *c, uint32_t to)
{
	struct imsc_event ev = about(s, c, IMSC_PROGRESS);

	ev.step = to;
	ev.voice = IMSC_SEND | IMSC_RECEIVE;
	return ev;
}

/* the media of imsd with what the profile of the SIM and the bearers add */
static struct imsc_media wanted(const struct ims_slot *s, const struct call *c, uint8_t bearer)
{
	struct imsc_media m = c->wish.media;
	const struct imsc_profile *p = &s->s.profile;

	m.groups = IMSC_GROUP_VOICE;
	m.voice_session = 1;
	m.default_bearer = s->bearer;
	m.voice_bearer = bearer;
	m.wlan = s->wlan;
	m.ipv6 = s->ipv6;
	m.rtcp_interval = p->rtcp_interval;
	m.dscp = p->dscp;
	m.priority = p->priority;
	return m;
}

/* The groups that differ. The modem overlooks a change in one that is not named. */
static uint32_t changed(const struct imsc_media *a, const struct imsc_media *b)
{
	struct imsc_media x = *a;
	uint32_t groups = 0;

	if (a->direction != b->direction)
		groups |= IMSC_GROUP_DIRECTION;
	if (a->dtmf != b->dtmf || a->dtmf_payload != b->dtmf_payload || a->dtmf_clock != b->dtmf_clock)
		groups |= IMSC_GROUP_DTMF;
	if (memcmp(&a->send, &b->send, sizeof(a->send)) || a->receive_count != b->receive_count ||
	    memcmp(a->receive, b->receive, sizeof(a->receive)))
		groups |= IMSC_GROUP_CODEC;
	/* all the rest */
	if (a->wlan != b->wlan)
		groups |= IMSC_GROUP_BEARER;
	x.groups = b->groups;
	x.wlan = b->wlan;
	/* over WLAN they mean nothing, and a change of access names its own group */
	if (a->wlan || b->wlan) {
		x.voice_bearer = b->voice_bearer;
		x.default_bearer = b->default_bearer;
	}
	x.direction = b->direction;
	x.dtmf = b->dtmf;
	x.dtmf_payload = b->dtmf_payload;
	x.dtmf_clock = b->dtmf_clock;
	x.send = b->send;
	x.receive_count = b->receive_count;
	memcpy(x.receive, b->receive, sizeof(x.receive));
	if (memcmp(&x, b, sizeof(x)))
		groups |= IMSC_GROUP_RTP;
	return groups;
}

/* the filter for the bearer of the voice unless there is one, then the media; 0: the bearer may still come */
static int next_setup(struct ims_slot *s, struct call *c, struct imsc_event *ev, uint64_t now)
{
	uint8_t bearer = of(s, c)->filter ? of(s, c)->filter : s->voice_bearer;
	int filtered = 0;

	if (s->wlan) {
		c->bearer_by = 0;
		*ev = about(s, c, IMSC_MEDIA_SETUP);
		ev->account = 0;
		ev->media = wanted(s, c, s->bearer);
		return 1;
	}
	if (!bearer) {
		if (!c->bearer_by)
			c->bearer_by = now + BEARER_LIMIT;
		if (now < c->bearer_by)
			return 0;
		if (!s->bearer) {		/* back from WLAN, and nobody has said a bearer yet */
			c->bearer_by = now + BEARER_LIMIT;
			return 0;
		}
		say(&s->io, s->index, "no bearer for the voice was reported: over that of the signalling");
		bearer = s->bearer;
	}
	c->bearer_by = 0;
	for (int i = 0; i < IMS_CALLS; i++)
		filtered |= s->s.calls[i].filter == bearer;
	*ev = about(s, c, filtered ? IMSC_MEDIA_SETUP : IMSC_FILTER_START);
	ev->account = 0;
	if (filtered)
		ev->media = wanted(s, c, bearer);
	else
		ev->bearer = bearer;
	return 1;
}

/* the filter the media of this call go through: its own, or that of the other call on the same bearer; 0: none yet */
static uint8_t filter_for(const struct ims_slot *s, const struct call *c)
{
	uint8_t bearer = s->voice_bearer ? s->voice_bearer : s->bearer;

	if (of(s, c)->filter)
		return of(s, c)->filter;
	for (int i = 0; i < IMS_CALLS; i++)
		if (s->s.calls[i].filter && s->s.calls[i].filter == bearer)
			return bearer;
	return 0;
}

/* the other call still has the sound of the phone; it is held or ended first */
static int sound_taken(const struct ims_slot *s, const struct call *c)
{
	for (int i = 0; i < IMS_CALLS; i++)
		if (i != c->at && s->s.calls[i].speech)
			return 1;
	return 0;
}

/* The next message for the call as imsd wants it; 0: all is said. What was said is noted in sent_*, as nothing confirms it. */
static int next(struct ims_slot *s, struct call *o, struct imsc_event *ev, uint64_t now)
{
	const struct wish *w = &o->wish;
	const struct ims_call *c;
	int hold = w->held ? HELD_HERE : w->away ? HELD_AWAY : NOT_HELD;

	if (o->plan != BOUND)
		return 0;
	c = of(s, o);
	if (c->phase != IMS_CALL || c->ending || c->moving == IMS_MOVING || c->moving == IMS_MOVE_UNCLEAR)
		return 0;

	/* outgoing: from now on the call stays here */
	if (c->reply_due) {
		*ev = about(s, o, IMSC_OUTGOING_REPLY);
		return o->rings || o->active || w->there;
	}
	/* incoming: ModemManager hears it only after imsd has told it whose call this is */
	if (o->incoming && o->rings && !o->sent_ringing) {
		*ev = step(s, o, 0);
		o->sent_ringing = 1;
		return 1;
	}
	if (o->incoming && o->sent_ringing && !c->ringing) {
		*ev = about(s, o, IMSC_INCOMING_RING);
		return 1;
	}
	if (w->there && !c->has_media)
		return next_setup(s, o, ev, now);
	/* the filter of the bearer first, or the wait for one; the voice has none for that long anyway */
	if (w->there && c->media.wlan && !s->wlan && !filter_for(s, o))
		return next_setup(s, o, ev, now);
	if (w->there) {
		*ev = about(s, o, IMSC_MEDIA_CHANGE);
		ev->account = 0;
		ev->media = wanted(s, o, s->wlan ? s->bearer : filter_for(s, o));
		ev->media.groups |= changed(&ev->media, &c->media);
		if (ev->media.groups != IMSC_GROUP_VOICE)
			return 1;
		if (c->media.wlan && c->filter) {
			*ev = plain(s, IMSC_FILTER_STOP);
			ev->bearer = c->filter;
			return 1;
		}
	}
	if (!o->active) {
		/* the network's tone or our own; without media first and with them later is normal */
		if (o->incoming || (!o->rings && !c->has_media) || sound_taken(s, o))
			return 0;
		if (o->sent_tone != 1 + c->has_media) {
			*ev = step(s, o, IMSC_STEP_ALERTING);
			ev->network_tone = c->has_media;
			o->sent_tone = 1 + c->has_media;
			return 1;
		}
		*ev = about(s, o, IMSC_SPEECH);
		ev->on = 1;
		return c->has_media && !c->speech;
	}
	if (!c->has_media)
		return 0;
	if (!o->sent_active || (int)o->sent_hold != hold) {
		if (hold && o->sent_active) {
			*ev = step(s, o, IMSC_STEP_HELD);
			ev->holder = hold == HELD_AWAY;
			o->sent_hold = hold;
			return 1;
		}
		if (sound_taken(s, o))
			return 0;
		*ev = step(s, o, IMSC_STEP_ACTIVE);
		o->sent_active = o->sent_active ? o->sent_active : 1;
		o->sent_hold = NOT_HELD;
		return 1;
	}
	if (c->speech != (hold != HELD_HERE)) {
		*ev = about(s, o, IMSC_SPEECH);
		ev->on = hold != HELD_HERE;
		return !ev->on || !sound_taken(s, o);
	}
	if (o->sent_active == 1) {
		*ev = step(s, o, 6);
		o->sent_active = 2;
		return 1;
	}
	*ev = about(s, o, IMSC_ANSWER_REPLY);
	return c->answer_due;
}

/* over for the modem, imsd still has to say so */
static void leaves(struct call *c)
{
	c->plan = LEAVES;
	c->at = -1;
	c->dial_by = c->answer_by = c->bearer_by = 0;
}

/* what became of the call in the modem, for imsd */
static void report(struct ims_slot *s, struct call *o, uint64_t now)
{
	const struct ims_call *c;

	if (o->plan != OFFER_WAITS && o->plan != BOUND)
		return;
	c = of(s, o);
	if (o->plan == OFFER_WAITS && c->phase == IMS_CALL) {
		o->plan = BOUND;
		tell_call(s, o, "leg");
		tell_call(s, o, "bound");
	} else if (o->plan == OFFER_WAITS && c->phase != IMS_OFFERED) {
		tell_call(s, o, "refused");
		no_call(o);
	}
	if (o->plan != BOUND)
		return;
	if (c->phase == IMS_CALL && c->moving == IMS_MOVED) {
		tell_call(s, o, "moved");
		no_call(o);
		o->plan = MOVED;
	} else if (c->phase != IMS_CALL || c->ending) {
		tell_call(s, o, "hangup");
		leaves(o);
	} else if (c->answer_due && !o->told_answered) {
		o->told_answered = 1;
		o->answer_by = now + ANSWER_LIMIT;
		tell_call(s, o, "answered");
	} else if (c->answered) {
		o->answer_by = 0;
	}
}

static void report_all(struct ims_slot *s, uint64_t now)
{
	FOR_CALLS(c, s)
		report(s, c, now);
}

/* what holds a call comes before what gives the sound to the other one, which waits for it */
static int next_of_any(struct ims_slot *s, struct imsc_event *ev, uint64_t now)
{
	FOR_CALLS(c, s)
		if (next(s, c, ev, now))
			return 1;
	return 0;
}

/* the network is LTE wherever the modem has not said which kind */
static uint8_t access_now(const struct ims_slot *s)
{
	return s->wlan ? IMSC_ACCESS_WLAN : s->s.access == IMSC_ACCESS_LTE_TDD ? IMSC_ACCESS_LTE_TDD : IMSC_ACCESS_LTE_FDD;
}

/* everything that can be said now */
static void settle(struct ims_slot *s, uint64_t now)
{
	struct imsc_event ev;

	for (int i = 0; s->open; i++) {
		report_all(s, now);
		if (s->s.link == IMS_FAILED || i > 400) {
			fail(s, i > 400 ? "no end of messages" : "the modem does not agree", now);
			break;
		}
		if (!ims_session_due(&s->s, &ev)) {
			if (s->s.link == IMS_CONFIRMED && !s->s.was_ready) {
				ev = plain(s, IMSC_HOST_STATE);
				ev.on = 1;
				s->ask_by = now + ASK_LIMIT;
			} else if (s->s.registration == IMS_ASKED && s->s.has_profile) {
				ev = message(s, IMSC_REGISTRATION);
				ev.registration = 1;
				ev.access = access_now(s);
				s->ask_by = 0;
			} else if (s->s.registration == IMS_REGISTERED && s->s.access != access_now(s)) {
				ev = message(s, IMSC_REGISTRATION);
				ev.registration = 2;
				ev.access = access_now(s);
			} else if (!next_of_any(s, &ev, now)) {
				break;
			}
		}
		if (send_event(s, &ev, now)) {
			fail(s, "a message could not be sent", now);
			break;
		}
	}
	ready(s);
}

#define CLEAR_FIRST	100
#define CLEAR_LAST	10000

/* What is left without a session, until the modem has taken it: a call may wait for that. */
static void clear(struct ims_slot *s, uint64_t now)
{
	s->clear_at = 0;
	if (s->up && ims_keep_needed(s->keep) && ims_keep_rescue(s->keep, s->index, &s->io, 0)) {
		s->clear_pause = !s->clear_pause ? CLEAR_FIRST : s->clear_pause * 2 > CLEAR_LAST ? CLEAR_LAST : s->clear_pause * 2;
		s->clear_at = now + s->clear_pause;
	} else {
		s->clear_pause = 0;
	}
}

/* Everything back, in order. A call that has moved is none of ours any more. */
static void leave(struct ims_slot *s, uint64_t now)
{
	struct imsc_event ev;
	int error = 0;

	if (!s->open)
		return;
	say(&s->io, s->index, "taking everything back from the modem");
	for (int i = 0; i < IMS_CALLS; i++)
		ims_session_end(&s->s, i, IMSC_CAUSE_OTHER_WAY);
	ev = plain(s, IMSC_HOST_STATE);
	if (s->s.host != IMS_HOST_OFF)
		error = send_event(s, &ev, now);
	for (int i = 0; !error && i < 100 && s->s.link == IMS_CONFIRMED && ims_session_due(&s->s, &ev); i++)
		error = send_event(s, &ev, now);
	s->open = 0;
	s->ask_by = 0;
	/* a start that was not over, a frame that was not taken */
	if (error || s->s.link != IMS_CONFIRMED || ims_note_open(s->keep->note))
		clear(s, now);
	else
		keep_live(s->keep, 0);
	drop_calls(s);
}

static void fail(struct ims_slot *s, const char *why, uint64_t now)
{
	s->open = 0;
	s->ask_by = 0;
	s->retry = !s->retry ? RETRY_FIRST : s->retry * 2 > RETRY_LAST ? RETRY_LAST : s->retry * 2;
	s->retry_at = now + s->retry;
	say(&s->io, s->index, "given up: %s; again in %u s at the earliest", why, (unsigned int)(s->retry / 1000));
	clear(s, now);
	drop_calls(s);
	ready(s);
}

static void begin(struct ims_slot *s, uint64_t now)
{
	static const struct ims_limits limits = { .versions = VERSIONS_LIMIT, .offer = OFFER_LIMIT };

	if (s->open || s->blocked || now < s->hold || !s->up || !s->connected || !s->registered || !*s->subscriber || !(s->bearer || s->wlan) || now < s->retry_at)
		return;
	if (!s->clear_at)
		clear(s, now);
	if (s->clear_at)
		return;		/* slot_tick() goes on */
	s->retry_at = 0;
	if (ims_session_begin(&s->s, ++s->epoch, s->index, s->keep->note, &limits)) {
		fail(s, "what was left behind cannot be cleared", now);
		return;
	}
	s->open = 1;
	s->items = 0;
	s->network_voice = 0;
	say(&s->io, s->index, "opening the call control of the modem");
	settle(s, now);
}

/* ---- the call, from imsd ---- */

/* a second call only beside one that is answered, and dialled only beside one on hold */
static const char *no_room(struct ims_slot *s, int in, struct call **free)
{
	*free = NULL;
	FOR_CALLS(c, s) {
		if (c->plan == NO_CALL)
			*free = *free ? *free : c;
		else if (c->plan != BOUND || !c->active)
			return "there is a call";
		else if (!in && !c->wish.held)
			return "there is a call, and it is not on hold";
	}
	/* what the modem has left of one that is over here counts, too */
	for (int i = 0; i < IMS_CALLS; i++) {
		int known = s->s.calls[i].phase == IMS_IDLE;

		FOR_CALLS(c, s)
			known |= c->plan != NO_CALL && c->at == i;
		if (!known)
			return "there is a call";
	}
	if (*free && !ims_session_has_room(&s->s))
		return "the modem takes no second call now";
	return *free ? NULL : "there are two calls";
}

static int prepare(struct ims_slot *s, const struct message *m, uint64_t now)
{
	const char *id = get(m, "call"), *number = get(m, "number"), *no;
	struct imsc_event ev;
	int in = is(get(m, "direction"), "in");
	struct call *c;

	if (!id || !*id || strlen(id) >= sizeof(c->name) || (!in && !is(get(m, "direction"), "out")) || by_name(s, id))
		return -1;
	no = no_room(s, in, &c);
	if (!s->told_ready)
		no = "not ready";
	else if (!no && s->other && slot_busy(s->other))
		no = "there is a call on the other SIM";
	else if (!no && !in && (!number || !*number || strlen(number) >= sizeof(c->number)))
		no = "no number";
	if (no) {
		say(&s->io, s->index, "%s call refused: %s", in ? "incoming" : "outgoing", no);
		tell(s, "refused", "call=%s\n", id);
		return 0;
	}
	no_call(c);
	strcpy(c->name, id);
	c->incoming = in;
	if (number && strlen(number) < sizeof(c->number))
		strcpy(c->number, number);
	if (!in) {
		c->plan = DIAL_WAITS;
		c->dial_by = now + DIAL_LIMIT;
		tell_call(s, c, "leg");
		return 0;
	}
	/* never one of the last, to tell a late answer apart */
	s->sequence = (s->sequence + 1) & 255;
	if (s->s.adrift && s->s.adrift_sequence == s->sequence)
		s->sequence = (s->sequence + 1) & 255;
	ev = message(s, IMSC_INCOMING_OFFER);
	ev.sequence = s->sequence;
	c->plan = OFFER_WAITS;
	if (send_event(s, &ev, now)) {
		fail(s, "the call could not be offered", now);
		return 0;
	}
	for (int i = 0; i < IMS_CALLS; i++)
		if (s->s.calls[i].phase == IMS_OFFERED)
			c->at = i;
	return 0;
}

static struct imsc_payload codec(const struct message *m, int wide, long type)
{
	long ptime = number_of(get(m, "ptime"), 240), max = number_of(get(m, "maxptime"), 240);
	const char *modes = get(m, "mode-set");
	struct imsc_payload p = { .codec = wide ? IMSC_AMR_WB : IMSC_AMR, .clock = wide, .payload = type };

	p.ptime = ptime < 20 || ptime % 20 ? 20 : ptime;
	p.max_ptime = max < (long)p.ptime ? 240 : max;
	p.octet_aligned = number_of(get(m, "octet-align"), 1) == 1;
	p.change_period = number_of(get(m, "period"), 2) == 2 ? 2 : 1;
	p.change_capability = p.change_period;
	for (; modes && *modes; modes++)
		if (*modes >= '0' && *modes <= (wide ? '8' : '7'))
			p.modes |= 1u << (*modes - '0');
	if (!p.modes)
		p.modes = wide ? 0x1ff : 0xff;		/* no restriction */
	return p;
}

/* 0, or -1 for media the modem cannot carry */
static int wish(struct ims_slot *s, struct call *c, const struct message *m)
{
	static const char *const directions[] = { "inactive", "sendonly", "recvonly", "sendrecv" };
	long port = number_of(get(m, "port"), 65534), rport = number_of(get(m, "rport"), 65535), rrtcp = number_of(get(m, "rrtcp"), 65535);
	long type = number_of(get(m, "pt"), 127), dtmf = number_of(get(m, "dtmf"), 127);
	long as = number_of(get(m, "as"), 100000), rs = number_of(get(m, "rs"), 1000000), rr = number_of(get(m, "rr"), 1000000);
	int wide = is(get(m, "codec"), "AMR-WB"), direction = 0;
	struct wish w = { .there = 1, .held = is(get(m, "held"), "yes") };
	struct imsc_media *o = &w.media;

	while (direction < 4 && !is(get(m, "direction"), directions[direction]))
		direction++;
	if (direction == 4 || port <= 0 || rport <= 0 || type < 0 || (!wide && !is(get(m, "codec"), "AMR")) ||
	    address_of(get(m, "local"), o->local) != s->ipv6 || memcmp(o->local, s->local, 16) ||
	    address_of(get(m, "remote"), o->remote_rtp) != s->ipv6)
		return -1;
	o->direction = direction;
	w.away = !w.held && !(direction & IMSC_SEND);
	memcpy(o->remote_rtcp, o->remote_rtp, 16);
	o->local_rtp_port = port;
	o->remote_rtp_port = rport;
	o->remote_rtcp_port = rrtcp > 0 ? rrtcp : rport + 1;
	/* one port for both only if the other side has one for both */
	o->local_rtcp_port = port + (o->remote_rtcp_port != o->remote_rtp_port);
	o->bandwidth[0] = as > 0 ? as : 50;
	/* RFC 3556: 5 % of the session, a quarter of it for those who send */
	o->bandwidth[1] = rs >= 0 ? rs : o->bandwidth[0] * 25 / 2;
	o->bandwidth[2] = rr >= 0 ? rr : o->bandwidth[0] * 75 / 2;
	o->send = o->receive[0] = codec(m, wide, type);
	o->receive_count = 1;
	if (dtmf >= 0 && dtmf != type) {
		o->dtmf = 1;
		o->dtmf_payload = dtmf;
		o->dtmf_clock = wide;
		o->receive[1] = (struct imsc_payload){ .payload = dtmf, .codec = IMSC_TELEPHONE_EVENT, .clock = wide };
		o->receive_count = 2;
	}
	c->wish = w;
	return 0;
}

static void end_call(struct ims_slot *s, struct call *c, const char *cause)
{
	uint8_t code = IMSC_CAUSE_NORMAL;

	if (is(cause, "other-way"))
		code = IMSC_CAUSE_OTHER_WAY;
	else if (is(cause, "busy") || is(cause, "failed"))
		code = IMSC_CAUSE_NO_RETRY;
	/* what the modem makes of a number after DIAL_WAITS is not expected any more and goes the other way */
	if (c->plan == OFFER_WAITS || c->plan == BOUND)
		ims_session_end(&s->s, c->at, c->plan == OFFER_WAITS ? IMSC_CAUSE_NORMAL : code);
	no_call(c);
}

/* it goes on nowhere, and imsd has to end it */
static void lose_call(struct ims_slot *s, struct call *c)
{
	tell_call(s, c, "lost");
	ims_session_end(&s->s, c->at, IMSC_CAUSE_NO_RETRY);
	leaves(c);
}

static int session(struct ims_slot *s, const struct message *m, uint64_t now)
{
	const char *imsi = get(m, "imsi"), *emergency = get(m, "emergency");
	long ebi = number_of(get(m, "ebi"), 15), digits = number_of(get(m, "mnc-length"), 3);
	int family;

	leave(s, now);
	no_calls(s);
	s->registered = s->told_ready = s->blocked = 0;
	s->retry = s->retry_at = 0;
	s->bearer = s->voice_bearer = 0;
	s->subscriber[0] = s->emergency[0] = 0;
	strcpy(s->generation, m->generation);
	family = address_of(get(m, "address"), s->local);
	if (family < 0 || copy(s->device, sizeof(s->device), get(m, "dev")) || !*s->device)
		return -1;
	s->ipv6 = family;
	s->wlan = is(get(m, "access"), "wlan");
	if (emergency && copy(s->emergency, sizeof(s->emergency), emergency))
		say(&s->io, s->index, "the list of emergency numbers is too long, only the usual ones count");
	/* an older imsd does not say these: no calls then */
	if (address_of(get(m, "pcscf"), s->pcscf) != family || !digits_only(imsi) || strlen(imsi) < 6 || strlen(imsi) > 15 || digits < 2) {
		say(&s->io, s->index, "imsd does not say all that the modem needs: no calls");
	} else {
		strcpy(s->subscriber, imsi);
		s->mnc_digits = digits;
	}
	if (ebi >= 5)
		s->bearer = ebi;
	else if (!s->wlan)
		say(&s->io, s->index, "the bearer of the signalling is not known: no calls before it is");
	tell(s, "ready", "state=no\n");
	return 0;
}

/* An imsd that says nothing about the access knows only the mobile network. */
static void bearers(struct ims_slot *s, const struct message *m)
{
	const char *access = get(m, "access");
	long ebi = number_of(get(m, "ebi"), 15), voice = number_of(get(m, "voice-ebi"), 15);

	/* a call stays on the one it has */
	if (ebi >= 5 && (!s->bearer || !slot_busy(s)))
		s->bearer = ebi;
	s->voice_bearer = voice >= 5 ? voice : 0;
	if (access && s->wlan != is(access, "wlan")) {
		s->wlan = !s->wlan;
		say(&s->io, s->index, "access: %s", s->wlan ? "WLAN" : "mobile network");
	}
	say(&s->io, s->index, "bearers: signalling %u, voice %u", s->bearer, s->voice_bearer);
}

int slot_message(struct ims_slot *s, const char *text, size_t len, uint64_t now)
{
	static const char *const known[] = { "registered", "bearer", "prepare", "media", "progress", "dtmf", "end", "close" };
	struct message m;
	const char *state;
	struct call *c;
	uint8_t proxy[16];
	size_t t = 0;

	if (parse(&m, text, len, s->index))
		return -1;
	if (!strcmp(m.type, "hello")) {
		s->greeted = 1;
		tell(s, "hello", NULL);
		return 0;
	}
	if (!s->greeted)
		return -1;
	if (!strcmp(m.type, "session"))
		return session(s, &m, now);
	while (t < sizeof(known) / sizeof(known[0]) && strcmp(m.type, known[t]))
		t++;
	if (t == sizeof(known) / sizeof(known[0]))
		return -1;
	if (!*s->generation || strcmp(m.generation, s->generation))
		return 0;		/* one that is over */
	state = get(&m, "state");
	/* never the other values: numbers and addresses are among them */
	say(&s->io, s->index, "imsd -> %s%s%s", m.type, state && strlen(state) < 8 ? " " : "", state && strlen(state) < 8 ? state : "");

	if (!strcmp(m.type, "registered")) {
		if (!is(state, "yes") && !is(state, "no"))
			return -1;
		s->registered = is(state, "yes");
		/* the one that is in use, which need not be the first of the network */
		if (s->registered && address_of(get(&m, "pcscf"), proxy) == s->ipv6)
			memcpy(s->pcscf, proxy, sizeof(proxy));
		if (s->registered)
			begin(s, now);
		else
			leave(s, now);
		ready(s);
		return 0;
	}
	if (!strcmp(m.type, "close")) {
		leave(s, now);
		no_calls(s);
		s->generation[0] = s->subscriber[0] = 0;
		s->registered = s->told_ready = 0;
		return 0;
	}
	if (!strcmp(m.type, "bearer")) {
		bearers(s, &m);
		begin(s, now);
	} else if (!strcmp(m.type, "prepare")) {
		if (prepare(s, &m, now))
			return -1;
	} else if (!(c = by_name(s, get(&m, "call")))) {
		return 0;		/* crossed with its end */
	} else if (!strcmp(m.type, "media")) {
		if (c->plan == BOUND && wish(s, c, &m)) {
			say(&s->io, s->index, "media the modem cannot carry");
			lose_call(s, c);
		}
	} else if (!strcmp(m.type, "progress")) {
		if (is(state, "active"))
			c->active = 1;
		else if (is(state, "ringing"))
			c->rings = 1;
		else
			return -1;
	} else if (!strcmp(m.type, "end")) {
		end_call(s, c, get(&m, "cause"));
	} else {
		say(&s->io, s->index, "the keys of a call the modem has come over the AT channel");
	}
	settle(s, now);
	return 0;
}

/* ---- the call, from the modem ---- */

/* a number nobody asked for goes the other way, an emergency number above all */
static void judge(struct ims_slot *s, struct imsc_event *ev, const void *frame, size_t len)
{
	const struct call *c = waits(s, DIAL_WAITS);

	if (imsc_dials_one_of(frame, len, EMERGENCY_NUMBERS) || imsc_dials_one_of(frame, len, s->emergency))
		ev->mode = ev->mode ? ev->mode : IMSC_MODE_EMERGENCY;
	else if (!c || !imsc_dials(frame, len, c->number))
		ev->unexpected = 1;
}

/* a frame that breaks the rules can still be a call that waits */
static int salvage(const uint8_t *f, size_t len, struct imsc_event *ev)
{
	const uint8_t *b = f + IMSC_FRAME_MIN;

	if (len < IMSC_FRAME_MIN + 0x8a || (f[0] | f[1] << 8 | f[2] << 16) != IMSC_OUTGOING || f[0x08] > 1 || !b[0x84] ||
	    b[0x84] >= IMSC_CALLS)
		return 0;
	*ev = (struct imsc_event){ .type = IMSC_OUTGOING, .dir = IMSC_FROM_MODEM, .slot = f[0x08], .account = b[0x80], .call = b[0x84],
				   .mode = IMSC_MODE_EMERGENCY };
	return 1;
}

static void unknown(struct ims_slot *s, const uint8_t *f, size_t len, enum ims_error e)
{
	unsigned int type = len >= 4 ? f[0] | f[1] << 8 | f[2] << 16 : 0, bit = type - 0x186a0;

	if (e == IMS_E_OTHER && type == IMSC_NETWORK_VOICE && len >= IMSC_FRAME_MIN + 8) {
		int voice = f[IMSC_FRAME_MIN + 4] ? 2 : 1;

		if (voice != s->network_voice)
			say(&s->io, s->index, "modem -> the network offers voice over IMS: %s", voice == 2 ? "yes" : "no");
		s->network_voice = voice;
		return;
	}
	if (e == IMS_E_OTHER && bit < 128) {
		if (s->unknown[bit / 32] >> bit % 32 & 1)
			return;
		s->unknown[bit / 32] |= 1u << bit % 32;
	}
	if (e == IMS_E_OTHER && (type == IMSC_SETTINGS || type == IMSC_DEBUG_SETTINGS))
		say(&s->io, s->index, "modem -> %ssettings, need no answer", type == IMSC_SETTINGS ? "" : "debug ");
	else
		say(&s->io, s->index, "modem -> message 0x%x, %u bytes: %s", type, (unsigned int)len, ims_error_name(e));
}

/* An emergency call: it is answered first, by the session itself. After that nothing else stays in its way. */
static void clear_the_way(struct ims_slot *s, uint64_t now)
{
	struct ims_slot *both[] = { s, s->other };

	for (int i = 0; i < 2; i++) {
		if (!both[i] || !slot_busy(both[i]))
			continue;
		FOR_CALLS(c, both[i])
			if (c->plan == DIAL_WAITS)
				drop_call(both[i], c);
		for (int k = 0; both[i]->open && k < IMS_CALLS; k++)
			ims_session_end(&both[i]->s, k, IMSC_CAUSE_NORMAL);
	}
	settle(s, now);
	if (s->other)
		settle(s->other, now);
}

void slot_frame(struct ims_slot *s, const void *frame, size_t len, uint64_t now)
{
	struct imsc_event ev;
	struct call *c;
	enum ims_error e = imsc_decode(IMSC_FROM_MODEM, frame, len, &ev);

	if (e) {
		unknown(s, frame, len, e);
		if (!s->open || !salvage(frame, len, &ev))
			return;
	}
	if (!s->open) {
		ims_keep_frame(s->keep, s->index, &s->io, frame, len);
		if (ims_keep_needed(s->keep) && !s->clear_at)
			s->clear_at = now + CLEAR_FIRST;
		return;
	}
	if (ev.type == IMSC_OUTGOING)
		judge(s, &ev, frame, len);
	e = ims_session_event(&s->s, s->epoch, now, &ev);
	keep_frame_noted(s->keep, ims_session_note(&s->s));
	trace(&s->io, &ev, e ? ims_error_name(e) : NULL);

	switch (ev.type) {
	case IMSC_OUTGOING:
		c = waits(s, DIAL_WAITS);
		if (!e && c) {
			c->plan = BOUND;
			c->dial_by = 0;
			for (int i = 0; i < IMS_CALLS; i++)
				if (s->s.calls[i].phase == IMS_CALL && s->s.calls[i].id == ev.call)
					c->at = i;
			tell_call(s, c, "bound");
		} else if (e == IMS_E_EMERGENCY) {
			clear_the_way(s, now);
		}
		break;
	case IMSC_CONFLICT:
		/* two domains at once: ModemManager dials nothing beside a call here but emergency calls */
		clear_the_way(s, now);
		break;
	case IMSC_RTP_ARRIVED:
		FOR_CALLS(o, s)
			if (!e && o->plan == BOUND && of(s, o)->id == ev.call)
				tell(s, "flows", "call=%s\n", o->name);
		break;
	case IMSC_PROFILE:
		say(&s->io, s->index, "profile: RTCP every %u ms, DSCP %u, priority %u, ptime %u to %u", ev.profile.rtcp_interval,
		    ev.profile.dscp, ev.profile.priority, ev.profile.ptime, ev.profile.max_ptime);
		break;
	case IMSC_VERSIONS:
		if (e == IMS_E_VERSION) {
			say(&s->io, s->index, "the modem speaks another version: no calls over IMS");
			s->blocked = 1;
		}
		break;
	case IMSC_CARD_READ:
		if (!e)
			s->items |= 1u << ev.item;
		break;
	case IMSC_REGISTER:
		s->keep->asked |= !(ev.account & 1);
		if (moved(s) && !(ev.account & 1)) {
			/* back from the circuit switched network, which the modem only is without a call there */
			say(&s->io, s->index, "back after the handover, starting afresh");
			leave(s, now);
			begin(s, now);
			ready(s);
			return;
		}
		break;
	default:
		break;
	}
	settle(s, now);
	if (s->open && s->s.registration == IMS_REGISTERED)
		s->retry = 0;
}

void slot_hold(struct ims_slot *s, uint64_t until)
{
	s->hold = until;
}

void slot_modem(struct ims_slot *s, int up, uint64_t now)
{
	if (s->up || up)
		say(&s->io, s->index, up ? "the modem is up" : "the modem is down");
	s->up = up;
	/* nothing that came before is known to it, and it would not like to hear of it */
	s->open = 0;
	s->ask_by = 0;
	s->retry = s->retry_at = 0;
	s->clear_at = s->clear_pause = 0;
	drop_calls(s);
	if (up)
		begin(s, now);
	ready(s);
}

/* ---- */

/* The modem does not say why. What it was told and has told narrows it down. */
static void no_registration(const struct ims_slot *s)
{
	const char *why = "IMS is off in the modem (no +EIMS: 1 after AT+EIMSCFG), it does not know the operator (mncmcc_whitelist), or "
			  "it is roaming or in a call";

	if ((s->items & 7) != 7)
		why = "it has not read the SIM to the end";
	else if (s->network_voice == 1)
		why = "the network offers no voice over IMS";
	else if (s->keep->asked)
		why = "it waits for a while after the end of its last registration, and then asks";
	say(&s->io, s->index, "the modem does not ask for a registration: calls stay circuit switched. Most likely %s", why);
}

void slot_tick(struct ims_slot *s, uint64_t now)
{
	if (s->ask_by && now >= s->ask_by) {
		s->ask_by = 0;
		no_registration(s);
	}
	if (!s->open && s->clear_at) {
		if (now < s->clear_at)
			return;
		clear(s, now);
		if (!s->clear_at)
			begin(s, now);
		return;
	}
	if (!s->open) {
		if ((s->retry_at && now >= s->retry_at) || (s->hold && now >= s->hold)) {
			s->hold = now >= s->hold ? 0 : s->hold;
			begin(s, now);
		}
		s->retry_at = s->open || now < s->retry_at ? s->retry_at : 0;
		return;
	}
	if (ims_session_expire(&s->s, now))
		keep_note(s->keep, ims_session_note(&s->s));
	FOR_CALLS(c, s) {
		if (c->plan == DIAL_WAITS && now >= c->dial_by) {
			/* the modem took the circuit switched network by itself, or was never told to dial */
			tell_call(s, c, "moved");
			no_call(c);
		}
		if (c->answer_by && now >= c->answer_by) {
			say(&s->io, s->index, "no media after the answer");
			c->answer_by = 0;
			if (c->plan == BOUND)
				lose_call(s, c);
		}
	}
	settle(s, now);
}

static void sooner(uint64_t *first, uint64_t at)
{
	if (at && (!*first || at < *first))
		*first = at;
}

uint64_t slot_deadline(const struct ims_slot *s)
{
	uint64_t first = 0;

	sooner(&first, s->open ? s->s.deadline : s->clear_at ? s->clear_at : s->blocked ? 0 : s->retry_at);
	sooner(&first, s->open || s->hold == UINT64_MAX || s->clear_at ? 0 : s->hold);
	sooner(&first, s->ask_by);
	for (int i = 0; i < IMS_CALLS; i++) {
		sooner(&first, s->calls[i].dial_by);
		sooner(&first, s->calls[i].bearer_by);
		sooner(&first, s->calls[i].answer_by);
	}
	return first;
}

struct ims_slot *slot_new(unsigned int index, struct ims_keep *keep, const struct ims_io *io)
{
	struct ims_slot *s = calloc(1, sizeof(*s));

	if (!s)
		return NULL;
	s->index = index;
	s->keep = keep;
	s->io = *io;
	no_calls(s);
	return s;
}

void slot_free(struct ims_slot *s)
{
	free(s);
}

void slot_share(struct ims_slot *a, struct ims_slot *b)
{
	a->other = b;
	b->other = a;
}

void slot_connected(struct ims_slot *s)
{
	s->connected = 1;
	s->greeted = s->told_ready = 0;
	s->generation[0] = 0;
}

void slot_gone(struct ims_slot *s, uint64_t now)
{
	s->connected = 0;
	leave(s, now);
	no_calls(s);
	s->generation[0] = s->subscriber[0] = 0;
	s->registered = s->told_ready = s->greeted = 0;
	s->retry = s->retry_at = 0;
}

void slot_stop(struct ims_slot *s, uint64_t now)
{
	leave(s, now);
	ready(s);
}

int slot_busy(const struct ims_slot *s)
{
	for (int i = 0; i < IMS_CALLS; i++)
		if (s->calls[i].plan == DIAL_WAITS || s->calls[i].plan == OFFER_WAITS ||
		    (s->open && s->s.calls[i].phase != IMS_IDLE && s->s.calls[i].moving != IMS_MOVED))
			return 1;
	return 0;
}

unsigned long slot_mistakes(const struct ims_slot *s)
{
	return s->mistakes;
}

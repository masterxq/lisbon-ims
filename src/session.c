/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "session.h"

#include <string.h>

#define FOR_CALLS(c, s)	for (__typeof__(&(s)->calls[0]) c = (s)->calls; c < (s)->calls + IMS_CALLS; c++)

static void idle(struct ims_session *s, struct ims_call *c)
{
	if (c->phase == IMS_OFFERED)
		s->deadline = 0;
	memset(c, 0, sizeof(*c));
	c->id = IMSC_NO_CALL;
}

static int all_idle(const struct ims_session *s)
{
	FOR_CALLS(c, s)
		if (c->phase != IMS_IDLE)
			return 0;
	return 1;
}

/* NULL: none of ours */
static struct ims_call *by_id(struct ims_session *s, uint8_t id)
{
	FOR_CALLS(c, s)
		if (c->phase == IMS_CALL && c->id == id)
			return c;
	return NULL;
}

/* ids of the calls there are */
static uint8_t present(const struct ims_session *s)
{
	uint8_t ids = 0;

	FOR_CALLS(c, s)
		if (c->phase == IMS_CALL)
			ids |= 1u << c->id;
	return ids;
}

/* the one without an id, at most one at a time */
static struct ims_call *offer_of(struct ims_session *s)
{
	FOR_CALLS(c, s)
		if (c->phase == IMS_OFFERED || c->phase == IMS_CANCEL_DUE)
			return c;
	return NULL;
}

#define ALL	0xfe			/* call ids 1..7 */
#define CARD	4			/* bit in card_due */

/* The note: bit per id for calls without an answer, those on the emergency account, emergency calls; then the rest. */
#define NOTE_ODD	8
#define NOTE_EMERGENCY	16
#define NOTE_UNKNOWN	(1ull << 24)	/* the modem may hold calls the note does not name */
#define NOTE_CROSSED	(1ull << 25)	/* ids were ended blindly: a call read now may be over already */
#define NOTE_SPEECH	(1ull << 26)
#define NOTE_OFFERED	(1ull << 27)
#define NOTE_FILTER	28		/* 4 bits, bearer */
#define NOTE_CALL	32		/* 3 bits, id, 0 none; without an answer if its bit is set as well */
#define NOTE_ANSWERS	35		/* 2 bits, answers to IMSC_OPEN still to come */
#define NOTE_ADRIFT	(1ull << 37)	/* an offer the modem may or may not have */
#define NOTE_SEQUENCE	40		/* 8 bits, of either */
/* the second call: the same as NOTE_CALL, NOTE_SPEECH and NOTE_FILTER */
#define NOTE_CALL_2	48
#define NOTE_SPEECH_2	(1ull << 51)
#define NOTE_FILTER_2	52
#define NOTE_KEPT	(NOTE_CROSSED | 3ull << NOTE_ANSWERS | NOTE_ADRIFT | 255ull << NOTE_SEQUENCE) /* ims_rescue() cannot change that */
#define NOTE_WAITING	0xffffffull

static const struct {
	uint8_t id, filter;
	uint64_t speech;
} places[IMS_CALLS] = { { NOTE_CALL, NOTE_FILTER, NOTE_SPEECH }, { NOTE_CALL_2, NOTE_FILTER_2, NOTE_SPEECH_2 } };

static uint8_t noted_id(uint64_t note, int place)
{
	return note >> places[place].id & 7;
}

static uint8_t noted_filter(uint64_t note, int place)
{
	return note >> places[place].filter & 15;
}

static uint64_t of_id(uint8_t id)
{
	return (1ull | 1ull << NOTE_ODD | 1ull << NOTE_EMERGENCY) << id;
}

/* clearing of whatever the modem may still hold, then a new registration */
static void start(struct ims_session *s)
{
	s->link = IMS_CLOSED;
	s->host = IMS_HOST_UNKNOWN;
	s->was_ready = 0;
	s->registrations_due = 2;	/* one the last process has not answered */
	s->sweep_media = s->sweep = ALL;
	s->registration = IMS_UNREGISTERED;
	s->card_due = 0;
	s->ended = 0;
}

int ims_session_begin(struct ims_session *s, uint64_t generation, unsigned int slot, uint64_t note,
		      const struct ims_limits *limits)
{
	struct ims_limits l = *limits;

	if (generation <= s->generation || slot > 1 || !l.versions || !l.offer || note & ~NOTE_KEPT)
		return -1;
	memset(s, 0, sizeof(*s));
	s->generation = generation;
	s->slot = slot;
	s->limits = l;
	s->doubtful = note & NOTE_CROSSED ? ALL : 0;
	s->answers = note >> NOTE_ANSWERS & 3;
	s->adrift = !!(note & NOTE_ADRIFT);
	s->adrift_sequence = note >> NOTE_SEQUENCE & 255;
	FOR_CALLS(c, s)
		idle(s, c);
	start(s);
	return 0;
}

int ims_session_ready(const struct ims_session *s)
{
	return s->link == IMS_CONFIRMED && s->host == IMS_HOST_READY && !s->doubtful;
}

/* a handover is over or may be: the modem no longer needs to know the call id */
static int uncertain(const struct ims_call *c)
{
	return c->moving == IMS_MOVED || c->moving == IMS_MOVE_UNCLEAR;
}

/* an outgoing call without an answer that the modem may still make another way */
static int still_waits(const struct ims_session *s, const struct ims_call *c)
{
	return c->reply_due && !uncertain(c) && !c->dropped && !(s->hangups_due >> c->id & 1);
}

/* the filter of its bearer serves no other call */
static int own_filter(const struct ims_session *s, const struct ims_call *c)
{
	FOR_CALLS(o, s)
		if (o != c && o->filter == c->filter)
			return 0;
	return !!c->filter;
}

/* a place for one more call; none during a handover, which is for all calls, and none beside an offer */
static struct ims_call *room(struct ims_session *s)
{
	struct ims_call *free = NULL;

	FOR_CALLS(c, s) {
		if (c->phase == IMS_IDLE)
			free = free ? free : c;
		else if (c->phase != IMS_CALL || c->moving == IMS_MOVING || uncertain(c))
			return NULL;
	}
	return free;
}

int ims_session_has_room(const struct ims_session *s)
{
	FOR_CALLS(c, s)		/* IMSC_ANSWER does not say which one */
		if (c->phase == IMS_CALL && c->incoming && !c->answered)
			return 0;
	return !!room((struct ims_session *)s);
}

uint64_t ims_session_note(const struct ims_session *s)
{
	uint64_t n = s->left | s->refusals_due | (uint64_t)s->refusals_odd << NOTE_ODD |
		     (uint64_t)s->refusals_emergency << NOTE_EMERGENCY |
		     (uint64_t)s->answers << NOTE_ANSWERS;

	if (s->strays)
		n |= NOTE_UNKNOWN;
	if (s->doubtful)
		n |= NOTE_CROSSED;
	if (s->adrift)
		n |= NOTE_ADRIFT | (uint64_t)s->adrift_sequence << NOTE_SEQUENCE;
	for (int i = 0; i < IMS_CALLS; i++) {
		const struct ims_call *c = &s->calls[i];

		if (c->phase == IMS_OFFERED || c->phase == IMS_CANCEL_DUE)
			n = (n & ~(NOTE_ADRIFT | 255ull << NOTE_SEQUENCE)) | NOTE_OFFERED | (uint64_t)c->sequence << NOTE_SEQUENCE;
		if (c->phase != IMS_CALL)
			continue;
		n |= (uint64_t)c->filter << places[i].filter;
		if (uncertain(c)) {
			n |= NOTE_UNKNOWN;
			continue;
		}
		n |= (uint64_t)c->id << places[i].id | (c->speech ? places[i].speech : 0);
		if (still_waits(s, c))
			n |= 1ull << c->id;
	}
	return n;
}

static uint8_t ids(uint64_t note)
{
	return (note | 1u << noted_id(note, 0) | 1u << noted_id(note, 1)) & ALL;
}

/* Written or not, nobody will know. What may be repeated stays in it. An answer or an end may not: if it was not written,
 * only ending all ids helps. */
uint64_t ims_session_note_before(const struct ims_session *s, uint64_t generation, uint64_t now,
				 const struct imsc_event *ev)
{
	uint64_t old = ims_session_note(s), new;
	struct ims_session copy = *s;

	if (ims_session_may_send(s, generation, now, ev))
		return old;
	ims_session_event(&copy, generation, now, ev);
	new = ims_session_note(&copy);
	if (ids(old) & ~ids(new))
		new |= NOTE_UNKNOWN;
	else
		new |= old & (NOTE_SPEECH | NOTE_SPEECH_2);
	for (int i = 0; i < IMS_CALLS; i++)
		if (!noted_filter(new, i))
			new |= old & 15ull << places[i].filter;
	if ((old ^ new) & NOTE_OFFERED) {	/* begun or taken back, perhaps */
		new |= old & 255ull << NOTE_SEQUENCE;
		new = (new & ~NOTE_OFFERED) | NOTE_ADRIFT;
	}
	return new;
}

static enum ims_error fail(struct ims_session *s, enum ims_error e)
{
	FOR_CALLS(c, s)
		idle(s, c);
	s->deadline = 0;
	s->link = IMS_FAILED;
	s->registrations_due = 3;
	s->registration = IMS_UNREGISTERED;
	s->hangups_due = 0;
	return e;
}

/* everything read from now on is newer than all we sent before IMSC_OPEN */
static void answered(struct ims_session *s)
{
	s->deadline = 0;
	s->answers = 0;
	s->doubtful = 0;
	s->link = s->sweep || s->sweep_media ? IMS_SWEEPING : IMS_CONFIRMED;
	if (s->link == IMS_CONFIRMED)
		s->registrations_due = 3;
}

int ims_session_expire(struct ims_session *s, uint64_t now)
{
	if (!s->deadline || now < s->deadline)
		return 0;
	s->deadline = 0;
	if (s->link == IMS_OPENING && s->answered)
		answered(s);		/* the other one was lost with the old port */
	else if (s->link == IMS_OPENING)
		fail(s, IMS_E_NOT_READY);
	else
		FOR_CALLS(c, s)
			if (c->phase == IMS_OFFERED)
				c->phase = IMS_CANCEL_DUE;
	return 1;
}

static int32_t account(const struct ims_session *s, int emergency)
{
	return 2 * s->slot + emergency;
}

/* The modem ends the call without its answer; it stands for refusals no answer can be given for any more. */
static void lost(struct ims_session *s, uint8_t which)
{
	s->refusals_due &= ~which;
	s->refusals_odd &= ~which;
	s->refusals_emergency &= ~which;
	s->sweep |= which;
	s->strays |= which;
}

/* ---- what is due ---- */

static struct imsc_event message(unsigned int slot, enum imsc_type type)
{
	return (struct imsc_event){ .type = type, .dir = IMSC_TO_MODEM, .slot = slot, .account = 2 * slot, .call = IMSC_NO_CALL };
}

static struct imsc_event registration(unsigned int slot, int emergency)
{
	struct imsc_event ev = message(slot, IMSC_REGISTRATION);

	ev.account += emergency;
	return ev;
}

static struct imsc_event about(unsigned int slot, enum imsc_type type, uint8_t id)
{
	struct imsc_event ev = message(slot, type);

	ev.call = id;
	if (type == IMSC_MEDIA_END || type == IMSC_FILTER_STOP)
		ev.account = 0;		/* they have none */
	if (type == IMSC_PROGRESS) {
		ev.step = IMSC_STEP_ENDED;
		ev.cause = IMSC_CAUSE_REFUSED;
		ev.voice = IMSC_SEND | IMSC_RECEIVE;
	}
	return ev;
}

static struct imsc_event refuse(unsigned int slot, uint8_t id, int emergency, uint32_t cause)
{
	struct imsc_event ev = about(slot, IMSC_OUTGOING_REPLY, id);

	ev.account += emergency;
	ev.failed = 1;
	ev.cause = cause;
	return ev;
}

static struct imsc_event stop_filter(unsigned int slot, uint8_t bearer)
{
	struct imsc_event ev = about(slot, IMSC_FILTER_STOP, IMSC_NO_CALL);

	ev.bearer = bearer;
	return ev;
}

static struct imsc_event cancel(unsigned int slot, uint32_t sequence, uint32_t cause)
{
	struct imsc_event ev = message(slot, IMSC_INCOMING_CANCEL);

	ev.sequence = sequence;
	ev.cause = cause;
	return ev;
}

/* the answers to IMSC_CALLS_SWITCH .. IMSC_ATH have the next number */
static int supplementary(enum imsc_type type)
{
	return type == IMSC_CALLS_SWITCH || type == IMSC_END_WAITING || type == IMSC_END_ACTIVE || type == IMSC_END_ALL ||
	       type == IMSC_ATH;
}

int ims_answer(const struct imsc_event *ev, struct imsc_event *out)
{
	struct imsc_event a = message(ev->slot, ev->type + 1);

	a.account = ev->account;
	switch (ev->type) {
	case IMSC_CONFLICT:
		a.call = ev->call;
		break;
	case IMSC_USSD:			/* nobody sends it over IMS; the modem then takes the other way */
		a.failed = 1;
		a.source = ev->source;
		a.toolkit = ev->toolkit;
		break;
	case IMSC_DEREGISTER:
		a.type = IMSC_REGISTRATION;
		break;
	default:
		if (!supplementary(ev->type))
			return 0;
		/* imsd holds calls and takes them back, not the modem */
		a.failed = ev->type == IMSC_CALLS_SWITCH;
	}
	*out = a;
	return 1;
}

static uint8_t lowest(uint8_t which)
{
	uint8_t id = 0;

	while (!(which >> id & 1))
		id++;
	return id;
}

/* the next message of a call that is over for us; 0: there is none */
static int way_out(const struct ims_session *s, const struct ims_call *c, struct imsc_event *ev)
{
	if (c->phase == IMS_CANCEL_DUE) {
		*ev = cancel(s->slot, c->sequence, c->cause);
		return 1;
	}
	if (c->phase != IMS_CALL || !(c->ending || (c->moving == IMS_MOVED && (own_filter(s, c) || c->has_media))))
		return 0;
	if (c->speech && !uncertain(c))
		*ev = about(s->slot, IMSC_SPEECH, c->id);
	else if (own_filter(s, c))
		*ev = stop_filter(s->slot, c->filter);
	else if (c->has_media)
		*ev = about(s->slot, IMSC_MEDIA_END, c->id);
	else if (still_waits(s, c))
		*ev = refuse(s->slot, c->id, 0, c->cause);
	else {
		*ev = about(s->slot, IMSC_PROGRESS, c->id);
		ev->cause = c->cause == IMSC_CAUSE_OTHER_WAY ? IMSC_CAUSE_NORMAL : c->cause;
	}
	return 1;
}

int ims_session_due(const struct ims_session *s, struct imsc_event *ev)
{
	uint8_t refusals = s->refusals_emergency ? s->refusals_emergency : s->refusals_due, rest, id;

	if (s->registration == IMS_REGISTERING) {
		*ev = registration(s->slot, 0);
		ev->registration = 2;
		ev->access = s->access;
	} else if (s->conflicts_due) {
		*ev = message(s->slot, IMSC_CONFLICT_REPLY);
		ev->account += lowest(s->conflicts_due);
	} else if (s->registrations_due & 2)
		*ev = registration(s->slot, 1);
	else if (refusals) {
		id = lowest(refusals);
		*ev = refuse(s->slot, id, s->refusals_odd >> id & 1, IMSC_CAUSE_OTHER_WAY);
	} else if (s->supplementary_due) {
		id = lowest(s->supplementary_due);
		*ev = message(s->slot, IMSC_CALLS_SWITCH_REPLY + 2 * id);
		ev->failed = !id;
	} else if (s->ussd_due) {
		*ev = message(s->slot, IMSC_USSD_REPLY);
		ev->failed = 1;
		ev->source = s->ussd_source;
		ev->toolkit = s->ussd_toolkit;
	} else if ((s->link == IMS_CLOSED || s->link == IMS_FAILED) && s->host != IMS_HOST_OFF)
		*ev = message(s->slot, IMSC_HOST_STATE);
	else if (s->registrations_due)
		*ev = registration(s->slot, 0);
	else if (s->card_due && s->link != IMS_CLOSED && s->link != IMS_FAILED) {
		id = lowest(s->card_due);
		*ev = message(s->slot, id == CARD ? IMSC_CARD : IMSC_CARD_DATA);
		ev->account = 0;
		ev->item = id == CARD ? 0 : id;
		ev->failed = id != CARD && id;
	} else if (s->link == IMS_CLOSED || (s->link == IMS_SWEEPING && !s->sweep_media && !s->sweep)) {
		*ev = message(s->slot, IMSC_OPEN);
		ev->account = 0;
		ev->versions[0] = IMSC_VERSION;
	} else if (s->link == IMS_SWEEPING && s->sweep_media)
		*ev = about(s->slot, IMSC_MEDIA_END, lowest(s->sweep_media));
	else if ((s->link == IMS_SWEEPING || s->link == IMS_CONFIRMED) && s->sweep)
		*ev = about(s->slot, IMSC_PROGRESS, lowest(s->sweep));
	else if (s->link != IMS_CONFIRMED)
		return 0;
	else {
		FOR_CALLS(c, s)
			if (way_out(s, c, ev))
				return 1;
		/* those that are still there have their turn after IMSC_STEP_ENDED */
		rest = s->hangups_due & ~present(s);
		if (!rest)
			return 0;
		*ev = about(s->slot, IMSC_HANGUP_REPLY, lowest(rest));
	}
	if (ev->type == IMSC_HOST_STATE)
		ev->account = 0;
	return 1;
}

/* ---- the course of events ---- */

/* Known to be no emergency call: voice, video and conference. Anything else is treated as one. */
static int emergency_mode(uint32_t mode)
{
	return mode > 2 && mode != 11 && mode != 12 && mode != 21 && mode != 22;
}

static enum ims_error mode(const struct imsc_event *ev)
{
	if (emergency_mode(ev->mode))
		return IMS_E_EMERGENCY;
	return ev->mode ? IMS_E_UNSUPPORTED : IMS_OK;
}

static int same_payload(const struct imsc_payload *a, const struct imsc_payload *b)
{
	return !memcmp(a, b, sizeof(*a));
}

static int same_rtp(const struct imsc_media *a, const struct imsc_media *b)
{
	return a->ipv6 == b->ipv6 && !memcmp(a->local, b->local, 16) && !memcmp(a->remote_rtp, b->remote_rtp, 16) &&
	       !memcmp(a->remote_rtcp, b->remote_rtcp, 16) && a->local_rtp_port == b->local_rtp_port &&
	       a->local_rtcp_port == b->local_rtcp_port && a->remote_rtp_port == b->remote_rtp_port &&
	       a->remote_rtcp_port == b->remote_rtcp_port &&
	       !memcmp(a->bandwidth, b->bandwidth, sizeof(a->bandwidth)) && a->rtcp_interval == b->rtcp_interval &&
	       a->dscp == b->dscp;
}

static int same_dtmf(const struct imsc_media *a, const struct imsc_media *b)
{
	return a->dtmf == b->dtmf && a->dtmf_payload == b->dtmf_payload && a->dtmf_clock == b->dtmf_clock;
}

static int same_codec(const struct imsc_media *a, const struct imsc_media *b)
{
	if (!same_payload(&a->send, &b->send) || a->receive_count != b->receive_count)
		return 0;
	for (uint32_t i = 0; i < a->receive_count; i++)
		if (!same_payload(&a->receive[i], &b->receive[i]))
			return 0;
	return 1;
}

/* A change carries the whole block. The modem ignores differences in groups that are not named, so host and modem would
 * go on with different parameters. */
static enum ims_error change_media(struct imsc_media *old, const struct imsc_media *new)
{
	uint32_t g = new->groups;

	/* the priority belongs to no group */
	if (old->priority != new->priority || (!(g & IMSC_GROUP_BEARER) && old->wlan != new->wlan) ||
	    (!(g & IMSC_GROUP_RTP) && !same_rtp(old, new)) ||
	    (!(g & IMSC_GROUP_DIRECTION) && old->direction != new->direction) ||
	    (!(g & IMSC_GROUP_DTMF) && !same_dtmf(old, new)) ||
	    (!(g & IMSC_GROUP_CODEC) && !same_codec(old, new)))
		return IMS_E_UNMASKED;
	*old = *new;
	old->groups = 0;
	return IMS_OK;
}

/* the voice is circuit switched, the modem looks after both itself */
static void moved(struct ims_call *c)
{
	c->moving = IMS_MOVED;
	c->voice_path = 0;
	c->speech = 0;
}

static enum ims_error outgoing(struct ims_session *s, const struct imsc_event *ev)
{
	uint8_t bit = 1u << ev->call;
	int odd = ev->account == account(s, 1);
	enum ims_error e = odd ? IMS_E_EMERGENCY : mode(ev);
	struct ims_call *c = by_id(s, ev->call);

	if (!e && !ims_session_ready(s))
		e = IMS_E_NOT_READY;
	if (s->doubtful & bit) {	/* may be over by our own message: an answer could stop the modem */
		lost(s, bit);
		return e ? e : IMS_E_NOT_READY;
	}
	/* The modem does not give out an id twice at the same time: seen before, not a new call. Only after a handover it may
	 * have forgotten the old one, and this proves it. The new one is refused like any other second call. */
	if ((c && !uncertain(c)) || s->refusals_due & bit)
		return IMS_E_DUPLICATE;
	if (c)
		moved(c);
	s->hangups_due &= ~bit;		/* too late, it would be taken for the new call */
	s->ended &= ~bit;
	if (!e && ev->unexpected)
		e = IMS_E_UNEXPECTED;
	c = room(s);
	if (!e && !c)
		e = IMS_E_BUSY;
	if (e) {
		s->refusals_due |= bit;
		if (odd)
			s->refusals_odd |= bit;
		if (e == IMS_E_EMERGENCY)
			s->refusals_emergency |= bit;
		return e;
	}
	c->phase = IMS_CALL;
	c->id = ev->call;
	c->reply_due = 1;
	c->cause = IMSC_CAUSE_OTHER_WAY;
	return IMS_OK;
}

static enum ims_error refused(struct ims_session *s, const struct imsc_event *ev)
{
	uint8_t bit = 1u << ev->call;

	if (ev->account != account(s, !!(s->refusals_odd & bit)))
		return IMS_E_FOREIGN;
	if (!ev->failed || ev->cause != IMSC_CAUSE_OTHER_WAY)
		return s->refusals_emergency & bit ? IMS_E_EMERGENCY : IMS_E_ORDER;
	s->refusals_due &= ~bit;
	s->refusals_odd &= ~bit;
	s->refusals_emergency &= ~bit;
	return IMS_OK;
}

static enum ims_error incoming_reply(struct ims_session *s, const struct imsc_event *ev)
{
	uint8_t bit = ev->failed ? 0 : 1u << ev->call;
	struct ims_call *c = offer_of(s), *old = ev->failed ? NULL : by_id(s, ev->call);

	/* Crossed with IMSC_INCOMING_CANCEL, which makes the modem forget the id. */
	if (!c || c->phase != IMS_OFFERED || c->sequence != ev->sequence) {
		if (!s->adrift || s->adrift_sequence != ev->sequence)
			return s->has_offered ? IMS_E_STALE : IMS_E_ORDER;
		s->adrift = 0;
		if (bit & ~s->refusals_due & ~present(s))
			lost(s, bit);
		return IMS_E_STALE;
	}
	if (ev->failed) {
		idle(s, c);
		return IMS_OK;
	}
	/* as with an outgoing one; or it has the id of a call that has moved, and no message would reach the right one */
	if ((s->sweep | s->doubtful) & bit || (old && uncertain(old))) {
		idle(s, c);
		lost(s, bit);
		return IMS_E_NOT_READY;
	}
	/* two calls with one id: no message would reach the right one */
	if ((s->refusals_due | present(s)) & bit) {
		fail(s, IMS_E_REUSED);
		s->left = NOTE_UNKNOWN;
		return IMS_E_REUSED;
	}
	s->hangups_due &= ~bit;
	s->ended &= ~bit;
	c->phase = IMS_CALL;
	c->id = ev->call;
	c->cause = IMSC_CAUSE_NORMAL;
	s->deadline = 0;
	return IMS_OK;
}

static enum ims_error handover_of(struct ims_call *c, const struct imsc_event *ev)
{
	enum ims_moving *m = &c->moving, to;

	switch (ev->handover) {
	case IMSC_HANDOVER_STARTED:
		if (*m == IMS_MOVING)
			return IMS_E_DUPLICATE;
		if (*m == IMS_MOVED || *m == IMS_MOVE_UNCLEAR)
			return IMS_E_ORDER;
		*m = IMS_MOVING;
		return IMS_OK;
	case IMSC_HANDOVER_SUCCEEDED:
		to = IMS_MOVED;
		break;
	case IMSC_HANDOVER_FAILED:
	case IMSC_HANDOVER_CANCELLED:
		to = IMS_MOVE_FAILED;
		break;
	default:
		if (*m == IMS_MOVE_UNCLEAR)
			return IMS_E_DUPLICATE;
		if (*m == IMS_MOVED)
			return IMS_E_ORDER;
		*m = IMS_MOVE_UNCLEAR;
		return IMS_OK;
	}
	if (*m == to)
		return IMS_E_DUPLICATE;
	if (*m == IMS_MOVED)
		return IMS_E_ORDER;
	if (*m != IMS_MOVING && *m != IMS_MOVE_UNCLEAR) {
		*m = IMS_MOVE_UNCLEAR;
		return IMS_E_ORDER;
	}
	*m = to;
	if (to == IMS_MOVED)
		moved(c);
	return IMS_OK;
}

/* It names no call: it is for all of them. */
static enum ims_error handover(struct ims_session *s, const struct imsc_event *ev)
{
	enum ims_error e = IMS_E_NO_CALL, one;

	/* The modem has forgotten all calls, or may have. Those we wanted to refuse cannot be answered any more, and
	 * whatever we ended last may have hit a new one. */
	if (ev->handover == IMSC_HANDOVER_SUCCEEDED || ev->handover == IMSC_HANDOVER_UNKNOWN) {
		lost(s, s->refusals_due);
		s->doubtful |= s->ended;
	}
	FOR_CALLS(c, s) {
		if (c->phase != IMS_CALL)
			continue;
		one = handover_of(c, ev);
		if (e == IMS_E_NO_CALL || !one)
			e = one;
	}
	return e;
}

/* the one an answer without an id means: that which rings, else the last word goes to one that came in */
static struct ims_call *rings(struct ims_session *s)
{
	struct ims_call *any = NULL;

	FOR_CALLS(c, s) {
		if (c->phase != IMS_CALL || !c->incoming)
			continue;
		if (!c->answered)
			return c;
		any = c;
	}
	return any;
}

static enum ims_error from_modem(struct ims_session *s, const struct imsc_event *ev)
{
	struct ims_call *c = ev->type == IMSC_ANSWER && ev->call == IMSC_NO_CALL ? rings(s) : by_id(s, ev->call);
	uint8_t id = c ? c->id : ev->call;
	uint8_t bit = id < IMSC_CALLS ? 1u << id : 0;

	switch (ev->type) {
	case IMSC_INCOMING_REPLY:
		return incoming_reply(s, ev);
	case IMSC_HANDOVER:
		return handover(s, ev);
	default:
		break;
	}

	if (s->refusals_due & bit) {	/* over before we refused it; the refusal is still needed to free the id */
		if (ev->type == IMSC_HANGUP)
			s->hangups_due |= bit;
		else if (ev->type != IMSC_DROPPED)
			return IMS_E_NO_CALL;
		return IMS_OK;
	}
	if (!c)
		return IMS_E_NO_CALL;
	switch (ev->type) {
	case IMSC_ANSWER:
		if (c->answer_due || c->answered)
			return IMS_E_DUPLICATE;
		if (!c->ringing || c->ending)
			return IMS_E_ORDER;
		c->answer_due = 1;
		return IMS_OK;
	case IMSC_HANGUP:
		if (s->hangups_due & bit)
			return IMS_E_DUPLICATE;
		c->ending = 1;
		s->hangups_due |= bit;
		return IMS_OK;
	case IMSC_DROPPED:
		if (c->dropped)
			return IMS_E_DUPLICATE;
		c->dropped = c->ending = 1;
		c->answer_due = 0;
		return IMS_OK;
	case IMSC_RTP_ARRIVED:
		c->rtp_arrived = c->has_media;
		return IMS_OK;
	case IMSC_RTP_MISSING:
		c->rtp_arrived = 0;
		return IMS_OK;
	default:
		return IMS_E_OTHER;
	}
}

/* another call has the sound */
static int sounds_beside(const struct ims_session *s, const struct ims_call *c)
{
	FOR_CALLS(o, s)
		if (o != c && o->speech)
			return 1;
	return 0;
}

static enum ims_error progress(struct ims_session *s, struct ims_call *c, const struct imsc_event *ev)
{
	int on = (ev->step == IMSC_STEP_ALERTING && ev->network_tone) || (ev->step == IMSC_STEP_ACTIVE && !ev->holder);

	if (ev->step == IMSC_STEP_ENDED) {
		/* a second call has got the id: first its refusal, this would end it unanswered */
		if (s->refusals_due >> c->id & 1)
			return IMS_E_ORDER;
		/* once moved, the call goes on without us */
		if (uncertain(c) && !c->ending)
			return IMS_E_HANDOVER;
		/* afterwards speech can no longer be switched off without stopping the modem */
		if (c->has_media || own_filter(s, c) || (c->speech && !uncertain(c)))
			return IMS_E_ORDER;
		if (uncertain(c))
			s->doubtful |= 1u << c->id;
		s->ended |= 1u << c->id;
		idle(s, c);
		return IMS_OK;
	}
	if (c->moving == IMS_MOVING || uncertain(c))
		return IMS_E_HANDOVER;
	if (on && c->ending)
		return IMS_E_ORDER;
	if (on && !c->has_media)
		return IMS_E_NO_MEDIA;
	if (on || ev->step == IMSC_STEP_ALERTING) {
		/* the modem has one voice path: this takes it from the other call, or switches it off */
		if (sounds_beside(s, c))
			return IMS_E_ORDER;
		FOR_CALLS(o, s)
			o->voice_path = 0;
		c->voice_path = on;
	}
	if (ev->step == IMSC_STEP_HELD || ev->step == IMSC_STEP_ACTIVE)
		c->held = ev->step == IMSC_STEP_HELD && !ev->holder;
	return IMS_OK;
}

static enum ims_error offer(struct ims_session *s, uint64_t now, const struct imsc_event *ev)
{
	struct ims_call *c;

	if (!ims_session_ready(s) || s->registration != IMS_REGISTERED)
		return IMS_E_NOT_READY;
	if (!ims_session_has_room(s))
		return IMS_E_BUSY;
	c = room(s);
	if ((s->adrift && s->adrift_sequence == ev->sequence) || (s->has_offered && s->last_sequence == ev->sequence))
		return IMS_E_REUSED;
	s->has_offered = 1;
	s->last_sequence = ev->sequence;
	c->phase = IMS_OFFERED;
	c->incoming = 1;
	c->sequence = ev->sequence;
	c->cause = IMSC_CAUSE_TIMEOUT;
	s->deadline = now + s->limits.offer;
	return IMS_OK;
}

static enum ims_error start_filter(struct ims_session *s, const struct imsc_event *ev)
{
	struct ims_call *c = by_id(s, ev->call);

	if (!c)
		return IMS_E_NO_CALL;
	if (c->moving == IMS_MOVING || uncertain(c))
		return IMS_E_HANDOVER;
	FOR_CALLS(o, s)
		if (o->filter == ev->bearer || (o->has_media && !o->media.wlan && o->media.voice_bearer == ev->bearer))
			return IMS_E_DUPLICATE;		/* the latter: its media end next */
	if (c->filter)
		return IMS_E_DUPLICATE;
	if (c->ending)
		return IMS_E_ORDER;
	c->filter = ev->bearer;
	return IMS_OK;
}

static enum ims_error end_filter(struct ims_session *s, const struct imsc_event *ev)
{
	FOR_CALLS(c, s) {
		if (!c->filter || c->filter != ev->bearer)
			continue;
		if (!own_filter(s, c) || (c->speech && !uncertain(c) && !c->media.wlan))
			return IMS_E_ORDER;
		c->filter = 0;
		c->rtp_arrived = 0;
		return IMS_OK;
	}
	return IMS_E_NO_MEDIA;
}

/* The filter of a call that has gone to WLAN ends next, unless the other call goes on with it. */
static enum ims_error change_access(struct ims_session *s, struct ims_call *c, const struct imsc_media *new)
{
	enum ims_error e = c->has_media ? change_media(&c->media, new) : IMS_E_NO_MEDIA;

	if (e)
		return e;
	if (!new->wlan)
		c->filter = new->voice_bearer;
	else if (!own_filter(s, c))
		c->filter = 0;
	return IMS_OK;
}

/* there is a filter for this bearer, whichever call it was for */
static int filtered(const struct ims_session *s, uint8_t bearer)
{
	FOR_CALLS(c, s)
		if (c->filter && c->filter == bearer)
			return 1;
	return 0;
}

static enum ims_error to_modem(struct ims_session *s, uint64_t now, const struct imsc_event *ev)
{
	struct ims_call *c = ev->type == IMSC_INCOMING_CANCEL ? offer_of(s) : by_id(s, ev->call);
	uint8_t bit = ev->call < IMSC_CALLS ? 1u << ev->call : 0;
	int frozen;

	switch (ev->type) {
	case IMSC_INCOMING_OFFER:
		return offer(s, now, ev);
	case IMSC_INCOMING_CANCEL:
		if (!c || c->sequence != ev->sequence)
			return IMS_E_ORDER;
		idle(s, c);
		return IMS_OK;
	case IMSC_HANGUP_REPLY:
		if (!(s->hangups_due & bit))
			return IMS_E_NO_CALL;
		if (c)
			return IMS_E_ORDER;	/* first speech off, end of media, IMSC_STEP_ENDED */
		s->hangups_due &= ~bit;
		return IMS_OK;
	case IMSC_FILTER_START:
		return start_filter(s, ev);
	case IMSC_FILTER_STOP:
		return end_filter(s, ev);
	case IMSC_HANDOVER_CALLS:
		return present(s) ? IMS_OK : IMS_E_NO_CALL;
	default:
		break;
	}

	/* everything else needs the call; a wrong id can stop the modem */
	if (!c)
		return IMS_E_NO_CALL;
	if (ev->type == IMSC_PROGRESS)
		return progress(s, c, ev);
	if (ev->type == IMSC_MEDIA_END) {
		if (!c->has_media)
			return IMS_E_NO_MEDIA;
		/* as long as the modem knows the call, it is told first that speech is over */
		if (own_filter(s, c) || (c->speech && !uncertain(c)))
			return IMS_E_ORDER;
		c->has_media = c->voice_path = c->rtp_arrived = c->filter = 0;
		memset(&c->media, 0, sizeof(c->media));
		return IMS_OK;
	}
	if (uncertain(c))
		return IMS_E_HANDOVER;
	frozen = c->moving == IMS_MOVING;

	switch (ev->type) {
	case IMSC_OUTGOING_REPLY:
		if (!c->reply_due)
			return IMS_E_ORDER;
		/* the modem forgets the id at once, and the next call may have it */
		if (ev->failed && (c->speech || own_filter(s, c) || c->has_media))
			return IMS_E_ORDER;
		c->reply_due = 0;
		if (ev->failed)
			idle(s, c);
		return IMS_OK;
	case IMSC_INCOMING_RING:
		if (!c->incoming || c->ringing || c->ending)
			return IMS_E_ORDER;
		c->ringing = 1;
		return IMS_OK;
	case IMSC_ANSWER_REPLY:
		if (!c->answer_due)
			return IMS_E_ORDER;
		c->answer_due = 0;
		c->answered = !ev->failed;
		if (ev->failed)		/* unlike above the modem keeps the id */
			c->ending = 1;
		return IMS_OK;
	case IMSC_SIP_STATUS:
		return IMS_OK;
	case IMSC_SPEECH:
		if (ev->on == c->speech)
			return IMS_E_DUPLICATE;
		if (ev->on && frozen)
			return IMS_E_HANDOVER;
		if (ev->on && (c->ending || sounds_beside(s, c)))
			return IMS_E_ORDER;
		c->speech = ev->on;
		return IMS_OK;
	case IMSC_MEDIA_SETUP:
	case IMSC_MEDIA_CHANGE:
		if (frozen)
			return IMS_E_HANDOVER;
		if (c->ending)
			return IMS_E_ORDER;
		/* no bearer, no filter */
		if (!ev->media.wlan && (c->has_media || ev->type == IMSC_MEDIA_SETUP))
			/* the filter of the other call will do; no confirmed way to move one to another bearer */
			if (c->filter ? c->filter != ev->media.voice_bearer : (c->has_media && !c->media.wlan) || !filtered(s, ev->media.voice_bearer))
				return IMS_E_ORDER;
		if (ev->type == IMSC_MEDIA_CHANGE)
			return change_access(s, c, &ev->media);
		if (c->has_media)	/* the modem would throw away the running media */
			return IMS_E_DUPLICATE;
		c->has_media = 1;
		if (!ev->media.wlan)
			c->filter = ev->media.voice_bearer;
		c->media = ev->media;
		c->media.groups = 0;
		return IMS_OK;
	default:
		return IMS_E_OTHER;
	}
}

static enum ims_error versions(struct ims_session *s, const struct imsc_event *ev)
{
	int late = s->answers > 0;

	s->answers -= late;
	if (s->link == IMS_FAILED || (s->link == IMS_CLOSED && late))
		return IMS_E_NOT_READY;
	if (s->link != IMS_OPENING) {
		/* unasked: the modem has started afresh and knows none of the calls so far */
		s->refusals_due = s->refusals_odd = s->refusals_emergency = 0;
		fail(s, IMS_OK);
		s->left = NOTE_UNKNOWN;
		return IMS_E_ORDER;
	}
	if (ev->versions[0] != IMSC_VERSION || ev->versions[1] != IMSC_MESSAGES)
		return fail(s, IMS_E_VERSION);
	s->answered = 1;
	if (!s->answers)
		answered(s);
	return IMS_OK;
}

/* the call or offer is over for us */
static void end(struct ims_session *s, struct ims_call *c)
{
	if (c->phase == IMS_CALL)
		c->ending = 1;
	if (c->phase == IMS_OFFERED) {
		c->phase = IMS_CANCEL_DUE;
		s->deadline = 0;
	}
}

static void end_all(struct ims_session *s)
{
	FOR_CALLS(c, s)
		end(s, c);
}

/* AT+CHLD=0 and 1: with one call the second one means it, whatever it does */
static void end_some(struct ims_session *s, int waiting)
{
	int several = s->calls[0].phase != IMS_IDLE && s->calls[1].phase != IMS_IDLE;

	FOR_CALLS(c, s) {
		int rings = c->phase != IMS_CALL || (c->incoming && !c->answered);

		if (waiting ? c->held || (rings && several) : !several || (!c->held && !rings))
			end(s, c);
	}
}

static enum ims_error host_state(struct ims_session *s, const struct imsc_event *ev)
{
	if (!ev->on) {		/* no new calls; those there are still have their way out */
		s->host = IMS_HOST_OFF;
		s->registration = IMS_UNREGISTERED;
		s->registrations_due = s->link == IMS_CLOSED ? 2 : 3;
		end_all(s);
		s->deadline = s->link == IMS_OPENING ? s->deadline : 0;
		return IMS_OK;
	}
	if (s->link != IMS_CONFIRMED)
		return IMS_E_NOT_READY;
	if (s->host == IMS_HOST_READY)
		return IMS_E_DUPLICATE;
	if (s->was_ready || s->registrations_due)
		return IMS_E_ORDER;
	s->host = IMS_HOST_READY;
	s->was_ready = 1;
	return IMS_OK;
}

/* for ids the modem may not know; NO_CALL if it is not about one of them */
static enum ims_error sweep(struct ims_session *s, const struct imsc_event *ev)
{
	uint8_t bit = 1u << ev->call;

	if (s->link == IMS_SWEEPING && ev->type == IMSC_MEDIA_END && s->sweep_media & bit) {
		s->sweep_media &= ~bit;
		return IMS_OK;
	}
	if (ev->type != IMSC_PROGRESS || ev->step != IMSC_STEP_ENDED || !(s->sweep & bit) ||
	    (s->link != IMS_SWEEPING && s->link != IMS_CONFIRMED))
		return IMS_E_NO_CALL;
	if (s->sweep_media & bit || s->refusals_due & bit)
		return IMS_E_ORDER;
	s->sweep &= ~bit;
	s->strays &= ~bit;
	s->doubtful |= bit;
	return IMS_OK;
}

/* what waits for an answer in every state */
static enum ims_error ask(struct ims_session *s, const struct imsc_event *ev)
{
	int odd = ev->account == account(s, 1);
	uint8_t bit;

	switch (ev->type) {
	case IMSC_CONFLICT:
		s->conflicts_due |= 1u << odd;
		end_all(s);
		return IMS_OK;
	case IMSC_CONFLICT_REPLY:
		s->conflicts_due &= ~(1u << odd);
		return IMS_OK;
	case IMSC_USSD:
		s->ussd_due = 1;
		s->ussd_source = ev->source;
		s->ussd_toolkit = ev->toolkit;
		return odd ? IMS_E_EMERGENCY : IMS_OK;
	case IMSC_USSD_REPLY:
		if (!s->ussd_due)
			return IMS_E_ORDER;
		s->ussd_due = 0;
		return IMS_OK;
	case IMSC_DEREGISTER:
		s->registrations_due |= 1u << odd;
		if (!odd)
			s->registration = IMS_UNREGISTERED;
		return IMS_OK;
	default:
		break;
	}
	if (supplementary(ev->type)) {
		s->supplementary_due |= 1u << (ev->type - IMSC_CALLS_SWITCH) / 2;
		if (ev->type == IMSC_END_ALL || ev->type == IMSC_ATH)
			end_all(s);
		else if (ev->type != IMSC_CALLS_SWITCH)
			end_some(s, ev->type == IMSC_END_WAITING);
		return IMS_OK;
	}
	if (ev->dir != IMSC_TO_MODEM || !supplementary(ev->type - 1))
		return IMS_E_OTHER;
	bit = 1u << (ev->type - IMSC_CALLS_SWITCH_REPLY) / 2;
	if (!(s->supplementary_due & bit))
		return IMS_E_ORDER;
	s->supplementary_due &= ~bit;
	return IMS_OK;
}

/* the SIM is read once more after every IMSC_OPEN */
static enum ims_error card(struct ims_session *s, const struct imsc_event *ev)
{
	uint8_t bit = 1u << (ev->type == IMSC_CARD || ev->type == IMSC_CARD_QUERY ? CARD : ev->item);

	if (ev->dir == IMSC_FROM_MODEM) {
		if (s->link == IMS_CLOSED || s->link == IMS_FAILED)
			return IMS_E_NOT_READY;
		s->card_due |= bit;
		return IMS_OK;
	}
	if (!(s->card_due & bit))
		return IMS_E_ORDER;
	s->card_due &= ~bit;
	return IMS_OK;
}

void ims_session_end(struct ims_session *s, unsigned int index, uint8_t cause)
{
	struct ims_call *c = &s->calls[index];

	if (c->phase == IMS_IDLE || c->ending || c->moving == IMS_MOVED)
		return;
	if (c->phase == IMS_OFFERED && cause != IMSC_CAUSE_LOST && cause != IMSC_CAUSE_TIMEOUT)
		cause = IMSC_CAUSE_NORMAL;		/* all that fits there */
	end(s, c);
	c->cause = cause;
}

static enum ims_error registered(struct ims_session *s, const struct imsc_event *ev)
{
	if (!ev->registration) {
		s->registrations_due &= ~(1u << (ev->account & 1));
		if (ev->account == account(s, 0) && s->registration != IMS_ASKED)
			s->registration = IMS_UNREGISTERED;
		return IMS_OK;
	}
	if (ev->account == account(s, 1))
		return IMS_E_EMERGENCY;
	if (!ims_session_ready(s) || !s->has_profile)
		return IMS_E_NOT_READY;
	/* the modem takes this while it is registered, as another access and nothing else */
	if (ev->registration == 2 && s->registration == IMS_REGISTERED && !(s->registrations_due & 1) && ev->access != s->access) {
		s->access = ev->access;
		return IMS_OK;
	}
	if (ev->registration == 1 ? s->registration != IMS_ASKED || s->registrations_due & 1 : s->registration != IMS_REGISTERING)
		return IMS_E_ORDER;
	s->registration++;
	s->access = ev->access;
	return IMS_OK;
}

static enum ims_error event(struct ims_session *s, uint64_t now, const struct imsc_event *ev)
{
	enum ims_error e;

	switch (ev->type) {
	case IMSC_OPEN:
		if (ev->versions[0] != IMSC_VERSION)
			return IMS_E_VERSION;
		if (!(s->link == IMS_CLOSED && s->host == IMS_HOST_OFF) &&
		    !(s->link == IMS_SWEEPING && !s->sweep && !s->sweep_media))
			return IMS_E_ORDER;
		s->link = IMS_OPENING;
		s->answers += s->answers < 3;
		s->answered = 0;
		s->deadline = now + s->limits.versions;
		return IMS_OK;
	case IMSC_VERSIONS:
		return versions(s, ev);
	case IMSC_HOST_STATE:
		return host_state(s, ev);
	case IMSC_CARD_QUERY:
	case IMSC_CARD:
	case IMSC_CARD_READ:
	case IMSC_CARD_DATA:
		return card(s, ev);
	case IMSC_FILTER_START:
	case IMSC_FILTER_STOP:
	case IMSC_MEDIA_SETUP:
	case IMSC_MEDIA_CHANGE:
	case IMSC_MEDIA_END:		/* no account in these */
		if (ev->type == IMSC_MEDIA_END && !sweep(s, ev))
			return IMS_OK;
		return s->link == IMS_CONFIRMED ? to_modem(s, now, ev) : IMS_E_NOT_READY;
	default:
		break;
	}

	if (ev->account != account(s, 0) && ev->account != account(s, 1))
		return IMS_E_FOREIGN;
	/* these have to work in every state */
	e = ask(s, ev);
	if (e != IMS_E_OTHER)
		return e;
	switch (ev->type) {
	case IMSC_REGISTER:
		if (ev->account == account(s, 0)) {
			if (!ims_session_ready(s))
				return IMS_E_NOT_READY;
			/* Already there for us: a late "not registered" has crossed it. From there on all three states in turn
			 * are right wherever the modem is. */
			if (s->registration > IMS_ASKED)
				s->registrations_due |= 1;
			s->registration = IMS_ASKED;
			s->access = ev->access;
			return IMS_OK;		/* for the IMS service */
		}
		s->registrations_due |= 2;
		return IMS_E_EMERGENCY;
	case IMSC_REGISTRATION:
		return registered(s, ev);
	case IMSC_OUTGOING:
		return outgoing(s, ev);
	case IMSC_OUTGOING_REPLY:
		if (s->refusals_due >> ev->call & 1)
			return refused(s, ev);
		break;
	default:
		break;
	}
	if (ev->type == IMSC_HANDOVER && s->link != IMS_CONFIRMED && ev->account == account(s, 0))
		handover(s, ev);
	if (ev->account != account(s, 0))
		return IMS_E_EMERGENCY;
	if (ev->type != IMSC_PROFILE) {
		e = mode(ev);
		if (e)
			return e;
	}
	if (ev->type == IMSC_PROGRESS) {
		e = sweep(s, ev);
		if (e != IMS_E_NO_CALL)
			return e;
	}
	if (s->link != IMS_CONFIRMED)
		return IMS_E_NOT_READY;
	if (ev->type == IMSC_PROFILE) {
		s->profile = ev->profile;
		s->has_profile = 1;
		return IMS_OK;
	}
	return ev->dir == IMSC_FROM_MODEM ? from_modem(s, ev) : to_modem(s, now, ev);
}

enum ims_error ims_session_event(struct ims_session *s, uint64_t generation, uint64_t now, const struct imsc_event *ev)
{
	enum ims_error e;

	if (!s->generation || generation != s->generation)
		return IMS_E_GENERATION;
	if (ev->slot != s->slot)
		return IMS_E_FOREIGN;
	ims_session_expire(s, now);
	e = event(s, now, ev);
	if (s->link == IMS_CONFIRMED && s->host == IMS_HOST_READY && all_idle(s) && s->doubtful && !s->sweep &&
	    !s->hangups_due)
		start(s);
	return e;
}

static uint32_t locked(const struct ims_session *s, const struct imsc_event *ev)
{
	const struct imsc_media *m = &ev->media;
	uint32_t l = ev->locked;

	if (!s->has_profile || (ev->type != IMSC_MEDIA_SETUP && ev->type != IMSC_MEDIA_CHANGE))
		return l;
	l &= ~(IMSC_LOCK_RTCP_INTERVAL | IMSC_LOCK_QOS);
	if (m->rtcp_interval != s->profile.rtcp_interval)
		l |= IMSC_LOCK_RTCP_INTERVAL;
	if (m->dscp != s->profile.dscp || m->priority != s->profile.priority)
		l |= IMSC_LOCK_QOS;
	return l;
}

enum ims_error ims_session_may_send(const struct ims_session *s, uint64_t generation, uint64_t now,
				    const struct imsc_event *ev)
{
	struct ims_session copy = *s;
	enum ims_error e;

	if (ev->dir != IMSC_TO_MODEM)
		return IMS_E_DIRECTION;
	e = ims_session_event(&copy, generation, now, ev);
	return e ? e : locked(s, ev) ? IMS_E_LOCKED : IMS_OK;
}

/* ---- without a session ---- */

#define IDS	(7ull << NOTE_CALL | 7ull << NOTE_CALL_2)

int ims_note_open(uint64_t note)
{
	return !!(note & ~NOTE_KEPT);
}

uint64_t ims_note_add(uint64_t note, unsigned int slot, const struct imsc_event *ev)
{
	if (ev->type == IMSC_VERSIONS && ev->slot == slot && note >> NOTE_ANSWERS & 3)
		return note - (1ull << NOTE_ANSWERS);
	if (ev->dir != IMSC_FROM_MODEM || ev->slot != slot || ev->account < 0 || ev->account / 2 != (int32_t)slot)
		return note;
	switch (ev->type) {
	case IMSC_OUTGOING:
		if (note & NOTE_CROSSED)
			return note | NOTE_UNKNOWN;
		note |= 1ull << ev->call;
		if (ev->account & 1)
			note |= 1ull << NOTE_ODD << ev->call;
		if (ev->account & 1 || emergency_mode(ev->mode))
			note |= 1ull << NOTE_EMERGENCY << ev->call;
		return note;
	case IMSC_INCOMING_REPLY:
		if (!(note & (NOTE_OFFERED | NOTE_ADRIFT)) || (note >> NOTE_SEQUENCE & 255) != ev->sequence)
			return note;
		note &= ~(NOTE_OFFERED | NOTE_ADRIFT | 255ull << NOTE_SEQUENCE);
		if (ev->failed)
			return note;
		if (note & NOTE_CROSSED)	/* cannot be told from what was ended */
			return note | NOTE_UNKNOWN;
		for (int i = 0; i < IMS_CALLS; i++)
			if (!noted_id(note, i))
				return note | (uint64_t)ev->call << places[i].id;
		return note | NOTE_UNKNOWN;	/* no room */
	case IMSC_HANGUP:		/* no longer to be made another way */
	case IMSC_DROPPED:
		if (ev->call == noted_id(note, 0) || ev->call == noted_id(note, 1))
			note &= ~of_id(ev->call);
		return note;
	case IMSC_HANDOVER:
		if (ev->handover == IMSC_HANDOVER_SUCCEEDED || ev->handover == IMSC_HANDOVER_UNKNOWN)
			note = (note & ~(NOTE_WAITING | IDS | NOTE_SPEECH | NOTE_SPEECH_2)) | NOTE_UNKNOWN | NOTE_CROSSED;
		return note;
	default:
		return note;
	}
}

int ims_rescue(uint64_t *note, unsigned int slot, struct imsc_event out[IMS_RESCUE_MAX])
{
	uint64_t n = *note;
	uint8_t first = n >> NOTE_EMERGENCY, last = n & ~n >> NOTE_EMERGENCY, all;
	int count = 0;

	out[count++] = registration(slot, 1);
	out[count++] = message(slot, IMSC_CONFLICT_REPLY);	/* one that nobody has noted; ignored if there is none */
	for (uint8_t id = 1; id < IMSC_CALLS; id++)
		if (first >> id & 1)
			out[count++] = refuse(slot, id, n >> NOTE_ODD >> id & 1, IMSC_CAUSE_OTHER_WAY);
	out[count] = message(slot, IMSC_HOST_STATE);
	out[count++].account = 0;
	/* one that began in between; from here on the modem lets none begin */
	out[count++] = registration(slot, 1);
	out[count++] = registration(slot, 0);

	for (int i = 0; i < IMS_CALLS; i++)
		if (n & places[i].speech && noted_id(n, i))
			out[count++] = about(slot, IMSC_SPEECH, noted_id(n, i));
	for (int i = 0; i < IMS_CALLS; i++)
		if (noted_filter(n, i) && !(i && noted_filter(n, i) == noted_filter(n, 0)))
			out[count++] = stop_filter(slot, noted_filter(n, i));
	if (n & NOTE_OFFERED)
		out[count++] = cancel(slot, n >> NOTE_SEQUENCE & 255, IMSC_CAUSE_LOST);
	all = n & NOTE_UNKNOWN ? ALL : (1u << noted_id(n, 0) | 1u << noted_id(n, 1)) & ALL;
	for (uint8_t id = 1; id < IMSC_CALLS; id++)
		if (all >> id & 1)
			out[count++] = about(slot, IMSC_MEDIA_END, id);
	for (uint8_t id = 1; id < IMSC_CALLS; id++)
		if (last >> id & 1)
			out[count++] = refuse(slot, id, 0, IMSC_CAUSE_OTHER_WAY);
	if (!(n & NOTE_UNKNOWN))
		all &= ~last;		/* the refusal has freed it */
	for (uint8_t id = 1; id < IMSC_CALLS; id++)
		if (all >> id & 1)
			out[count++] = about(slot, IMSC_PROGRESS, id);
	*note = (n & (NOTE_CROSSED | 3ull << NOTE_ANSWERS)) | (n & NOTE_UNKNOWN ? NOTE_CROSSED : 0);
	if (n & NOTE_ADRIFT)
		*note |= n & (NOTE_ADRIFT | 255ull << NOTE_SEQUENCE);
	return count;
}

int ims_note_unknown(uint64_t note)
{
	return !!(note & NOTE_UNKNOWN);
}

/* what a note says of a call that has not been ended */
static uint64_t holds(uint64_t note, uint8_t id)
{
	if (note & NOTE_UNKNOWN)
		return NOTE_UNKNOWN;
	for (int i = 0; i < IMS_CALLS; i++)
		if (noted_id(note, i) == id)
			return note & 7ull << places[i].id;
	return 0;
}

uint64_t ims_rescue_left(uint64_t before, uint64_t after, const struct imsc_event out[IMS_RESCUE_MAX], int count, int from)
{
	/* never more unknown than it was: ending every call would end one that has not been read yet as well */
	uint64_t n = after;
	int ended = 0;

	for (int i = 0; i < from; i++)
		ended |= out[i].type == IMSC_PROGRESS;
	if (!ended)		/* nothing unread was ended so far */
		n = (n & ~NOTE_CROSSED) | (before & NOTE_CROSSED);
	if (from && out[from - 1].type == IMSC_INCOMING_CANCEL)		/* perhaps */
		n |= NOTE_ADRIFT | (before & 255ull << NOTE_SEQUENCE);
	if (from && out[from - 1].type == IMSC_PROGRESS)
		n |= holds(before, out[from - 1].call);
	for (int i = from; i < count; i++) {
		if (out[i].type == IMSC_SPEECH)
			n |= places[out[i].call != noted_id(before, 0)].speech;	/* the call is there as long as this has not been said */
		else if (out[i].type == IMSC_FILTER_STOP)
			n |= (uint64_t)out[i].bearer << NOTE_FILTER << (n >> NOTE_FILTER & 15 ? NOTE_FILTER_2 - NOTE_FILTER : 0);
		else if (out[i].type == IMSC_INCOMING_CANCEL)
			n |= before & (NOTE_OFFERED | 255ull << NOTE_SEQUENCE);
		else if (out[i].type == IMSC_OUTGOING_REPLY)
			n |= before & of_id(out[i].call);
		else if (out[i].type == IMSC_PROGRESS)
			n |= holds(before, out[i].call);
	}
	/* Refused, perhaps: never a second time, but the call ends. None can have begun since with its id. */
	if (from && out[from - 1].type == IMSC_OUTGOING_REPLY && !(before >> NOTE_EMERGENCY >> out[from - 1].call & 1) &&
	    !(n & NOTE_UNKNOWN))
		for (int i = 0; i < IMS_CALLS; i++)
			if (!noted_id(n, i) || noted_id(n, i) == out[from - 1].call)
				return n | (uint64_t)out[from - 1].call << places[i].id;
	return n;
}

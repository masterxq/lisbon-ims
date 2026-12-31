/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Frames are made up here, with offsets and numbers written out a second time on purpose: the test must not take over
 * a mistake of the decoder. Addresses are those reserved for documentation.
 */
#include "imsc.h"
#include "session.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define VERSIONS	0x186a8
#define OPEN		0x186ac
#define HOST		0x186ad
#define REGISTER	0x186b7
#define REGISTRATION	0x186ba
#define PROGRESS	0x186d3
#define SIP		0x186d4
#define SPEECH		0x186d5
#define OUTGOING	0x186d6
#define OUT_REPLY	0x186d7
#define CANCEL		0x186d8
#define OFFER		0x186d9
#define IN_REPLY	0x186da
#define RING		0x186db
#define DROPPED		0x186dc
#define ANSWER		0x186dd
#define ANSWER_REPLY	0x186de
#define HANGUP		0x186df
#define HANGUP_REPLY	0x186e0
#define HANDOVER	0x186e1
#define HANDOVER_CALLS	0x186e2
#define SETUP		0x186ea
#define CHANGE		0x186eb
#define END		0x186ec
#define RTP_MISSING	0x18702
#define RTP_ARRIVED	0x18708
#define PROFILE		0x186b6
#define FILTER_START	0x1870e
#define FILTER_STOP	0x1870f
#define CARD_QUERY	0x186ae
#define CARD		0x186af
#define CARD_READ	0x186b0
#define CARD_DATA	0x186b1
#define DEREGISTER	0x186b9
#define SWITCH		0x186f1
#define END_WAITING	0x186f3
#define END_ACTIVE	0x186f5
#define END_ALL		0x186f7
#define ATH		0x186fd
#define USSD		0x1870a
#define CONFLICT	0x18724

#define ACCOUNT	2
#define EMERGENCY 3
#define SLOT	1
#define GEN	4

static const struct { uint32_t msg; int to_modem; unsigned int size; } table[] = {
	{ VERSIONS, 0, 208 }, { OPEN, 1, 4 }, { HOST, 1, 4 }, { PROGRESS, 1, 552 }, { SIP, 1, 144 }, { SPEECH, 1, 12 },
	{ OUTGOING, 0, 392 }, { OUT_REPLY, 1, 296 }, { CANCEL, 1, 12 }, { OFFER, 1, 264 }, { IN_REPLY, 0, 136 },
	{ RING, 1, 520 }, { DROPPED, 0, 128 }, { ANSWER, 0, 128 }, { ANSWER_REPLY, 1, 16 }, { HANGUP, 0, 128 },
	{ HANGUP_REPLY, 1, 16 }, { HANDOVER, 0, 8 }, { HANDOVER_CALLS, 1, 732 }, { SETUP, 1, 2516 }, { CHANGE, 1, 2512 },
	{ END, 1, 2512 }, { RTP_MISSING, 0, 128 }, { RTP_ARRIVED, 0, 128 },
	{ PROFILE, 0, 2784 }, { FILTER_START, 1, 8 }, { FILTER_STOP, 1, 8 },
	{ REGISTER, 0, 124 }, { REGISTRATION, 1, 32 },
	{ CARD_QUERY, 0, 4 }, { CARD, 1, 5 }, { CARD_READ, 0, 4 }, { CARD_DATA, 1, 264 }, { DEREGISTER, 0, 120 },
	{ SWITCH, 0, 124 }, { SWITCH + 1, 1, 16 }, { END_WAITING, 0, 124 }, { END_WAITING + 1, 1, 16 }, { END_ACTIVE, 0, 124 },
	{ END_ACTIVE + 1, 1, 16 }, { END_ALL, 0, 124 }, { END_ALL + 1, 1, 16 }, { ATH, 0, 124 }, { ATH + 1, 1, 16 },
	{ USSD, 0, 1176 }, { USSD + 1, 1, 12 }, { CONFLICT, 0, 128 }, { CONFLICT + 1, 1, 16 },
};
#define TYPES (sizeof(table) / sizeof(table[0]))

static int checks, failures;
static const char *test;

#define CHECK(c) check(!!(c), #c, __LINE__)
static void check(int ok, const char *what, int line)
{
	checks++;
	if (!ok) {
		failures++;
		if (failures <= 40)
			printf("FAIL %s, line %d: %s\n", test, line, what);
	}
}

#define SAME(got, want) same(got, want, __LINE__)
static void same(enum ims_error got, enum ims_error want, int line)
{
	checks++;
	if (got != want) {
		failures++;
		if (failures <= 40)
			printf("FAIL %s, line %d: %s instead of %s\n", test, line, ims_error_name(got), ims_error_name(want));
	}
}

/* ---- frames ---- */

struct frame {
	uint8_t b[4096];
	size_t len;
	int to_modem;
};

static void put(struct frame *f, size_t at, int size, uint32_t v)
{
	for (; size--; v >>= 8)
		f->b[at++] = v;
}

/* offset of the media block and of the media parameters in the frame */
static size_t block(uint32_t msg)
{
	return msg == SETUP ? 68 : 64;
}

/* bit rate 0..6, narrow to super wide band, DTX, one channel; the places differ in the list */
static void evs(struct frame *f, size_t at, int entry)
{
	put(f, at, 1, 1);
	put(f, at + 3, 2, 0x0101);
	put(f, at + (entry ? 5 : 0x14), 2, 0x0101);
	for (int i = 0; i < 3; i++) {
		put(f, at + 8 + 2 * i, 2, 0x0600);
		put(f, at + 14 + 2 * i, 2, 0x0200);
	}
}

static struct frame frame(uint32_t msg, uint32_t call)
{
	struct frame f = { .len = 3456 };
	size_t p = block(msg), m = p + 0x20;
	unsigned int size = 0;

	for (size_t i = 0; i < TYPES; i++)
		if (table[i].msg == msg) {
			size = table[i].size;
			f.to_modem = table[i].to_modem;
		}
	put(&f, 0, 4, msg);
	put(&f, 4, 2, 900);
	put(&f, 6, 1, f.to_modem ? 2 : 0);
	put(&f, 8, 4, SLOT);
	put(&f, 16, 4, size);
	switch (msg) {
	case VERSIONS:
		put(&f, 68, 4, 1);
		/* fall through */
	case OPEN:
		put(&f, 64, 4, 121);
		break;
	case HOST:
		put(&f, 64, 4, 1);
		break;
	case PROFILE:
		memset(f.b + 64, 0xa5, size);
		put(&f, 64, 1, ACCOUNT);
		put(&f, 64 + 0x8cc, 4, 5000);
		put(&f, 64 + 0x8d8, 4, 40);
		put(&f, 64 + 0x8dc, 4, 5);
		put(&f, 64 + 0x91e, 1, 240);
		put(&f, 64 + 0x91f, 1, 20);
		break;
	case FILTER_START:
	case FILTER_STOP:
		put(&f, 64, 1, 2);
		put(&f, 68, 4, 7);
		break;
	case REGISTER:
		memset(f.b + 64, 0xa5, size);
		put(&f, 65, 1, 3);
		/* fall through */
	case REGISTRATION:
		put(&f, 64, 1, ACCOUNT);
		break;
	case DEREGISTER:
		memset(f.b + 64, 0xa5, size);
		put(&f, 64, 4, ACCOUNT | 7 << 8 | 9 << 16);
		break;
	case CARD:
		put(&f, 64, 2, 0x0301);
		break;
	case CARD_QUERY:
	case CARD_READ:
		break;
	case CARD_DATA:
		put(&f, 64, 4, 0x02010001);
		put(&f, 68, 1, 15);
		memcpy(f.b + 72, "001010123456789", 15);
		break;
	case SWITCH + 1:
	case END_WAITING + 1:
	case END_ACTIVE + 1:
	case END_ALL + 1:
	case ATH + 1:
		put(&f, 64, 4, ACCOUNT);
		break;
	case USSD:
		memset(f.b + 64, 0xa5, size);
		put(&f, 64, 4, ACCOUNT);
		put(&f, 64 + 0x494, 4, 0x01010102);
		break;
	case USSD + 1:
		put(&f, 64, 4, ACCOUNT);
		put(&f, 68, 4, 1);
		put(&f, 72, 3, 0x010102);
		break;
	case OUTGOING:
		memcpy(f.b + 64, "+15550100", 9);
		put(&f, 64 + 0x80, 4, ACCOUNT);
		put(&f, 64 + 0x84, 4, call);
		break;
	case OFFER:
		put(&f, 64, 4, ACCOUNT);
		put(&f, 68, 1, call);
		memcpy(f.b + 72, "+15550101", 9);
		break;
	case CANCEL:
		put(&f, 64, 4, ACCOUNT);
		put(&f, 68, 4, call);
		put(&f, 72, 4, 13);
		break;
	case HANDOVER_CALLS:
		put(&f, 64 + 0x58, 4, ACCOUNT);
		break;
	case HANDOVER:
		put(&f, 64, 4, ACCOUNT);
		break;
	case SETUP:
	case CHANGE:
		put(&f, p + 0x04, 4, 5);
		put(&f, p + 0x0c, 4, 7);
		put(&f, p + 0x18, 4, 4);
		put(&f, p + 0x1c, 4, 6);
		put(&f, m + 0x1c, 2, 49170);
		put(&f, m + 0x1e, 2, 49171);
		put(&f, m + 0x20, 2, 50011);
		put(&f, m + 0x22, 2, 50010);
		/* 2001:db8::1 here, 2001:db8::2 there */
		for (int i = 0; i < 3; i++) {
			size_t at = m + (i == 0 ? 0 : i == 1 ? 0x24 : 0x34);

			memcpy(f.b + at, "\x20\x01\x0d\xb8", 4);
			f.b[at + 15] = i ? 2 : 1;
		}
		put(&f, m + 0x78, 1, 1);
		put(&f, m + 0x79, 1, 3);
		put(&f, m + 0x90, 1, 17);
		put(&f, m + 0x91, 1, 103);
		put(&f, m + 0x92, 1, 1);
		put(&f, m + 0x93, 1, 1);
		put(&f, m + 0x94, 1, 101);
		put(&f, m + 0x95, 1, 1);
		put(&f, m + 0x9c, 4, 20);
		put(&f, m + 0xa0, 4, 240);
		put(&f, m + 0x1d0, 4, 2);
		put(&f, m + 0x10, 4, 50);
		put(&f, m + 0x14, 4, 625);
		put(&f, m + 0x18, 4, 1875);
		put(&f, m + 0x7c, 4, 5000);
		put(&f, m + 0x80, 4, 40);
		put(&f, m + 0x88, 4, 5);
		memcpy(f.b + m + 0x128, "test", 4);
		put(&f, m + 0x1d4, 3, 103 | 17 << 8 | 1 << 16);
		put(&f, m + 0x1d4 + 0x08, 4, 20);
		put(&f, m + 0x1d4 + 0x0c, 4, 240);
		put(&f, m + 0x230, 3, 101 | 4 << 8 | 1 << 16);
		evs(&f, m + 0x15c, 0);
		evs(&f, m + 0x1d4 + 0x3c, 1);
		put(&f, p + 0x970, 4, 2);
		memcpy(f.b + p + 0x974, "\x20\x01\x0d\xb8", 4);
		f.b[p + 0x974 + 15] = 9;
		memcpy(f.b + p + 0x984, "ims0", 4);
		/* fall through */
	case END:
		put(&f, p, 4, call);
		if (msg == END)
			put(&f, p + 0x18, 4, 4);
		break;
	default:
		put(&f, 64, 4, ACCOUNT);
		put(&f, 68, 4, call);
		break;
	}
	return f;
}

static struct frame in_reply(uint32_t sequence, uint32_t call, uint32_t result, uint32_t code)
{
	struct frame f = frame(IN_REPLY, call);

	put(&f, 72, 1, sequence);
	put(&f, 74, 2, result);
	put(&f, 76, 4, code);
	return f;
}

static struct frame progress(uint32_t call, uint32_t step, uint32_t tone, uint32_t holder)
{
	struct frame f = frame(PROGRESS, call);

	put(&f, 72, 4, tone);
	put(&f, 64 + 0x214, 4, step);
	put(&f, 64 + 0x218, 4, holder);
	put(&f, 64 + 0x21c, 4, 3);
	return f;
}

static struct frame with(uint32_t msg, uint32_t call, size_t at, int size, uint32_t v)
{
	struct frame f = frame(msg, call);

	put(&f, at, size, v);
	return f;
}

/* M: offset in the media parameters; groups: which ones a change names */
static struct frame medium(uint32_t msg, uint32_t call, uint32_t groups, size_t at, int size, uint32_t v)
{
	struct frame f = frame(msg, call);

	put(&f, block(msg) + 0x18, 4, groups);
	put(&f, block(msg) + 0x20 + at, size, v);
	return f;
}

static struct ims_session s;

static enum ims_error decode(const struct frame *f, struct imsc_event *ev)
{
	uint8_t *exact = malloc(f->len ? f->len : 1);	/* so that the sanitizer sees every byte too many */
	enum ims_error e;

	memcpy(exact, f->b, f->len);
	e = imsc_decode(f->to_modem ? IMSC_TO_MODEM : IMSC_FROM_MODEM, exact, f->len, ev);
	free(exact);
	/* as the caller does: the call that has none yet */
	if (!e && ev->type == IMSC_FILTER_START)
		for (int i = IMS_CALLS - 1; i >= 0; i--)
			if (s.calls[i].phase == IMS_CALL && (ev->call == IMSC_NO_CALL || !s.calls[i].filter))
				ev->call = s.calls[i].id;
	return e;
}

static enum ims_error dec(struct frame f)
{
	struct imsc_event ev, none = { 0 };
	enum ims_error e = decode(&f, &ev);

	if (e)
		CHECK(!memcmp(&ev, &none, sizeof(ev)));
	return e;
}

static uint32_t locks(struct frame f)
{
	struct imsc_event ev;

	SAME(decode(&f, &ev), IMS_OK);
	return ev.locked;
}

/* ---- session ---- */

static uint64_t now;
static const struct ims_limits limits = { .versions = 1000, .offer = 500 };	/* only for the test */

static enum ims_error at(uint64_t gen, struct frame f)
{
	struct ims_session before;
	struct imsc_event ev;
	enum ims_error e = decode(&f, &ev), may;
	uint32_t l = ev.locked;

	if (e)
		return e;
	memcpy(&before, &s, sizeof(s));
	may = ims_session_may_send(&s, gen, now, &ev);
	CHECK(!memcmp(&before, &s, sizeof(s)));
	e = ims_session_event(&s, gen, now, &ev);
	if (f.to_modem) {
		if ((ev.type == IMSC_MEDIA_SETUP || ev.type == IMSC_MEDIA_CHANGE) && s.has_profile)
			l = (l & ~IMSC_LOCK_RTCP_INTERVAL) | (ev.media.rtcp_interval == 5000 ? 0 : IMSC_LOCK_RTCP_INTERVAL);
		CHECK(may == (e ? e : l ? IMS_E_LOCKED : IMS_OK));
	} else {
		CHECK(may == IMS_E_DIRECTION);
	}
	return e;
}

static enum ims_error on(struct frame f)
{
	return at(GEN, f);
}

static struct frame refusal(uint32_t id, uint32_t account)
{
	struct frame f = with(OUT_REPLY, id, 76, 1, 1);

	put(&f, 64, 4, account);
	put(&f, 72, 4, 24);
	return f;
}

static struct frame registration(uint32_t account, uint32_t state)
{
	struct frame f = with(REGISTRATION, 0, 64, 1, account);

	put(&f, 65, 1, state);
	if (state) {
		put(&f, 68, 4, state == 2 ? 200 : 0);
		put(&f, 76, 1, 3);
		put(&f, 79, 1, 1);
		put(&f, 80, 4, 1);
	}
	return f;
}

static struct frame refusal_with(uint32_t id, uint32_t account, uint32_t cause)
{
	struct frame f = refusal(id, account);

	put(&f, 72, 4, cause);
	return f;
}

/* the frame for an event the session or the rescue asks for; it has to say exactly that */
static struct frame make(const struct imsc_event *want)
{
	struct frame f = frame(want->type, want->call);
	struct imsc_event ev;

	switch (want->type) {
	case OUT_REPLY:
		f = refusal(want->call, want->account);
		put(&f, 72, 4, want->cause);
		break;
	case HOST:
		put(&f, 64, 4, 0);
		break;
	case CANCEL:
		put(&f, 68, 4, want->sequence);
		put(&f, 72, 4, want->cause);
		break;
	case PROGRESS:
		f = progress(want->call, 133, 0, 0);
		put(&f, 64 + 0x20c, 4, want->cause);
		break;
	case FILTER_STOP:
		put(&f, 68, 4, want->bearer);
		break;
	case REGISTRATION:
		if (want->registration)
			f = registration(ACCOUNT, want->registration);
		break;
	case CARD_DATA:
		if (want->failed) {
			memset(f.b + 64, 0, 264);
			put(&f, 65, 1, want->item);
		}
		break;
	case CONFLICT + 1:
		put(&f, 68, 4, want->call == 255 ? 0 : want->call);
		break;
	case SWITCH + 1:
		put(&f, 72, 4, 1);
		break;
	case USSD + 1:
		put(&f, 72, 2, want->source);
		put(&f, 74, 1, want->toolkit);
		break;
	default:
		break;
	}
	if (want->type != END && want->type != FILTER_STOP && want->type != HOST && want->type != OPEN && want->type != CARD &&
	    want->type != CARD_DATA)
		put(&f, 64, want->type == REGISTRATION ? 1 : 4, want->account);
	put(&f, 8, 4, want->slot);
	SAME(decode(&f, &ev), IMS_OK);
	CHECK(!memcmp(&ev, want, sizeof(ev)));
	/* and the frame that is really sent for it */
	{
		uint8_t sent[IMSC_FRAME_MAX];
		struct imsc_details d = { .subscriber = "001010123456789", .mnc_digits = 2 };

		put(&f, 4, 2, 0);
		if (want->type == HANDOVER_CALLS || want->type == SIP)
			return f;
		CHECK(!imsc_encode(want, &d, sent) && !memcmp(sent, f.b, sizeof(sent)));
	}
	return f;
}

static int owed(void)
{
	struct imsc_event ev;

	return ims_session_due(&s, &ev) ? (int)ev.type : 0;
}

static struct frame due(int type)
{
	struct imsc_event ev;

	CHECK(ims_session_due(&s, &ev) && (int)ev.type == type);
	return make(&ev);
}

static void clean(struct frame f);

/* the start up to IMSC_HOST_STATE 1; returns how many messages */
static int start(void)
{
	int type, n = 0;

	for (; n < 40 && (type = owed()); n++) {
		clean(due(type));
		if (type == OPEN)
			SAME(on(frame(VERSIONS, 0)), IMS_OK);
	}
	return n;
}

static void register_it(void)
{
	SAME(on(frame(PROFILE, 0)), IMS_OK);
	SAME(on(frame(REGISTER, 0)), IMS_OK);
	clean(registration(ACCOUNT, 1));
	clean(due(REGISTRATION));
	CHECK(s.registration == IMS_REGISTERED && !owed());
}

static void begin(void)
{
	memset(&s, 0, sizeof(s));
	now = 1000;
	CHECK(!ims_session_begin(&s, GEN, SLOT, 0, &limits));
	CHECK(start() == 21 && !ims_session_ready(&s));
	clean(frame(HOST, 0));
	CHECK(ims_session_ready(&s) && !s.deadline && !ims_session_note(&s));
	register_it();
}

/* read or written, and if written then without a locked field */
static void clean(struct frame f)
{
	struct imsc_event ev;

	SAME(decode(&f, &ev), IMS_OK);
	if (f.to_modem)
		SAME(ims_session_may_send(&s, GEN, now, &ev), IMS_OK);
	SAME(on(f), IMS_OK);
}

static void set_up(uint32_t call)
{
	clean(frame(FILTER_START, 0));
	clean(frame(SETUP, call));
}

static void outgoing(uint32_t call)
{
	clean(frame(OUTGOING, call));
	CHECK(s.calls[0].id == call || s.calls[1].id == call);
	clean(frame(OUT_REPLY, call));
}

static void incoming(uint32_t sequence, uint32_t call)
{
	clean(frame(OFFER, sequence));
	clean(in_reply(sequence, call, 0, 0));
	CHECK(s.calls[0].phase == IMS_CALL && s.calls[0].id == call);
	clean(frame(RING, call));
}

static void early_media(uint32_t call)
{
	set_up(call);
	SAME(on(frame(RTP_ARRIVED, call)), IMS_OK);
	SAME(on(progress(call, 2, 1, 0)), IMS_OK);
	SAME(on(with(SPEECH, call, 72, 4, 1)), IMS_OK);
	CHECK(s.calls[0].voice_path && s.calls[0].speech && s.calls[0].rtp_arrived);
}

/* sends what is due and nothing else; returns how many */
static int way_out(void)
{
	int type, n = 0;

	while ((type = s.link == IMS_CLOSED ? 0 : owed()) && n < 20) {	/* after a handover all starts again */
		clean(due(type));
		n++;
	}
	CHECK(!type);
	return n;
}

/* the other side ends the call */
static void release(uint32_t call)
{
	clean(with(SPEECH, call, 72, 4, 0));
	clean(frame(FILTER_STOP, 0));
	clean(frame(END, call));
	clean(progress(call, 133, 0, 0));
	CHECK(s.calls[0].phase == IMS_IDLE && !owed());
}

/* ---- decoder ---- */

static void test_frames(void)
{
	for (size_t i = 0; i < TYPES; i++) {
		struct frame f = frame(table[i].msg, 1), g;
		struct imsc_event a, b;

		SAME(decode(&f, &a), IMS_OK);
		CHECK(a.type == table[i].msg && a.slot == SLOT);
		/* the counter is no part of the event */
		put(&f, 4, 2, 901);
		SAME(decode(&f, &b), IMS_OK);
		CHECK(!memcmp(&a, &b, sizeof(a)));

		g = f; g.len = 64 + table[i].size;
		SAME(dec(g), IMS_OK);
		g.len--;
		SAME(dec(g), IMS_E_LENGTH);
		g.len = 64;
		SAME(dec(g), IMS_E_LENGTH);
		g.len = 63;
		SAME(dec(g), IMS_E_LENGTH);
		g.len = 0;
		SAME(dec(g), IMS_E_LENGTH);
		g = f; g.len = 3457;
		SAME(dec(g), IMS_E_LENGTH);
		for (int d = -1; d < 2; d += 2) {
			g = f; put(&g, 16, 4, table[i].size + d);
			SAME(dec(g), IMS_E_LENGTH);
		}
		g = f; put(&g, 16, 4, 0xffffffff);
		SAME(dec(g), IMS_E_LENGTH);
		g = f; put(&g, 20, 4, 1);
		SAME(dec(g), IMS_E_HEADER);
		g = f; put(&g, 8, 4, 2);
		SAME(dec(g), IMS_E_HEADER);
		g = f; put(&g, 8, 4, 0x01000001);
		SAME(dec(g), IMS_E_HEADER);
		g = f; put(&g, 0, 4, table[i].msg | 1u << 24);
		SAME(dec(g), IMS_E_OTHER);
		g = f; g.to_modem ^= 1; put(&g, 6, 1, 2);
		SAME(dec(g), IMS_E_DIRECTION);
		if (f.to_modem) {
			g = f; put(&g, 6, 1, 1);
			SAME(dec(g), IMS_E_HEADER);
		}
		g = f; put(&g, 60, 1, 1);
		CHECK(locks(g) == (a.locked | IMSC_LOCK_HEADER));
	}
	/* neighbours that belong to registration, SMS and supplementary services */
	SAME(dec(frame(0x186a3, 0)), IMS_E_OTHER);
	SAME(dec(frame(0x18714, 0)), IMS_E_OTHER);
	SAME(dec(frame(0x186e3, 0)), IMS_E_OTHER);
	SAME(dec(frame(0x1871d, 0)), IMS_E_OTHER);
	for (int e = 0; e < IMS_ERRORS; e++)
		CHECK(ims_error_name(e) && strcmp(ims_error_name(e), "unknown"));
}

static void test_call_ids(void)
{
	static const uint32_t types[] = { PROGRESS, SIP, SPEECH, OUTGOING, OUT_REPLY, IN_REPLY, RING, DROPPED, ANSWER,
		ANSWER_REPLY, HANGUP, HANGUP_REPLY, SETUP, CHANGE, END, RTP_MISSING, RTP_ARRIVED };
	static const uint32_t bad[] = { 0, 8, 9, 12, 254, 255, 256, 257, 263, 0x10001, 0x80000001, 0xffffffff };

	for (size_t i = 0; i < sizeof(types) / sizeof(types[0]); i++) {
		for (uint32_t id = 1; id < 8; id++) {
			struct frame f = frame(types[i], id);
			struct imsc_event ev;

			SAME(decode(&f, &ev), IMS_OK);
			CHECK(ev.call == id);
		}
		for (size_t j = 0; j < sizeof(bad) / sizeof(bad[0]); j++)
			SAME(dec(frame(types[i], bad[j])), types[i] == ANSWER && bad[j] == 255 ? IMS_OK : IMS_E_CALL_ID);
	}
}

static void test_replies(void)
{
	static const struct { uint32_t code, status; } codes[] = { { 0, 0 }, { 399, 0 }, { 400, 400 }, { 486, 486 },
		{ 642, 642 }, { 643, 0 }, { 1001, 488 }, { 0xffffffff, 0 } };
	struct imsc_event ev;
	struct frame f;

	for (size_t i = 0; i < sizeof(codes) / sizeof(codes[0]); i++) {
		f = in_reply(19, 255, 1, codes[i].code);
		SAME(decode(&f, &ev), IMS_OK);
		CHECK(ev.failed && ev.sip_status == codes[i].status && ev.call == 255 && ev.sequence == 19);
	}
	/* the result has 16 bits */
	SAME(dec(in_reply(19, 1, 256, 0)), IMS_E_VALUE);
	SAME(dec(in_reply(19, 1, 2, 0)), IMS_E_VALUE);
	CHECK(locks(in_reply(19, 1, 0, 0)) == 0);
	CHECK(locks(in_reply(19, 1, 0, 486)) == IMSC_LOCK_RESPONSE);
	SAME(dec(with(OUT_REPLY, 1, 76, 1, 2)), IMS_E_VALUE);
	SAME(dec(with(ANSWER_REPLY, 1, 72, 4, 2)), IMS_E_VALUE);
	SAME(dec(with(HANGUP_REPLY, 1, 72, 4, 256)), IMS_E_VALUE);
	SAME(dec(with(SPEECH, 1, 72, 4, 2)), IMS_E_VALUE);
	SAME(dec(with(HOST, 0, 64, 4, 2)), IMS_E_VALUE);
	SAME(dec(with(CANCEL, 1, 68, 4, 275)), IMS_E_VALUE);
	SAME(dec(with(SIP, 1, 76, 2, 700)), IMS_E_VALUE);
	/* texts without an end */
	f = frame(RING, 1); memset(f.b + 72, 'x', 512);
	SAME(dec(f), IMS_E_VALUE);
	f = frame(OFFER, 1); memset(f.b + 72, 'x', 128);
	SAME(dec(f), IMS_E_VALUE);
	f = frame(PROGRESS, 1); memset(f.b + 76, 'x', 512);
	SAME(dec(f), IMS_E_VALUE);
	/* nothing of numbers, cell and location in the event */
	f = frame(OUTGOING, 1); memset(f.b + 64, 0xa5, 128); memset(f.b + 64 + 0x8c, 0xa5, 116); memset(f.b + 64 + 0x104, 0xa5, 128);
	SAME(decode(&f, &ev), IMS_OK);
	CHECK(!memchr(&ev, 0xa5, sizeof(ev)) && !ev.locked);
}

static void test_progress(void)
{
	static const uint32_t good[] = { 0, 2, 6, 131, 132, 133 };
	static const uint32_t causes[] = { 0, 5, 6, 11, 13, 15, 17, 25 };
	struct imsc_event ev;
	struct frame f;

	for (uint32_t step = 0; step < 300; step++) {
		int ok = 0;

		for (size_t i = 0; i < 6; i++)
			ok |= good[i] == step;
		for (uint32_t holder = 0; holder < 4; holder++)
			SAME(dec(progress(1, step, 0, holder)),
			     ok && holder <= (step == 132 ? 2 : 1) ? IMS_OK : IMS_E_FATAL);
	}
	SAME(dec(progress(1, 0x100 + 2, 0, 0)), IMS_E_FATAL);
	SAME(dec(progress(1, 2, 2, 0)), IMS_E_VALUE);
	/* direction: always 3, alerting also 2 with and 0 without a network tone */
	for (size_t i = 0; i < 6; i++)
		for (uint32_t tone = 0; tone < 2; tone++)
			for (uint32_t dir = 0; dir < 6; dir++) {
				int ok = dir == 3 || (good[i] == 2 && dir == (tone ? 2 : 0));

				f = progress(1, good[i], tone, 0);
				put(&f, 64 + 0x21c, 4, dir);
				SAME(decode(&f, &ev), dir > 3 ? IMS_E_VALUE : IMS_OK);
				if (dir <= 3)
					CHECK(ev.voice == dir && ev.locked == (ok ? 0 : IMSC_LOCK_VOICE_DIR));
			}
	f = progress(1, 133, 1, 0);
	put(&f, 64 + 0x226, 1, 1);
	CHECK(locks(f) == IMSC_LOCK_RTP_WATCH);
	f = progress(1, 133, 1, 0);
	put(&f, 64 + 0x224, 1, 1);
	CHECK(locks(f) == IMSC_LOCK_PROGRESS);
	CHECK(locks(frame(SIP, 1)) == IMSC_LOCK_PROGRESS);

	for (uint32_t c = 0; c < 300; c++) {
		int ok = 0;

		for (size_t i = 0; i < 8; i++)
			ok |= causes[i] == c;
		f = progress(1, 133, 0, 0);
		put(&f, 64 + 0x20c, 4, c);
		SAME(decode(&f, &ev), IMS_OK);
		CHECK(ev.cause == c && ev.locked == (ok ? 0 : IMSC_LOCK_CAUSE));
		CHECK(locks(with(OUT_REPLY, 1, 72, 4, c)) == (ok ? 0 : IMSC_LOCK_CAUSE));
		CHECK(locks(with(ANSWER_REPLY, 1, 76, 4, c)) == (ok ? 0 : IMSC_LOCK_CAUSE));
		CHECK(locks(with(HANGUP_REPLY, 1, 76, 4, c)) == (ok ? 0 : IMSC_LOCK_CAUSE));
		CHECK(locks(with(CANCEL, 1, 72, 4, c)) == (c == 0 || c == 4 || c == 13 ? 0 : IMSC_LOCK_CAUSE));
		CHECK(locks(with(HANGUP, 1, 64 + 0x7c, 4, c)) == (c <= 40 ? 0 : IMSC_LOCK_CAUSE));
		f = progress(1, 133, 0, 0);
		put(&f, 64 + 0x220, 4, c);
		SAME(decode(&f, &ev), c > 127 ? IMS_E_VALUE : IMS_OK);
		CHECK(c > 127 || (ev.q850 == c && !ev.locked));
		SAME(dec(with(OUT_REPLY, 1, 64 + 0xa0, 4, c)), c > 127 ? IMS_E_VALUE : IMS_OK);
	}
}

static void test_filter(void)
{
	static const uint32_t types[] = { FILTER_START, FILTER_STOP };

	for (int t = 0; t < 2; t++) {
		for (uint32_t type = 0; type < 256; type++) {
			if (type > 4)
				SAME(dec(with(types[t], 0, 64, 1, type)), IMS_E_FATAL);
			else
				CHECK(locks(with(types[t], 0, 64, 1, type)) == (type == 2 ? 0 : IMSC_LOCK_FILTER));
		}
		CHECK(locks(with(types[t], 0, 65, 1, 1)) == IMSC_LOCK_FILTER);
		CHECK(locks(with(types[t], 0, 67, 1, 1)) == IMSC_LOCK_FILTER);
		for (uint32_t ebi = 0; ebi < 20; ebi++)
			SAME(dec(with(types[t], 0, 68, 4, ebi)), ebi < 5 || ebi > 15 ? IMS_E_VALUE : IMS_OK);
		SAME(dec(with(types[t], 0, 68, 4, 0x107)), IMS_E_VALUE);
	}
}

static void test_profile(void)
{
	struct frame f = frame(PROFILE, 0);
	struct imsc_event ev;

	SAME(decode(&f, &ev), IMS_OK);
	CHECK(ev.account == ACCOUNT && ev.profile.rtcp_interval == 5000 && ev.profile.dscp == 40 && ev.profile.priority == 5 &&
	      ev.profile.ptime == 20 && ev.profile.max_ptime == 240);
	/* nothing of what is around them */
	CHECK(!memchr(&ev, 0xa5, sizeof(ev)) && !ev.locked);
	SAME(dec(with(PROFILE, 0, 64 + 0x8d8, 4, 160)), IMS_E_VALUE);

	/* without it only the usual numbers, and the interval not at all */
	memset(&s, 0, sizeof(s));
	ims_session_begin(&s, GEN, SLOT, 0, &limits);
	SAME(on(f), IMS_E_NOT_READY);
	start();
	on(frame(HOST, 0));
	outgoing(1);
	clean(frame(FILTER_START, 0));
	f = frame(SETUP, 1);
	decode(&f, &ev);
	CHECK(ev.locked == IMSC_LOCK_RTCP_INTERVAL && ev.media.rtcp_interval == IMSC_ASSUMED_RTCP_INTERVAL);
	SAME(ims_session_may_send(&s, GEN, now, &ev), IMS_E_LOCKED);
	SAME(on(with(PROFILE, 0, 8, 4, 0)), IMS_E_FOREIGN);
	SAME(on(with(PROFILE, 0, 64, 1, 0)), IMS_E_FOREIGN);
	SAME(on(with(PROFILE, 0, 64, 1, EMERGENCY)), IMS_E_EMERGENCY);
	CHECK(!s.has_profile);
	SAME(on(frame(PROFILE, 0)), IMS_OK);
	SAME(ims_session_may_send(&s, GEN, now, &ev), IMS_OK);

	/* with it only what it says */
	for (int i = 0; i < 3; i++) {
		static const uint16_t from[] = { 0x8cc, 0x8d8, 0x8dc }, to[] = { 0x7c, 0x80, 0x88 }, value[] = { 4000, 46, 6 };

		SAME(on(with(PROFILE, 0, 64 + from[i], 4, value[i])), IMS_OK);
		f = frame(SETUP, 1);
		decode(&f, &ev);
		SAME(ims_session_may_send(&s, GEN, now, &ev), IMS_E_LOCKED);
		f = medium(SETUP, 1, 4, to[i], 4, value[i]);
		decode(&f, &ev);
		SAME(ims_session_may_send(&s, GEN, now, &ev), IMS_OK);
	}
}

static void test_media(void)
{
	static const struct { uint32_t at; uint32_t lock; } locked[] = {
		{ 0x44, IMSC_LOCK_VIDEO }, { 0x77, IMSC_LOCK_VIDEO }, { 0x7a, IMSC_LOCK_VIDEO }, { 0x7b, IMSC_LOCK_VIDEO },
		{ 0x80, IMSC_LOCK_QOS }, { 0x84, IMSC_LOCK_VIDEO }, { 0x88, IMSC_LOCK_QOS }, { 0x8c, IMSC_LOCK_VIDEO },
		{ 0x96, IMSC_LOCK_RESERVED }, { 0x9b, IMSC_LOCK_RESERVED }, { 0xb4, IMSC_LOCK_AMR }, { 0xb5, IMSC_LOCK_AMR },
		{ 0xbd, IMSC_LOCK_AMR }, { 0xbe, IMSC_LOCK_RTCP }, { 0xc3, IMSC_LOCK_RTCP }, { 0xc4, IMSC_LOCK_NETWORK },
		{ 0xc7, IMSC_LOCK_NETWORK }, { 0xc8, IMSC_LOCK_RTCP }, { 0x127, IMSC_LOCK_RTCP }, { 0x174, IMSC_LOCK_RTCP },
		{ 0x17f, IMSC_LOCK_RTCP }, { 0x180, IMSC_LOCK_TEXT }, { 0x1bb, IMSC_LOCK_TEXT }, { 0x1bc, IMSC_LOCK_RESERVED },
		{ 0x1c0, IMSC_LOCK_TEXT }, { 0x1cf, IMSC_LOCK_TEXT }, { 0x4b4, IMSC_LOCK_RESERVED }, { 0x94f, IMSC_LOCK_RESERVED },
		/* EVS: switching, header-full, padding, codec mode requests */
		{ 0x15d, IMSC_LOCK_EVS }, { 0x15e, IMSC_LOCK_EVS }, { 0x161, IMSC_LOCK_EVS }, { 0x163, IMSC_LOCK_EVS },
		{ 0x172, IMSC_LOCK_EVS }, { 0x173, IMSC_LOCK_EVS },
		/* first entry of the list: unknown byte, AMR, modes, channel, modes changes, padding, redundancy */
		{ 0x1d7, IMSC_LOCK_CODEC_LIST }, { 0x1db, IMSC_LOCK_CODEC_LIST }, { 0x1e4, IMSC_LOCK_CODEC_LIST },
		{ 0x1ff, IMSC_LOCK_CODEC_LIST }, { 0x200, IMSC_LOCK_CODEC_LIST }, { 0x217, IMSC_LOCK_CODEC_LIST },
		{ 0x224, IMSC_LOCK_CODEC_LIST }, { 0x22a, IMSC_LOCK_CODEC_LIST }, { 0x22c, IMSC_LOCK_CODEC_LIST },
		{ 0x22f, IMSC_LOCK_CODEC_LIST }, { 0x211, IMSC_LOCK_EVS }, { 0x212, IMSC_LOCK_EVS }, { 0x228, IMSC_LOCK_EVS },
		/* second entry, telephone events, and behind the count */
		{ 0x233, IMSC_LOCK_CODEC_LIST }, { 0x26c, IMSC_LOCK_CODEC_LIST }, { 0x28b, IMSC_LOCK_CODEC_LIST },
		{ 0x28c, IMSC_LOCK_CODEC_LIST }, { 0x4b3, IMSC_LOCK_CODEC_LIST },
		/* behind the media parameters */
		{ 0x978, IMSC_LOCK_TEXT }, { 0x97d, IMSC_LOCK_TEXT }, { 0x97e, IMSC_LOCK_BIT_RATES }, { 0x9af, IMSC_LOCK_BIT_RATES },
	};
	static const struct { uint32_t at; int size; uint32_t value; enum ims_error e; } bad[] = {
		{ 0x79, 1, 4, IMS_E_VALUE }, { 0x79, 1, 5, IMS_E_VALUE }, { 0x78, 1, 2, IMS_E_VALUE },
		{ 0x90, 1, 0, IMS_E_FATAL }, { 0x90, 1, 3, IMS_E_FATAL }, { 0x90, 1, 5, IMS_E_FATAL }, { 0x90, 1, 8, IMS_E_FATAL },
		{ 0x90, 1, 18, IMS_E_FATAL }, { 0x91, 1, 128, IMS_E_VALUE }, { 0x92, 1, 3, IMS_E_VALUE }, { 0x93, 1, 2, IMS_E_VALUE },
		{ 0x94, 1, 103, IMS_E_VALUE }, { 0x95, 1, 3, IMS_E_VALUE }, { 0x9c, 4, 30, IMS_E_FATAL }, { 0x9c, 4, 1, IMS_E_FATAL },
		{ 0x9c, 4, 280, IMS_E_FATAL }, { 0x9c, 4, 0x80000000, IMS_E_FATAL }, { 0x9c, 4, 260, IMS_E_VALUE }, { 0x1d0, 4, 9, IMS_E_VALUE }, { 0x1d0, 4, 0x80000000, IMS_E_VALUE },
		{ 0x1d5, 1, 5, IMS_E_FATAL }, { 0x1d6, 1, 3, IMS_E_VALUE }, { 0x1d4, 1, 128, IMS_E_VALUE },
		{ 0x1c, 2, 0, IMS_E_VALUE }, { 0x1e, 2, 0, IMS_E_VALUE }, { 0x22, 2, 0, IMS_E_VALUE },
		{ 0x20, 2, 50010, IMS_E_VALUE }, { 0x20, 2, 50012, IMS_E_VALUE },
		{ 0x80, 4, 64, IMS_E_VALUE }, { 0x80, 4, 160, IMS_E_VALUE }, { 0x1dc, 4, 30, IMS_E_FATAL }, { 0x1dc, 4, 280, IMS_E_FATAL },
		{ 0x238, 4, 280, IMS_E_FATAL },
	};
	static const uint32_t types[] = { SETUP, CHANGE };
	struct imsc_event ev;
	struct frame f;
	size_t p, m;

	for (int t = 0; t < 2; t++) {
		uint32_t msg = types[t];

		p = block(msg);
		m = p + 0x20;
		f = frame(msg, 6);
		SAME(decode(&f, &ev), IMS_OK);
		CHECK(ev.locked == IMSC_LOCK_RTCP_INTERVAL && ev.call == 6 && ev.media.voice_session == 5 && ev.media.voice_bearer == 7 &&
		      ev.media.default_bearer == 6 && ev.media.ipv6 && ev.media.local[0] == 0x20 && ev.media.local[15] == 1 &&
		      ev.media.remote_rtp[15] == 2 && ev.media.remote_rtcp[15] == 2 && ev.media.remote_rtp_port == 49170 &&
		      ev.media.remote_rtcp_port == 49171 && ev.media.local_rtp_port == 50010 && ev.media.local_rtcp_port == 50011 &&
		      ev.media.direction == (IMSC_SEND | IMSC_RECEIVE) && ev.media.send.codec == IMSC_EVS &&
		      ev.media.send.payload == 103 && ev.media.send.clock == 1 && ev.media.send.ptime == 20 && ev.media.send.max_ptime == 240 &&
		      ev.media.dtmf_payload == 101 && ev.media.receive_count == 2 && ev.media.receive[1].payload == 101 &&
		      ev.media.receive[1].codec == IMSC_TELEPHONE_EVENT && ev.media.bandwidth[0] == 50 && ev.media.bandwidth[1] == 625 &&
		      ev.media.bandwidth[2] == 1875 && ev.media.dscp == 40 && ev.media.priority == 5 &&
		      ev.media.send.bit_rate[0][0] == 0 && ev.media.send.bit_rate[0][1] == 6 && ev.media.send.bandwidth[2][1] == 2 &&
		      !memcmp(&ev.media.send, &ev.media.receive[0], sizeof(ev.media.send)));
		for (size_t i = 0; i < sizeof(locked) / sizeof(locked[0]); i++)
			CHECK(locks(medium(msg, 6, 4, locked[i].at, 1, 1)) == (locked[i].lock | IMSC_LOCK_RTCP_INTERVAL));
		for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
			SAME(dec(medium(msg, 6, 4, bad[i].at, bad[i].size, bad[i].value)), bad[i].e);
#define LOCKS(at, size, v)	(locks(medium(msg, 6, 4, at, size, v)) & ~IMSC_LOCK_RTCP_INTERVAL)
		/* packet times: 20..240 */
		CHECK(LOCKS(0x9c, 4, 0) == IMSC_LOCK_PTIME && LOCKS(0xa0, 4, 0) == IMSC_LOCK_PTIME);
		CHECK(LOCKS(0xa0, 4, 260) == IMSC_LOCK_PTIME && !LOCKS(0x9c, 4, 240) && !LOCKS(0xa0, 4, 20));
		CHECK(LOCKS(0x1dc, 4, 0) == IMSC_LOCK_PTIME && !LOCKS(0x1dc, 4, 40));
		f = medium(msg, 6, 4, 0x9c, 4, 260); put(&f, m + 0xa0, 4, 260);
		CHECK(locks(f) & IMSC_LOCK_PTIME);
		/* interval 0 only takes away a limit; RTCP off; CNAME needed */
		CHECK(!locks(medium(msg, 6, 4, 0x7c, 4, 0)));
		CHECK(!LOCKS(0x14, 8, 0) && !LOCKS(0x10, 4, 0));
		CHECK(LOCKS(0x128, 4, 0) == IMSC_LOCK_RTCP);
		f = frame(msg, 6); memset(f.b + m + 0x128, 'x', 52);
		SAME(dec(f), IMS_E_VALUE);
		/* EVS: lowest first, 24.4 kbit/s, super wide band, channel aware mode off or 2 */
		for (size_t at = 0; at < 6; at++) {
			size_t e = 0x164 + 2 * at, l = 0x1d4 + 0x44 + 2 * at;

			CHECK(LOCKS(e, 2, 0x0006) == IMSC_LOCK_EVS && LOCKS(l, 2, 0x0006) == IMSC_LOCK_EVS);
			CHECK(!LOCKS(e, 2, 0x0101) && !LOCKS(l, 2, 0x0101));
			CHECK(LOCKS(e, 2, at < 3 ? 0x0700 : 0x0300) == IMSC_LOCK_EVS);
			CHECK(LOCKS(e, 2, 0x0f0f) == (at % 3 ? IMSC_LOCK_EVS : 0));
			CHECK(LOCKS(e, 2, 0x0f00) == IMSC_LOCK_EVS);
		}
		CHECK(!LOCKS(0x172, 1, 2) && !LOCKS(0x227, 1, 2) && LOCKS(0x227, 1, 1) == IMSC_LOCK_EVS);
		CHECK(LOCKS(0x15c, 1, 0) == IMSC_LOCK_EVS && LOCKS(0x15f, 1, 0) == IMSC_LOCK_EVS);
		CHECK(LOCKS(0x160, 1, 0) == IMSC_LOCK_EVS && LOCKS(0x170, 1, 2) == IMSC_LOCK_EVS);
		/* the list: may be empty, only the codec of the call, events only if there are any */
		f = medium(msg, 6, 4, 0x1d0, 4, 0);
		CHECK(locks(f) & IMSC_LOCK_CODEC_LIST);
		memset(f.b + m + 0x1d4, 0, 184);
		CHECK(locks(f) == IMSC_LOCK_RTCP_INTERVAL);
		CHECK(LOCKS(0x93, 1, 0) == IMSC_LOCK_CODEC_LIST);
		f = medium(msg, 6, 4, 0x231, 1, 2); put(&f, m + 0x238, 4, 20); put(&f, m + 0x23c, 4, 240);
		f.b[m + 0x240] = 0xff; put(&f, m + 0x251, 2, 0x0101);
		CHECK((locks(f) & ~IMSC_LOCK_RTCP_INTERVAL) == IMSC_LOCK_CODEC_LIST);
		/* video, text; handover to another bearer only as a change */
		SAME(dec(medium(msg, 6, 12, 0, 0, 0)), IMS_E_UNSUPPORTED);
		SAME(dec(medium(msg, 6, 132, 0, 0, 0)), IMS_E_UNSUPPORTED);
		SAME(dec(medium(msg, 6, 68, 0, 0, 0)), msg == SETUP ? IMS_E_VALUE : IMS_OK);
		SAME(dec(medium(msg, 6, 255, 0, 0, 0)), IMS_E_UNSUPPORTED);
		SAME(dec(medium(msg, 6, 0x104, 0, 0, 0)), IMS_E_VALUE);
		SAME(dec(medium(msg, 6, 0, 0, 0, 0)), IMS_E_VALUE);
		SAME(dec(medium(msg, 6, 2, 0, 0, 0)), IMS_E_VALUE);
		/* over WLAN a bearer may be missing, but not wrong */
		f = with(msg, 6, p + 0x14, 2, 1);
		SAME(decode(&f, &ev), IMS_OK);
		CHECK(ev.media.wlan == 1);
		put(&f, p + 0x0c, 4, 0); put(&f, p + 0x1c, 4, 0);
		SAME(decode(&f, &ev), IMS_OK);
		CHECK(ev.media.wlan == 1 && !ev.media.voice_bearer && !ev.media.default_bearer);
		put(&f, p + 0x0c, 4, 16);
		SAME(dec(f), IMS_E_VALUE);
		SAME(dec(with(msg, 6, p + 0x14, 2, 2)), IMS_E_VALUE);
		SAME(dec(with(msg, 6, p + 0x08, 4, 5)), IMS_E_UNSUPPORTED);
		SAME(dec(with(msg, 6, p + 0x994, 4, 5)), IMS_E_UNSUPPORTED);
		SAME(dec(with(msg, 6, p + 0x994, 4, 0xffffffff)), IMS_OK);
		/* these count in every change, so they have to be right in every change */
		SAME(dec(with(msg, 6, p + 0x04, 4, 0)), IMS_E_VALUE);
		SAME(dec(with(msg, 6, p + 0x04, 4, 0xffffffff)), IMS_E_VALUE);
		SAME(dec(with(msg, 6, p + 0x0c, 4, 4)), IMS_E_VALUE);
		SAME(dec(with(msg, 6, p + 0x0c, 4, 16)), IMS_E_VALUE);
		SAME(dec(with(msg, 6, p + 0x1c, 4, 0)), IMS_E_VALUE);
		/* RTP and RTCP on one port */
		f = medium(msg, 6, 4, 0x1e, 2, 49170);
		SAME(dec(f), IMS_E_VALUE);
		put(&f, m + 0x20, 2, 50010);
		SAME(dec(f), IMS_OK);
		/* IPv4: four bytes, the rest 0, and the other number for the family in a setup */
		f = medium(msg, 6, 4, 0x78, 1, 0);
		SAME(dec(f), IMS_E_VALUE);
		for (int i = 0; i < 3; i++) {
			size_t a = m + (i == 0 ? 0 : i == 1 ? 0x24 : 0x34);

			memset(f.b + a, 0, 16);
			memcpy(f.b + a, "\xc0\x00\x02\x07", 4);
		}
		SAME(dec(f), msg == SETUP ? IMS_E_VALUE : IMS_OK);
		put(&f, p + 0x970, 4, 1);
		memset(f.b + p + 0x978, 0, 12);
		SAME(decode(&f, &ev), IMS_OK);
		CHECK(!ev.media.ipv6 && ev.media.remote_rtp[0] == 192 && ev.media.remote_rtp[3] == 7);
		f = frame(msg, 6); memset(f.b + m + 0x24, 0, 16);
		SAME(dec(f), IMS_E_VALUE);
		/* AMR-WB in the call and in the list */
		f = medium(msg, 6, 4, 0x90, 1, 2);
		SAME(dec(f), IMS_E_VALUE);	/* no end of the modes */
		memset(f.b + m + 0x15c, 0, 0x18);
		memset(f.b + m + 0x1d4 + 0x3c, 0, 0x20);
		put(&f, m + 0x1d5, 1, 2);
		for (int i = 0; i < 2; i++) {
			size_t a = m + (i ? 0x1e4 : 0xa4);

			put(&f, a, 4, 0xff080200);
			put(&f, a + 0x10, 3, 0x010101);
		}
		SAME(decode(&f, &ev), IMS_OK);
		CHECK(ev.locked == IMSC_LOCK_RTCP_INTERVAL && ev.media.send.modes == 0x105 && ev.media.send.octet_aligned &&
		      ev.media.send.change_period == 1 && !memcmp(&ev.media.send, &ev.media.receive[0], sizeof(ev.media.send)));
		for (int i = 0; i < 2; i++) {
			size_t a = m + (i ? 0x1e4 : 0xa4);
			static const struct { uint8_t at, value, ok; } par[] = { { 0x11, 0, 0 }, { 0x11, 2, 0 }, { 0x12, 0, 0 },
				{ 0x12, 2, 1 }, { 0x12, 3, 0 }, { 0x13, 1, 0 }, { 0x14, 1, 0 }, { 0x15, 1, 0 }, { 0x16, 1, 0 },
				{ 0x17, 1, 1 }, { 0x17, 2, 0 }, { 0x18, 1, 0 }, { 0x19, 1, 0 } };

			for (size_t j = 0; j < sizeof(par) / sizeof(par[0]); j++) {
				struct frame g = f;

				put(&g, a + par[j].at, 1, par[j].value);
				CHECK((locks(g) & ~IMSC_LOCK_RTCP_INTERVAL) == (par[j].ok ? 0 : IMSC_LOCK_AMR));
			}
		}
		put(&f, m + 0x15c, 1, 1);
		CHECK(locks(f) & IMSC_LOCK_EVS);
		put(&f, m + 0x15c, 1, 0);
		put(&f, m + 0x90, 1, 1);
		SAME(dec(f), IMS_E_VALUE);	/* mode 8 only with wide band */
	}
	/* a setup always reads all, so it names nothing but the medium */
	SAME(dec(medium(SETUP, 6, 6, 0, 0, 0)), IMS_E_VALUE);
	SAME(dec(medium(CHANGE, 6, 0x37, 0, 0, 0)), IMS_OK);
	SAME(dec(with(SETUP, 6, 68 + 0x984, 1, 0)), IMS_E_VALUE);
	f = frame(SETUP, 6); memset(f.b + 68 + 0x974, 0, 16);
	SAME(dec(f), IMS_E_VALUE);
	/* without the four bytes in front everything would be wrong */
	f = frame(SETUP, 6); memmove(f.b + 64, f.b + 68, 2512);
	CHECK(dec(f) != IMS_OK);
	/* the end needs the call id and nothing else */
	f = frame(END, 6); memset(f.b + 68, 0xff, 2508);
	CHECK(!locks(f));
}

/* ---- course of events ---- */

static void test_versions(void)
{
	struct imsc_event ev;

	for (int i = 0; i < 2; i++) {
		memset(&s, 0, sizeof(s));
		ims_session_begin(&s, GEN, SLOT, 0, &limits);
		SAME(on(with(HOST, 0, 64, 4, 0)), IMS_OK);
		SAME(on(frame(OPEN, 0)), IMS_OK);
		SAME(on(frame(HOST, 0)), IMS_E_NOT_READY);
		SAME(on(with(VERSIONS, 0, 64 + 4 * i, 4, 122)), IMS_E_VERSION);
		CHECK(s.link == IMS_FAILED && !ims_session_ready(&s));
		SAME(on(frame(VERSIONS, 0)), IMS_E_NOT_READY);
		SAME(on(frame(OUTGOING, 1)), IMS_E_NOT_READY);
		SAME(on(frame(OPEN, 0)), IMS_E_ORDER);
		SAME(on(frame(HOST, 0)), IMS_E_NOT_READY);
		/* the call goes another way, nobody is registered, and that is all */
		clean(refusal(1, ACCOUNT));
		CHECK(way_out() == 2 && s.link == IMS_FAILED);
		SAME(on(with(HOST, 0, 64, 4, 0)), IMS_OK);
	}
	memset(&s, 0, sizeof(s));
	SAME(on(frame(OPEN, 0)), IMS_E_GENERATION);
	ims_session_begin(&s, GEN, SLOT, 0, &limits);
	SAME(on(with(OPEN, 0, 64, 4, 120)), IMS_E_VERSION);
	SAME(on(frame(OPEN, 0)), IMS_E_ORDER);			/* call control off first */
	SAME(on(frame(HOST, 0)), IMS_E_NOT_READY);
	SAME(on(frame(OFFER, 1)), IMS_E_NOT_READY);
	/* an answer nobody asked for */
	SAME(on(frame(VERSIONS, 0)), IMS_E_ORDER);
	CHECK(s.link == IMS_FAILED);

	/* the start in this order and no other */
	memset(&s, 0, sizeof(s));
	ims_session_begin(&s, GEN, SLOT, 0, &limits);
	clean(due(REGISTRATION));
	clean(due(HOST));
	clean(due(REGISTRATION));
	clean(due(OPEN));
	CHECK(!owed());
	SAME(on(frame(0x186c3, 0)), IMS_E_OTHER);
	SAME(on(with(VERSIONS, 0, 8, 4, 0)), IMS_E_FOREIGN);
	SAME(on(frame(END, 1)), IMS_E_NOT_READY);
	SAME(on(progress(1, 133, 0, 0)), IMS_E_NOT_READY);
	SAME(on(with(VERSIONS, 0, 72, 4, 7)), IMS_OK);	/* locked option word, reported only */
	SAME(on(frame(HOST, 0)), IMS_E_NOT_READY);
	SAME(on(progress(1, 133, 0, 0)), IMS_E_ORDER);
	for (int id = 1; id < 8; id++) {
		CHECK(ims_session_due(&s, &ev) && ev.call == id);
		SAME(on(frame(OPEN, 0)), IMS_E_ORDER);
		clean(due(END));
	}
	for (int id = 1; id < 8; id++) {
		CHECK(ims_session_due(&s, &ev) && ev.call == id && ev.cause == 6);
		SAME(on(frame(OPEN, 0)), IMS_E_ORDER);
		SAME(on(frame(HOST, 0)), IMS_E_NOT_READY);
		clean(due(PROGRESS));
	}
	clean(due(OPEN));
	SAME(on(frame(HOST, 0)), IMS_E_NOT_READY);
	SAME(on(frame(VERSIONS, 0)), IMS_OK);
	SAME(on(frame(HOST, 0)), IMS_E_ORDER);
	CHECK(ims_session_due(&s, &ev) && ev.account == EMERGENCY);
	clean(due(REGISTRATION));
	CHECK(ims_session_due(&s, &ev) && ev.account == ACCOUNT);
	SAME(on(frame(HOST, 0)), IMS_E_ORDER);
	clean(due(REGISTRATION));
	CHECK(!owed() && !ims_session_ready(&s));
	SAME(on(frame(OFFER, 1)), IMS_E_NOT_READY);
	SAME(on(progress(1, 133, 0, 0)), IMS_E_NO_CALL);
	SAME(on(frame(HOST, 0)), IMS_OK);
	SAME(on(frame(HOST, 0)), IMS_E_DUPLICATE);
	CHECK(ims_session_ready(&s));
	register_it();

	/* a second answer in a call: the modem started afresh */
	outgoing(1);
	early_media(1);
	SAME(on(frame(OPEN, 0)), IMS_E_ORDER);
	SAME(on(frame(VERSIONS, 0)), IMS_E_ORDER);
	CHECK(s.link == IMS_FAILED && s.calls[0].phase == IMS_IDLE && !s.calls[0].speech);
	SAME(on(with(SPEECH, 1, 72, 4, 0)), IMS_E_NOT_READY);
	CHECK(ims_session_note(&s) == IMS_NOTE_CLOSED && way_out() == 4 && s.host == IMS_HOST_OFF);
	/* those that waited are gone with the old modem, an answer would stop the new one */
	begin();
	SAME(on(with(OUTGOING, 1, 64 + 0x80, 4, EMERGENCY)), IMS_E_EMERGENCY);
	SAME(on(frame(VERSIONS, 0)), IMS_E_ORDER);
	SAME(on(refusal(1, EMERGENCY)), IMS_E_EMERGENCY);
	CHECK(!s.refusals_due);
}

static void test_outgoing(void)
{
	begin();
	SAME(on(frame(OUT_REPLY, 1)), IMS_E_NO_CALL);
	SAME(on(frame(SETUP, 1)), IMS_E_NO_CALL);
	SAME(on(frame(FILTER_START, 0)), IMS_E_NO_CALL);
	outgoing(1);
	SAME(on(frame(OUT_REPLY, 1)), IMS_E_ORDER);
	SAME(on(frame(OUTGOING, 1)), IMS_E_DUPLICATE);
	SAME(on(frame(RING, 1)), IMS_E_ORDER);
	SAME(on(frame(ANSWER_REPLY, 1)), IMS_E_ORDER);
	SAME(on(frame(SIP, 1)), IMS_OK);
	SAME(on(frame(CHANGE, 1)), IMS_E_NO_MEDIA);
	SAME(on(progress(1, 2, 1, 0)), IMS_E_NO_MEDIA);
	SAME(on(progress(1, 132, 0, 0)), IMS_E_NO_MEDIA);
	SAME(on(frame(SETUP, 1)), IMS_E_ORDER);			/* the filter comes first */
	SAME(on(frame(FILTER_STOP, 0)), IMS_E_NO_MEDIA);
	SAME(on(with(FILTER_START, 0, 68, 4, 8)), IMS_OK);
	SAME(on(frame(SETUP, 1)), IMS_E_ORDER);			/* for another bearer */
	SAME(on(frame(FILTER_START, 0)), IMS_E_DUPLICATE);
	SAME(on(frame(FILTER_STOP, 0)), IMS_E_NO_MEDIA);
	SAME(on(progress(1, 133, 0, 0)), IMS_E_ORDER);
	SAME(on(with(FILTER_STOP, 0, 68, 4, 8)), IMS_OK);
	SAME(on(frame(SETUP, 2)), IMS_E_NO_CALL);
	early_media(1);
	SAME(on(frame(SETUP, 1)), IMS_E_DUPLICATE);
	SAME(on(with(SPEECH, 1, 72, 4, 1)), IMS_E_DUPLICATE);
	SAME(on(medium(CHANGE, 1, 4, 0, 0, 0)), IMS_OK);
	SAME(on(progress(1, 132, 0, 0)), IMS_OK);
	SAME(on(progress(1, 6, 0, 0)), IMS_OK);
	CHECK(s.calls[0].voice_path && s.calls[0].speech && !owed());
	/* in this order and no other */
	SAME(on(frame(HANGUP, 1)), IMS_OK);
	SAME(on(frame(HANGUP, 1)), IMS_E_DUPLICATE);
	SAME(on(progress(1, 132, 0, 0)), IMS_E_ORDER);
	SAME(on(frame(CHANGE, 1)), IMS_E_ORDER);
	SAME(on(frame(HANGUP_REPLY, 1)), IMS_E_ORDER);
	SAME(on(progress(1, 133, 0, 0)), IMS_E_ORDER);
	SAME(on(frame(END, 1)), IMS_E_ORDER);
	SAME(on(frame(FILTER_STOP, 0)), IMS_E_ORDER);
	CHECK(owed() == IMSC_SPEECH);
	clean(due(SPEECH));
	CHECK(owed() == IMSC_FILTER_STOP);
	SAME(on(progress(1, 133, 0, 0)), IMS_E_ORDER);
	SAME(on(frame(END, 1)), IMS_E_ORDER);
	clean(due(FILTER_STOP));
	CHECK(owed() == IMSC_MEDIA_END);
	SAME(on(progress(1, 133, 0, 0)), IMS_E_ORDER);
	clean(due(END));
	CHECK(owed() == IMSC_PROGRESS);
	clean(due(PROGRESS));
	CHECK(owed() == IMSC_HANGUP_REPLY && s.calls[0].phase == IMS_IDLE);
	SAME(on(with(SPEECH, 1, 72, 4, 0)), IMS_E_NO_CALL);
	SAME(on(frame(END, 1)), IMS_E_NO_CALL);
	SAME(on(progress(1, 133, 0, 0)), IMS_E_NO_CALL);
	clean(due(HANGUP_REPLY));
	CHECK(!owed());
	SAME(on(frame(HANGUP_REPLY, 1)), IMS_E_NO_CALL);
	SAME(on(frame(HANGUP, 1)), IMS_E_NO_CALL);
	SAME(on(frame(RTP_ARRIVED, 1)), IMS_E_NO_CALL);

	/* refused by us with early media: all of it ends first, as the id is free at once */
	SAME(on(frame(OUTGOING, 1)), IMS_OK);
	early_media(1);
	SAME(on(refusal(1, ACCOUNT)), IMS_E_ORDER);
	SAME(on(with(SPEECH, 1, 72, 4, 0)), IMS_OK);
	SAME(on(refusal(1, ACCOUNT)), IMS_E_ORDER);
	SAME(on(frame(FILTER_STOP, 0)), IMS_OK);
	SAME(on(refusal(1, ACCOUNT)), IMS_E_ORDER);
	SAME(on(frame(END, 1)), IMS_OK);
	SAME(on(frame(END, 1)), IMS_E_NO_MEDIA);
	clean(refusal(1, ACCOUNT));
	CHECK(s.calls[0].phase == IMS_IDLE);
	SAME(on(progress(1, 133, 0, 0)), IMS_E_NO_CALL);	/* could already hit the next call */
	outgoing(1);
}

/* everything in a call that is held against the simulated modem below as well */
static void talk(uint32_t id, int is_incoming, uint32_t sequence);

static void test_reuse(void)
{
	begin();
	/* the modem gives out 1 again and again, more often than there are sequence numbers */
	for (uint32_t i = 0; i < 600; i++)
		talk(1, i & 1, i / 2 & 255);
	/* the reply to the hangup crosses the next call: it would be taken for that one */
	outgoing(1);
	SAME(on(frame(HANGUP, 1)), IMS_OK);
	SAME(on(progress(1, 133, 0, 0)), IMS_OK);
	CHECK(owed() == IMSC_HANGUP_REPLY);
	SAME(on(frame(OUTGOING, 1)), IMS_OK);
	CHECK(!owed() && !s.calls[0].ending && s.calls[0].reply_due);
	SAME(on(frame(HANGUP_REPLY, 1)), IMS_E_NO_CALL);
	SAME(on(frame(HANGUP, 1)), IMS_OK);
	CHECK(way_out() == 2);
	/* the same with an incoming one */
	outgoing(1);
	SAME(on(frame(HANGUP, 1)), IMS_OK);
	SAME(on(progress(1, 133, 0, 0)), IMS_OK);
	incoming(7, 1);
	CHECK(!owed() && !s.calls[0].ending);
	/* not freed yet: no new call */
	SAME(on(frame(OUTGOING, 1)), IMS_E_DUPLICATE);
	SAME(on(frame(OFFER, 8)), IMS_E_BUSY);
}

static void test_not_taken(void)
{
	struct frame f;

	begin();
	/* emergency, video and a third call: refused, the others go on */
	outgoing(1);
	outgoing(7);
	SAME(on(with(OUTGOING, 2, 64 + 0x89, 1, 81)), IMS_E_EMERGENCY);
	SAME(on(with(OUTGOING, 3, 64 + 0x80, 4, EMERGENCY)), IMS_E_EMERGENCY);
	SAME(on(with(OUTGOING, 4, 64 + 0x89, 1, 1)), IMS_E_UNSUPPORTED);
	SAME(on(frame(OUTGOING, 5)), IMS_E_BUSY);
	SAME(on(frame(OUTGOING, 5)), IMS_E_DUPLICATE);
	CHECK(s.refusals_due == 0x3c && s.refusals_odd == 8 && s.refusals_emergency == 12 && s.calls[0].id == 1);
	CHECK(owed() == IMSC_OUTGOING_REPLY);
	SAME(on(frame(OUT_REPLY, 2)), IMS_E_EMERGENCY);
	SAME(on(frame(OUT_REPLY, 4)), IMS_E_ORDER);
	SAME(on(refusal(2, EMERGENCY)), IMS_E_FOREIGN);
	SAME(on(refusal(3, ACCOUNT)), IMS_E_FOREIGN);
	SAME(on(frame(SETUP, 2)), IMS_E_NO_CALL);
	SAME(on(refusal_with(5, ACCOUNT, 25)), IMS_E_ORDER);	/* it might be an emergency number */
	CHECK(way_out() == 4 && !s.refusals_due && s.calls[0].phase == IMS_CALL);
	SAME(on(refusal(2, ACCOUNT)), IMS_E_NO_CALL);
	/* over before the refusal: the modem still holds the id, and only the refusal frees it */
	SAME(on(frame(OUTGOING, 6)), IMS_E_BUSY);
	SAME(on(frame(HANGUP, 6)), IMS_OK);
	SAME(on(frame(DROPPED, 6)), IMS_OK);
	SAME(on(frame(RTP_ARRIVED, 6)), IMS_E_NO_CALL);
	CHECK(way_out() == 2 && s.calls[0].phase == IMS_CALL && s.calls[0].id == 1);
	/* the emergency mark does not stay with the id */
	SAME(on(frame(OUTGOING, 3)), IMS_E_BUSY);
	clean(due(OUT_REPLY));
	/* another slot is not ours to refuse */
	SAME(on(with(OUTGOING, 5, 8, 4, 0)), IMS_E_FOREIGN);
	SAME(on(with(OUTGOING, 5, 64 + 0x80, 4, 0)), IMS_E_FOREIGN);
	SAME(on(with(OUTGOING, 5, 64 + 0x80, 4, 4)), IMS_E_FOREIGN);
	SAME(on(refusal(5, ACCOUNT)), IMS_E_NO_CALL);
	SAME(on(with(HANGUP, 1, 64, 4, 0)), IMS_E_FOREIGN);
	SAME(on(with(HANGUP, 1, 64, 4, EMERGENCY)), IMS_E_EMERGENCY);
	SAME(on(with(SETUP, 1, 8, 4, 0)), IMS_E_FOREIGN);
	/* no such modes towards the modem either */
	f = progress(1, 6, 0, 0);
	put(&f, 64 + 0x210, 4, 81);
	SAME(on(f), IMS_E_EMERGENCY);
	SAME(on(with(OFFER, 1, 70, 1, 1)), IMS_E_UNSUPPORTED);
	SAME(on(frame(OFFER, 1)), IMS_E_BUSY);
	/* the other slot has account 0 */
	memset(&s, 0, sizeof(s));
	ims_session_begin(&s, GEN, 0, 0, &limits);
	for (int type, n = 0; (type = owed()) && n++ < 40;) {
		SAME(on(due(type)), IMS_OK);
		if (type == OPEN)
			SAME(on(with(VERSIONS, 0, 8, 4, 0)), IMS_OK);
	}
	SAME(on(with(HOST, 0, 8, 4, 0)), IMS_OK);
	f = with(OUTGOING, 1, 8, 4, 0);
	SAME(on(f), IMS_E_FOREIGN);
	put(&f, 64 + 0x80, 4, 1);
	SAME(on(f), IMS_E_EMERGENCY);
	put(&f, 64 + 0x80, 4, 0);
	put(&f, 64 + 0x84, 4, 2);
	SAME(on(f), IMS_OK);
}

static void test_incoming(void)
{
	struct ims_session before;

	begin();
	SAME(on(in_reply(19, 1, 0, 0)), IMS_E_ORDER);
	SAME(on(frame(OFFER, 19)), IMS_OK);
	SAME(on(frame(OFFER, 20)), IMS_E_BUSY);
	SAME(on(frame(SETUP, 2)), IMS_E_NO_CALL);
	SAME(on(frame(RING, 2)), IMS_E_NO_CALL);
	SAME(on(frame(OUTGOING, 7)), IMS_E_BUSY);
	clean(due(OUT_REPLY));
	before = s;
	SAME(on(in_reply(20, 3, 0, 0)), IMS_E_STALE);
	SAME(on(with(IN_REPLY, 2, 8, 4, 0)), IMS_E_FOREIGN);
	SAME(on(with(IN_REPLY, 2, 64, 4, 5)), IMS_E_FOREIGN);
	SAME(on(in_reply(19, 0, 0, 0)), IMS_E_CALL_ID);
	SAME(on(in_reply(19, 2, 256, 0)), IMS_E_VALUE);
	SAME(on(in_reply(19, 8, 0, 0)), IMS_E_CALL_ID);
	SAME(on(in_reply(19, 255, 0, 0)), IMS_E_CALL_ID);
	CHECK(s.calls[0].phase == IMS_OFFERED && s.calls[0].id == 255 && s.deadline == before.deadline);
	SAME(on(in_reply(19, 2, 0, 0)), IMS_OK);
	CHECK(s.calls[0].phase == IMS_CALL && s.calls[0].id == 2 && !s.deadline);
	SAME(on(in_reply(19, 2, 0, 0)), IMS_E_STALE);
	SAME(on(frame(CANCEL, 19)), IMS_E_ORDER);
	SAME(on(frame(ANSWER, 2)), IMS_E_ORDER);
	SAME(on(frame(OUT_REPLY, 2)), IMS_E_ORDER);
	SAME(on(frame(RING, 2)), IMS_OK);
	SAME(on(frame(RING, 2)), IMS_E_ORDER);
	set_up(2);
	SAME(on(frame(ANSWER_REPLY, 2)), IMS_E_ORDER);
	SAME(on(frame(ANSWER, 2)), IMS_OK);
	SAME(on(frame(ANSWER, 2)), IMS_E_DUPLICATE);
	SAME(on(frame(ANSWER_REPLY, 2)), IMS_OK);
	SAME(on(frame(ANSWER_REPLY, 2)), IMS_E_ORDER);
	SAME(on(progress(2, 132, 0, 0)), IMS_OK);
	SAME(on(with(SPEECH, 2, 72, 4, 1)), IMS_OK);
	CHECK(s.calls[0].answered && s.calls[0].voice_path);
	/* the other side hangs up: no message from the modem for that */
	release(2);
	SAME(on(frame(OFFER, 19)), IMS_E_REUSED);
	incoming(21, 5);
	/* the user declines, no media yet */
	SAME(on(frame(HANGUP, 5)), IMS_OK);
	SAME(on(frame(ANSWER, 5)), IMS_E_ORDER);
	SAME(on(progress(5, 133, 0, 0)), IMS_OK);
	SAME(on(frame(HANGUP_REPLY, 5)), IMS_OK);

	/* refused by the modem: whatever id it names is not a call */
	SAME(on(frame(OFFER, 22)), IMS_OK);
	SAME(on(in_reply(22, 4, 1, 486)), IMS_OK);
	CHECK(s.calls[0].phase == IMS_IDLE && !s.deadline);
	SAME(on(frame(SETUP, 4)), IMS_E_NO_CALL);
	SAME(on(in_reply(22, 4, 0, 0)), IMS_E_STALE);

	/* our answer fails: the modem keeps the id, unlike after a refusal */
	incoming(23, 1);
	early_media(1);
	SAME(on(frame(ANSWER, 1)), IMS_OK);
	SAME(on(with(ANSWER_REPLY, 1, 72, 4, 1)), IMS_OK);
	CHECK(!s.calls[0].answered && way_out() == 4 && s.calls[0].phase == IMS_IDLE);

	/* accepted with an id we still have to refuse: no message would reach the right call */
	SAME(on(frame(OFFER, 1)), IMS_OK);
	SAME(on(frame(OUTGOING, 1)), IMS_E_BUSY);
	SAME(on(in_reply(1, 1, 0, 0)), IMS_E_REUSED);
	CHECK(s.link == IMS_FAILED);
	SAME(on(frame(OFFER, 2)), IMS_E_NOT_READY);
}

static void test_cancel(void)
{
	begin();
	SAME(on(frame(OFFER, 19)), IMS_OK);
	SAME(on(frame(CANCEL, 20)), IMS_E_ORDER);
	clean(frame(CANCEL, 19));
	SAME(on(frame(CANCEL, 19)), IMS_E_ORDER);
	/* the reply was on its way: the cancel frees its id */
	SAME(on(in_reply(19, 1, 0, 0)), IMS_E_STALE);
	CHECK(s.calls[0].phase == IMS_IDLE && !owed());
	SAME(on(frame(OFFER, 19)), IMS_E_REUSED);	/* the late reply would pass for the new one */
	SAME(on(frame(OFFER, 20)), IMS_OK);
	SAME(on(in_reply(19, 2, 0, 0)), IMS_E_STALE);
	CHECK(s.calls[0].phase == IMS_OFFERED);
	SAME(on(in_reply(20, 1, 0, 0)), IMS_OK);

	/* the caller gives up during early media, before an answer */
	begin();
	incoming(1, 1);
	early_media(1);
	release(1);
	SAME(on(frame(ANSWER, 1)), IMS_E_NO_CALL);
	SAME(on(frame(ANSWER_REPLY, 1)), IMS_E_NO_CALL);
	incoming(2, 1);

	/* the modem drops the call but keeps the id: all of the way out, at once, without the network */
	early_media(1);
	SAME(on(frame(ANSWER, 1)), IMS_OK);
	SAME(on(frame(DROPPED, 1)), IMS_OK);
	SAME(on(frame(DROPPED, 1)), IMS_E_DUPLICATE);
	SAME(on(frame(ANSWER_REPLY, 1)), IMS_E_ORDER);
	SAME(on(frame(CHANGE, 1)), IMS_E_ORDER);
	SAME(on(progress(1, 132, 0, 0)), IMS_E_ORDER);
	CHECK(way_out() == 4 && s.calls[0].phase == IMS_IDLE);
	/* before the reply: 133 or the refusal, both free the id */
	SAME(on(frame(OUTGOING, 1)), IMS_OK);
	SAME(on(frame(DROPPED, 1)), IMS_OK);
	clean(refusal(1, ACCOUNT));
	SAME(on(frame(OUTGOING, 1)), IMS_OK);
	SAME(on(frame(DROPPED, 1)), IMS_OK);
	CHECK(way_out() == 1);
	SAME(on(refusal(1, ACCOUNT)), IMS_E_NO_CALL);
	/* hung up and dropped */
	outgoing(1);
	SAME(on(frame(HANGUP, 1)), IMS_OK);
	SAME(on(frame(DROPPED, 1)), IMS_OK);
	CHECK(way_out() == 2);
	outgoing(1);
	SAME(on(frame(DROPPED, 1)), IMS_OK);
	SAME(on(frame(HANGUP, 1)), IMS_OK);
	CHECK(way_out() == 2);
}

static void test_time(void)
{
	memset(&s, 0, sizeof(s));
	now = 5000;
	CHECK(ims_session_begin(&s, GEN, SLOT, 0, &(struct ims_limits){ .versions = 1000 }) == -1);
	CHECK(ims_session_begin(&s, GEN, SLOT, 0, &(struct ims_limits){ .offer = 500 }) == -1);
	CHECK(!ims_session_begin(&s, GEN, SLOT, 0, &limits));
	SAME(on(with(HOST, 0, 64, 4, 0)), IMS_OK);
	SAME(on(frame(OPEN, 0)), IMS_OK);
	CHECK(s.deadline == 6000 && !ims_session_expire(&s, 5999) && s.link == IMS_OPENING);
	CHECK(ims_session_expire(&s, 6000) && s.link == IMS_FAILED && !s.deadline && !ims_session_expire(&s, 9000));
	SAME(on(frame(VERSIONS, 0)), IMS_E_NOT_READY);

	begin();
	SAME(on(frame(OFFER, 19)), IMS_OK);
	CHECK(s.deadline == now + 500);
	now += 499;
	CHECK(!ims_session_expire(&s, now));
	now++;
	CHECK(ims_session_expire(&s, now) && s.calls[0].phase == IMS_CANCEL_DUE && !ims_session_expire(&s, now));
	SAME(on(frame(OFFER, 20)), IMS_E_BUSY);
	SAME(on(in_reply(19, 1, 0, 0)), IMS_E_STALE);
	CHECK(s.calls[0].phase == IMS_CANCEL_DUE);
	SAME(on(frame(CANCEL, 19)), IMS_OK);
	/* a reply after the deadline is late even if nobody looked at the clock before */
	SAME(on(frame(OFFER, 20)), IMS_OK);
	now += 500;
	SAME(on(in_reply(20, 2, 0, 0)), IMS_E_STALE);
	CHECK(s.calls[0].phase == IMS_CANCEL_DUE);
	SAME(on(frame(CANCEL, 20)), IMS_OK);
	/* in time */
	SAME(on(frame(OFFER, 21)), IMS_OK);
	now += 499;
	SAME(on(in_reply(21, 3, 0, 0)), IMS_OK);
	now += 1000000;
	CHECK(!ims_session_expire(&s, now) && s.calls[0].phase == IMS_CALL);
}

static void start_of(uint64_t gen)
{
	for (int type, n = 0; (type = owed()) && n++ < 40;) {
		SAME(at(gen, due(type)), IMS_OK);
		if (type == OPEN)
			SAME(at(gen, frame(VERSIONS, 0)), IMS_OK);
	}
	SAME(at(gen, frame(HOST, 0)), IMS_OK);
	SAME(at(gen, frame(PROFILE, 0)), IMS_OK);
	SAME(at(gen, frame(REGISTER, 0)), IMS_OK);
	SAME(at(gen, registration(ACCOUNT, 1)), IMS_OK);
	SAME(at(gen, registration(ACCOUNT, 2)), IMS_OK);
}

static void test_reset(void)
{
	struct ims_session fresh = { 0 };
	struct frame old = frame(HANGUP, 1);

	begin();
	outgoing(1);
	early_media(1);
	CHECK(ims_session_begin(&s, GEN, SLOT, 0, &limits) == -1);
	CHECK(ims_session_begin(&s, GEN - 1, SLOT, 0, &limits) == -1);
	CHECK(s.calls[0].speech && s.link == IMS_CONFIRMED);
	CHECK(!ims_session_begin(&s, GEN + 1, SLOT, 0, &limits));
	ims_session_begin(&fresh, GEN + 1, SLOT, 0, &limits);
	CHECK(!memcmp(&s, &fresh, sizeof(s)));
	/* frames read before, and clean-up for the lost call, which would stop the new modem */
	SAME(at(GEN, old), IMS_E_GENERATION);
	SAME(at(GEN, frame(VERSIONS, 0)), IMS_E_GENERATION);
	SAME(at(GEN, with(SPEECH, 1, 72, 4, 0)), IMS_E_GENERATION);
	SAME(at(GEN + 1, with(SPEECH, 1, 72, 4, 0)), IMS_E_NOT_READY);
	SAME(at(GEN + 1, old), IMS_E_NOT_READY);
	start_of(GEN + 1);
	SAME(at(GEN + 1, with(SPEECH, 1, 72, 4, 0)), IMS_E_NO_CALL);
	SAME(at(GEN + 1, frame(END, 1)), IMS_E_NO_CALL);
	/* ids start again */
	SAME(at(GEN + 1, frame(OUTGOING, 1)), IMS_OK);

	/* reset while an offer is open: the same number again, the old reply not */
	begin();
	SAME(on(frame(OFFER, 19)), IMS_OK);
	CHECK(!ims_session_begin(&s, GEN + 1, SLOT, 0, &limits));
	start_of(GEN + 1);
	SAME(at(GEN + 1, frame(OFFER, 19)), IMS_OK);
	SAME(at(GEN, in_reply(19, 1, 0, 0)), IMS_E_GENERATION);
	CHECK(s.calls[0].phase == IMS_OFFERED);

	/* the host closes call control: nothing new, but the calls still end properly */
	begin();
	outgoing(1);
	early_media(1);
	outgoing(7);
	SAME(on(frame(OUTGOING, 2)), IMS_E_BUSY);
	clean(with(HOST, 0, 64, 4, 0));
	SAME(on(frame(HOST, 0)), IMS_E_ORDER);
	SAME(on(frame(OUTGOING, 3)), IMS_E_NOT_READY);
	SAME(on(progress(1, 132, 0, 0)), IMS_E_ORDER);
	CHECK(way_out() == 9 && s.link == IMS_CONFIRMED && s.calls[0].phase == IMS_IDLE && !ims_session_note(&s));
	SAME(on(frame(OFFER, 40)), IMS_E_NOT_READY);
	SAME(on(frame(HOST, 0)), IMS_E_ORDER);
	/* an offer is taken back, a call that has no answer yet goes another way */
	begin();
	SAME(on(frame(OFFER, 19)), IMS_OK);
	clean(with(HOST, 0, 64, 4, 0));
	CHECK(way_out() == 3 && s.calls[0].phase == IMS_IDLE);
	begin();
	SAME(on(frame(OUTGOING, 1)), IMS_OK);
	early_media(1);
	clean(with(HOST, 0, 64, 4, 0));
	CHECK(way_out() == 6 && s.calls[0].phase == IMS_IDLE);
}

static void test_changes(void)
{
	static const struct { uint32_t at; int size; uint32_t value, group; } diff[] = {
		{ 0x24 + 15, 1, 3, 1 }, { 0x34 + 15, 1, 3, 1 }, { 15, 1, 7, 1 }, { 0x1c, 2, 49180, 1 }, { 0x79, 1, 1, 2 }, { 0x79, 1, 0, 2 },
		{ 0x10, 4, 49, 1 }, { 0x14, 4, 0, 1 }, { 0x18, 4, 0, 1 }, { 0x7c, 4, 0, 1 }, { 0x80, 4, 46, 1 },
		{ 0x91, 1, 104, 32 }, { 0x92, 1, 0, 32 }, { 0x9c, 4, 40, 32 }, { 0xa0, 4, 40, 32 }, { 0x1d0, 4, 1, 32 }, { 0x1d4, 1, 105, 32 },
		{ 0x165, 1, 4, 32 }, { 0x16b, 1, 1, 32 }, { 0x172, 1, 2, 32 }, { 0x219, 1, 4, 32 },
		{ 0x93, 1, 0, 16 }, { 0x94, 1, 102, 16 }, { 0x95, 1, 0, 16 },
	};
	struct imsc_media old;
	struct frame f;

	begin();
	outgoing(1);
	set_up(1);
	old = s.calls[0].media;
	for (size_t i = 0; i < sizeof(diff) / sizeof(diff[0]); i++) {
		/* not named, or another group named: refused, nothing taken over */
		SAME(on(medium(CHANGE, 1, 4, diff[i].at, diff[i].size, diff[i].value)), IMS_E_UNMASKED);
		SAME(on(medium(CHANGE, 1, 0x37 & ~diff[i].group, diff[i].at, diff[i].size, diff[i].value)), IMS_E_UNMASKED);
		CHECK(!memcmp(&old, &s.calls[0].media, sizeof(old)));
		SAME(on(medium(CHANGE, 1, 4 | diff[i].group, diff[i].at, diff[i].size, diff[i].value)), IMS_OK);
		CHECK(memcmp(&old, &s.calls[0].media, sizeof(old)));
		SAME(on(medium(CHANGE, 1, 4 | diff[i].group, 0, 0, 0)), IMS_OK);
	}
	/* a block with only the changed group filled in is not a change but a mistake */
	f = medium(CHANGE, 1, 6, 0x79, 1, 1);
	memset(f.b + 64 + 0x20 + 0x90, 0, 0x340);
	CHECK(dec(f) != IMS_OK);
	/* the session counts without a group */
	f = frame(CHANGE, 1);
	put(&f, 64 + 0x04, 4, 6);
	SAME(on(f), IMS_OK);
	CHECK(s.calls[0].media.voice_session == 6);
	/* another bearer than that of the filter; another priority, which no group takes over */
	put(&f, 64 + 0x0c, 4, 8);
	SAME(on(f), IMS_E_ORDER);
	SAME(on(medium(CHANGE, 1, 0x37, 0x88, 4, 6)), IMS_E_UNMASKED);
	CHECK(s.calls[0].media.voice_bearer == 7 && s.calls[0].media.priority == 5);
	SAME(on(frame(CHANGE, 2)), IMS_E_NO_CALL);
	SAME(on(frame(FILTER_STOP, 0)), IMS_OK);
	SAME(on(frame(CHANGE, 1)), IMS_E_ORDER);
	SAME(on(frame(END, 1)), IMS_OK);
	SAME(on(frame(CHANGE, 1)), IMS_E_NO_MEDIA);
}

static struct frame moved(uint32_t status)
{
	return with(HANDOVER, 0, 68, 4, status);
}

static void in_call(void)
{
	begin();
	outgoing(1);
	early_media(1);
	SAME(on(progress(1, 132, 0, 0)), IMS_OK);
}

static void test_handover(void)
{
	static const uint32_t unknown[] = { 5, 6, 256, 0xffffffff };
	struct ims_call before;

	begin();
	for (uint32_t st = 0; st < 5; st++)
		SAME(on(moved(st)), IMS_E_NO_CALL);
	for (int i = 0; i < 4; i++)
		SAME(on(moved(unknown[i])), IMS_E_VALUE);

	/* started: the call stays as it is, nothing new, but it can end */
	in_call();
	before = s.calls[0];
	SAME(on(moved(0)), IMS_OK);
	SAME(on(moved(0)), IMS_E_DUPLICATE);
	SAME(on(moved(9)), IMS_E_VALUE);
	CHECK(s.calls[0].moving == IMS_MOVING);
	before.moving = IMS_MOVING;
	CHECK(!memcmp(&before, &s.calls[0], sizeof(before)));
	SAME(on(frame(CHANGE, 1)), IMS_E_HANDOVER);
	SAME(on(progress(1, 132, 0, 0)), IMS_E_HANDOVER);
	SAME(on(frame(OUTGOING, 2)), IMS_E_BUSY);
	clean(due(OUT_REPLY));
	SAME(on(frame(OFFER, 2)), IMS_E_BUSY);
	SAME(on(frame(FILTER_START, 0)), IMS_E_HANDOVER);
	release(1);

	/* success: the same call, no media control, no second call, only the media end */
	in_call();
	SAME(on(moved(0)), IMS_OK);
	SAME(on(moved(1)), IMS_OK);
	SAME(on(moved(1)), IMS_E_DUPLICATE);
	SAME(on(moved(0)), IMS_E_ORDER);
	SAME(on(moved(2)), IMS_E_ORDER);
	SAME(on(moved(4)), IMS_E_ORDER);
	CHECK(s.calls[0].moving == IMS_MOVED && s.calls[0].id == 1 && !s.calls[0].voice_path);
	SAME(on(with(SPEECH, 1, 72, 4, 0)), IMS_E_HANDOVER);
	SAME(on(frame(CHANGE, 1)), IMS_E_HANDOVER);
	SAME(on(progress(1, 133, 0, 0)), IMS_E_HANDOVER);
	SAME(on(frame(END, 1)), IMS_E_ORDER);
	SAME(on(frame(FILTER_STOP, 0)), IMS_OK);
	SAME(on(frame(END, 1)), IMS_OK);
	SAME(on(frame(END, 1)), IMS_E_NO_MEDIA);
	SAME(on(frame(FILTER_START, 0)), IMS_E_HANDOVER);
	SAME(on(frame(SETUP, 1)), IMS_E_HANDOVER);
	SAME(on(progress(1, 133, 0, 0)), IMS_E_HANDOVER);
	SAME(on(frame(OUTGOING, 2)), IMS_E_BUSY);
	clean(due(OUT_REPLY));
	CHECK(s.calls[0].phase == IMS_CALL && !owed());
	SAME(on(frame(HANGUP, 1)), IMS_OK);
	CHECK(way_out() == 2);
	/* the modem has forgotten the call and gives its id to another one: that one is refused, then the old one ends */
	in_call();
	SAME(on(moved(0)), IMS_OK);
	SAME(on(moved(1)), IMS_OK);
	SAME(on(frame(OUTGOING, 1)), IMS_E_BUSY);
	SAME(on(frame(OUTGOING, 1)), IMS_E_DUPLICATE);
	SAME(on(frame(HANGUP, 1)), IMS_OK);
	SAME(on(progress(1, 133, 0, 0)), IMS_E_ORDER);
	CHECK(way_out() == 3 && s.calls[0].phase == IMS_CALL && !s.calls[0].ending);	/* and the media of the old one */
	SAME(on(frame(HANGUP, 1)), IMS_E_DUPLICATE);
	SAME(on(frame(DROPPED, 1)), IMS_OK);
	CHECK(way_out() == 2);
	/* also proof if the result was not known, whatever comes later */
	in_call();
	SAME(on(moved(4)), IMS_OK);
	SAME(on(frame(OUTGOING, 1)), IMS_E_BUSY);
	CHECK(s.calls[0].moving == IMS_MOVED && !s.calls[0].speech && way_out() == 3);
	SAME(on(moved(2)), IMS_E_ORDER);
	SAME(on(with(SPEECH, 1, 72, 4, 0)), IMS_E_HANDOVER);
	/* hung up right after it */
	in_call();
	SAME(on(moved(0)), IMS_OK);
	SAME(on(moved(1)), IMS_OK);
	SAME(on(frame(HANGUP, 1)), IMS_OK);
	CHECK(way_out() == 4 && s.link == IMS_CLOSED && ims_session_note(&s) == 1ull << 25);
	/* a call read now may have been hit by the end of the old one: not taken, not answered, ended with the next start */
	SAME(on(frame(OUTGOING, 1)), IMS_E_NOT_READY);
	SAME(on(refusal(1, ACCOUNT)), IMS_E_NOT_READY);
	CHECK(start() == 21);
	clean(frame(HOST, 0));
	outgoing(1);
	/* ended before we read of the handover: the same */
	in_call();
	release(1);
	SAME(on(moved(1)), IMS_E_NO_CALL);
	CHECK(s.link == IMS_CLOSED && s.doubtful == 2);
	/* the answer to an offer as well */
	begin();
	outgoing(1);
	SAME(on(frame(HANGUP, 1)), IMS_OK);
	clean(due(PROGRESS));
	SAME(on(frame(OFFER, 9)), IMS_OK);
	SAME(on(moved(1)), IMS_E_NO_CALL);
	SAME(on(in_reply(9, 1, 0, 0)), IMS_E_NOT_READY);
	CHECK(s.link == IMS_CONFIRMED && s.calls[0].phase == IMS_IDLE && way_out() == 2 && s.link == IMS_CLOSED);

	/* failed and cancelled: goes on, and may start again */
	for (uint32_t st = 2; st < 4; st++) {
		in_call();
		before = s.calls[0];
		SAME(on(moved(0)), IMS_OK);
		SAME(on(moved(st)), IMS_OK);
		SAME(on(moved(5 - st)), IMS_E_DUPLICATE);
		before.moving = IMS_MOVE_FAILED;
		CHECK(!memcmp(&before, &s.calls[0], sizeof(before)));
		SAME(on(medium(CHANGE, 1, 6, 0x79, 1, 1)), IMS_OK);
		SAME(on(moved(0)), IMS_OK);
		SAME(on(moved(st)), IMS_OK);
		release(1);
	}

	/* unknown: nothing that needs the call id until there is a result */
	in_call();
	SAME(on(moved(0)), IMS_OK);
	SAME(on(moved(4)), IMS_OK);
	SAME(on(moved(4)), IMS_E_DUPLICATE);
	SAME(on(moved(0)), IMS_E_ORDER);
	CHECK(s.calls[0].moving == IMS_MOVE_UNCLEAR && s.calls[0].speech);
	SAME(on(with(SPEECH, 1, 72, 4, 0)), IMS_E_HANDOVER);
	SAME(on(progress(1, 6, 0, 0)), IMS_E_HANDOVER);
	SAME(on(frame(SIP, 1)), IMS_E_HANDOVER);
	SAME(on(frame(FILTER_STOP, 0)), IMS_OK);
	SAME(on(frame(END, 1)), IMS_OK);
	SAME(on(progress(1, 133, 0, 0)), IMS_E_HANDOVER);
	SAME(on(moved(2)), IMS_OK);
	SAME(on(progress(1, 133, 0, 0)), IMS_E_ORDER);	/* speech would stay on for ever */
	SAME(on(with(SPEECH, 1, 72, 4, 0)), IMS_OK);
	SAME(on(progress(1, 133, 0, 0)), IMS_OK);

	/* over while unknown: the id has to be freed even if speech can not be switched off safely */
	in_call();
	SAME(on(moved(4)), IMS_OK);
	SAME(on(frame(HANGUP, 1)), IMS_OK);
	SAME(on(with(SPEECH, 1, 72, 4, 0)), IMS_E_HANDOVER);
	CHECK(way_out() == 4);
	/* a result without a start is no result */
	for (uint32_t st = 1; st < 4; st++) {
		in_call();
		SAME(on(moved(st)), IMS_E_ORDER);
		CHECK(s.calls[0].moving == IMS_MOVE_UNCLEAR);
		SAME(on(moved(1)), IMS_OK);
		CHECK(s.calls[0].moving == IMS_MOVED);
		SAME(on(frame(DROPPED, 1)), IMS_OK);
		CHECK(way_out() == 3);
	}
	/* foreign ones do nothing */
	in_call();
	SAME(on(with(HANDOVER, 0, 8, 4, 0)), IMS_E_FOREIGN);
	SAME(on(with(HANDOVER, 0, 64, 4, 9)), IMS_E_FOREIGN);
	CHECK(s.calls[0].moving == IMS_NOT_MOVED);
	CHECK(locks(frame(HANDOVER_CALLS, 0)) == IMSC_LOCK_HANDOVER);
}

static void test_rtp(void)
{
	in_call();
	SAME(on(frame(RTP_MISSING, 1)), IMS_OK);
	CHECK(s.calls[0].phase == IMS_CALL && s.calls[0].voice_path && !s.calls[0].rtp_arrived);
	SAME(on(frame(RTP_ARRIVED, 1)), IMS_OK);
	CHECK(s.calls[0].rtp_arrived);
	/* the network tone ends without an answer */
	SAME(on(progress(1, 2, 0, 0)), IMS_OK);
	CHECK(!s.calls[0].voice_path && s.calls[0].has_media);
	/* without media there is nothing to count */
	begin();
	outgoing(1);
	SAME(on(frame(RTP_ARRIVED, 1)), IMS_OK);
	CHECK(!s.calls[0].rtp_arrived);
}

/*
 * The sound service of the phone switches speech on by itself, before the call is set up or only some hundred ms after
 * the voice path is connected. Both are normal: the session gives the same answers and does not wait.
 */
static void test_sound(void)
{
	struct ims_session end[4];
	int speech_on;

	for (int when = 0; when < 4; when++) {
		speech_on = when == 0;
		begin();
		incoming(1, 1);
		set_up(1);
		speech_on |= when == 1;
		SAME(on(frame(ANSWER, 1)), IMS_OK);
		SAME(on(frame(ANSWER_REPLY, 1)), IMS_OK);
		SAME(on(progress(1, 132, 0, 0)), IMS_OK);
		SAME(on(with(SPEECH, 1, 72, 4, 1)), IMS_OK);
		CHECK(s.calls[0].voice_path && speech_on == (when < 2));
		CHECK(!s.deadline);	/* 2: comes later, 3: never comes */
		if (when == 2) {
			now += 460;
			speech_on = 1;
		}
		CHECK(!ims_session_expire(&s, now + 3600000));
		SAME(on(frame(RTP_ARRIVED, 1)), IMS_OK);
		SAME(on(medium(CHANGE, 1, 4, 0, 0, 0)), IMS_OK);
		end[when] = s;
		CHECK(!memcmp(&end[0], &end[when], sizeof(s)));
		release(1);
	}
}

/* ---- simulated modem ----
 * Shares nothing with the session: it hands out the lowest free id, forgets it when told, and stops when it is asked about
 * one it does not know or would have to give out one it still holds. */

static struct modem {
	uint8_t known[8], media[8], filter[16];		/* media: the bearer */
	int offer, sequence, offer_id, answer;
	int espeech;					/* the call that has the sound */
	int stopped, activated, ignored;
} md;

static uint32_t number(const struct frame *f, size_t at)
{
	return f->b[at] | f->b[at + 1] << 8 | f->b[at + 2] << 16 | (uint32_t)f->b[at + 3] << 24;
}

/* 0 none free: a call was not ended properly */
static uint32_t new_id(void)
{
	uint32_t id = 1;

	while (id < 8 && md.known[id])
		id++;
	if (id == 8)
		return 0;
	md.known[id] = 1;
	return id;
}

static void modem_reads(const struct frame *f)
{
	uint32_t msg = number(f, 0), id = number(f, msg == CHANGE || msg == END ? 64 : 68) & 255;
	uint32_t step = number(f, 64 + 0x214), holder = number(f, 64 + 0x218), result = f->b[msg == OUT_REPLY ? 76 : 72];
	uint32_t ptime = number(f, (msg == SETUP ? 100 : 96) + 0x9c);
	int start = s.link == IMS_SWEEPING || !s.host;		/* now it may be about ids without a call */

	switch (msg) {
	case OPEN:
		md.answer = 1;
		break;
	case SPEECH:
		if (!md.known[id])
			md.stopped = msg;
		md.ignored += f->b[72] ? !!md.espeech : md.espeech && md.espeech != (int)id;
		md.espeech = f->b[72] ? id : 0;
		break;
	case RING:
	case OUT_REPLY:
		if (!md.known[id])
			md.stopped = msg;
		if (msg == OUT_REPLY && result)
			md.known[id] = 0;
		break;
	case ANSWER_REPLY:
		if (!md.known[id] && result != 1)
			md.stopped = msg;
		break;
	case OFFER:
		md.offer = 1;
		md.sequence = f->b[68];
		md.offer_id = 0;
		break;
	case CANCEL:
		md.offer = 0;
		md.known[md.offer_id] = 0;
		md.offer_id = 0;
		break;
	case PROGRESS:
		if (step == 133) {
			md.ignored += md.media[id];
			md.known[id] = 0;
			md.espeech = md.espeech == (int)id ? 0 : md.espeech;	/* only after a handover, else it was told before */
		} else if (step == 2 || (step == 132 && !holder)) {
			md.ignored += md.espeech && md.espeech != (int)id;	/* takes the voice path from that one */
			if (step == 2 && !f->b[72])
				break;
			if (md.media[id] && f->b[64 + 0x21c] == 3)
				md.activated++;
			else
				md.ignored++;
		}
		break;
	case FILTER_START:
	case FILTER_STOP:
		if (f->b[64] > 4)
			md.stopped = msg;
		md.ignored += md.filter[id] == (msg == FILTER_START);
		if (msg == FILTER_STOP)
			for (int i = 1, n = 0; i < 8; i++)
				md.ignored += md.media[i] == id && n++;
		md.filter[id] = msg == FILTER_START;
		break;
	case SETUP:
		if (ptime % 20 || ptime >= 280)
			md.stopped = msg;
		md.ignored += md.media[id] || !md.filter[f->b[68 + 0x0c]];
		md.media[id] = f->b[68 + 0x0c];
		break;
	case CHANGE:
		if (ptime % 20 || ptime >= 280)
			md.stopped = msg;
		md.ignored += !md.media[id];
		break;
	case END:
		md.ignored += !md.media[id] && !start;
		md.media[id] = 0;
		break;
	}
}

/* nothing may be left when no call is there */
static int modem_free(void)
{
	static const uint8_t none[16];

	return !memchr(md.known, 1, 8) && !memcmp(md.media, none, 8) && !memchr(md.filter, 1, 16);
}

static void host_sends(struct frame f)
{
	clean(f);
	modem_reads(&f);
	CHECK(!md.stopped && !md.ignored);
}

/* a whole call: nothing locked, nothing ignored; every second time the other side ends it */
static void talk(uint32_t id, int is_incoming, uint32_t sequence)
{
	if (is_incoming) {
		host_sends(frame(OFFER, sequence));
		CHECK(new_id() == id);
		clean(in_reply(sequence, id, 0, 0));
		host_sends(frame(RING, id));
		host_sends(frame(FILTER_START, 0));
		host_sends(frame(SETUP, id));
		clean(frame(ANSWER, id));
		host_sends(frame(ANSWER_REPLY, id));
	} else {
		CHECK(new_id() == id);
		clean(frame(OUTGOING, id));
		host_sends(frame(OUT_REPLY, id));
		host_sends(frame(FILTER_START, 0));
		host_sends(frame(SETUP, id));
		clean(frame(RTP_ARRIVED, id));
		host_sends(progress(id, 2, 1, 0));		/* network tone before the answer */
		host_sends(with(SPEECH, id, 72, 4, 1));
		CHECK(md.activated && s.calls[0].voice_path);
		host_sends(medium(CHANGE, id, 6, 0x79, 1, 3));
	}
	md.activated = 0;
	host_sends(progress(id, 132, 0, 0));
	if (is_incoming)
		host_sends(with(SPEECH, id, 72, 4, 1));
	host_sends(progress(id, 6, 0, 0));
	clean(frame(RTP_ARRIVED, id));
	CHECK(md.activated == 1 && md.espeech && s.calls[0].rtp_arrived && !owed());
	if (sequence & 1) {
		host_sends(with(SPEECH, id, 72, 4, 0));
		host_sends(frame(FILTER_STOP, 0));
		host_sends(frame(END, id));
		host_sends(progress(id, 133, 0, 0));
	} else {
		int type;

		clean(frame(HANGUP, id));
		while ((type = owed()))
			host_sends(due(type));
	}
	CHECK(modem_free() && !md.espeech && s.calls[0].phase == IMS_IDLE && ims_session_ready(&s));
}

/* an outgoing and an incoming call, and the next one with the same id */
static void test_calls(void)
{
	begin();
	memset(&md, 0, sizeof(md));
	talk(1, 0, 0);
	talk(1, 1, 1);
	talk(1, 0, 1);
	talk(1, 1, 2);
}

/* the first one has media and sound, the second one waits */
static void both(int hold)
{
	begin();
	memset(&md, 0, sizeof(md));
	outgoing(1);
	early_media(1);
	clean(progress(1, 132, 0, 0));
	clean(frame(OFFER, 9));
	clean(in_reply(9, 2, 0, 0));
	clean(frame(RING, 2));
	if (hold) {
		clean(progress(1, 131, 0, 0));
		clean(with(SPEECH, 1, 72, 4, 0));
		CHECK(s.calls[0].held && !s.calls[1].held);
	}
}

static void test_two(void)
{
	struct imsc_event ev;

	/* only one rings, and the answer without an id is for that one */
	both(0);
	SAME(on(frame(OFFER, 10)), IMS_E_BUSY);
	clean(frame(ANSWER, 255));
	CHECK(s.calls[1].answer_due && !s.calls[0].answer_due);
	/* its sound only when the other one is held: the media need no second filter */
	SAME(on(frame(FILTER_START, 0)), IMS_E_DUPLICATE);
	clean(frame(SETUP, 2));
	SAME(on(progress(2, 132, 0, 0)), IMS_E_ORDER);
	SAME(on(with(SPEECH, 2, 72, 4, 1)), IMS_E_ORDER);
	clean(progress(1, 131, 0, 0));
	clean(with(SPEECH, 1, 72, 4, 0));
	clean(progress(2, 132, 0, 0));
	clean(with(SPEECH, 2, 72, 4, 1));
	clean(progress(2, 6, 0, 0));
	clean(frame(ANSWER_REPLY, 2));
	CHECK(!s.calls[0].voice_path && s.calls[1].voice_path && s.calls[1].answered);
	SAME(on(frame(OFFER, 11)), IMS_E_BUSY);
	/* and back */
	SAME(on(progress(1, 132, 0, 0)), IMS_E_ORDER);
	clean(progress(2, 131, 0, 0));
	clean(with(SPEECH, 2, 72, 4, 0));
	clean(progress(1, 132, 0, 0));
	clean(with(SPEECH, 1, 72, 4, 1));
	CHECK(s.calls[1].held && s.calls[0].voice_path);
	/* the first one ends, the bearer of the other one stays */
	SAME(on(frame(FILTER_STOP, 0)), IMS_E_ORDER);
	clean(frame(HANGUP, 1));
	CHECK(way_out() == 4 && s.calls[0].phase == IMS_IDLE && s.calls[1].filter == 7 && s.calls[1].has_media);
	/* its id comes again at once */
	clean(frame(OFFER, 12));
	clean(in_reply(12, 1, 0, 0));
	clean(frame(RING, 1));
	clean(frame(HANGUP, 2));
	CHECK(way_out() == 4 && s.calls[1].phase == IMS_IDLE && s.calls[0].ringing);	/* filter, media, end, reply */
	clean(frame(DROPPED, 1));
	CHECK(way_out() == 1 && !ims_session_note(&s));

	/* which one the commands without an id mean */
	for (int hold = 0; hold < 2; hold++)
		for (int type = END_WAITING; type <= END_WAITING + 4; type += 2) {
			both(hold);
			SAME(on(frame(type, 0)), IMS_OK);
			clean(due(type + 1));
			if (type == END_WAITING)
				CHECK(s.calls[0].ending == hold && s.calls[1].ending);
			else if (type == END_WAITING + 2)
				CHECK(s.calls[0].ending == !hold && !s.calls[1].ending);
			else
				CHECK(s.calls[0].ending && s.calls[1].ending);
		}
	/* a conflict with an emergency call: both */
	both(1);
	SAME(on(frame(CONFLICT, 1)), IMS_OK);
	clean(due(CONFLICT + 1));
	CHECK(way_out() == 4 && s.calls[0].phase == IMS_IDLE && s.calls[1].phase == IMS_IDLE);
	/* so does a handover */
	both(0);
	SAME(on(moved(0)), IMS_OK);
	CHECK(s.calls[0].moving == IMS_MOVING && s.calls[1].moving == IMS_MOVING);
	SAME(on(moved(1)), IMS_OK);
	CHECK(s.calls[0].moving == IMS_MOVED && s.calls[1].moving == IMS_MOVED && way_out() == 2);
	/* the end of the host's part of one of them leaves the other one alone */
	both(1);
	ims_session_end(&s, 1, IMSC_CAUSE_NORMAL);
	CHECK(ims_session_due(&s, &ev) && ev.type == IMSC_PROGRESS && ev.call == 2 && way_out() == 1 && !s.calls[0].ending);
	/* an offer beside a call can be taken back */
	clean(frame(OFFER, 13));
	clean(frame(CANCEL, 13));
	CHECK(s.calls[0].phase == IMS_CALL && s.calls[0].id == 1 && !owed());
}

/* ---- random course ----
 * The host sends anything the session lets through, and now and then what is due. The modem must never stop and never ignore
 * anything, every id it holds must be one the session knows about, and when all is sent that is due nothing may be left. */

static uint32_t seed;

static uint32_t rnd(uint32_t n)
{
	seed ^= seed << 13;
	seed ^= seed >> 17;
	seed ^= seed << 5;
	return seed % n;
}

static struct frame random_to_modem(void)
{
	static const uint32_t steps[] = { 0, 2, 2, 6, 131, 132, 132, 133, 133 };
	const struct ims_call *c = &s.calls[rnd(IMS_CALLS)];
	uint32_t id = rnd(3) && c->id < 8 ? c->id : rnd(8), msg;
	int i;

	/* now and then the next step of a call, chance alone seldom gets there */
	if (c->phase == IMS_CALL && !c->ending && !rnd(3))
		return !c->filter && !s.calls[c == s.calls].filter ? frame(FILTER_START, 0) : !c->has_media ? frame(SETUP, id) :
		       rnd(2) ? progress(id, 132, 0, 0) : with(SPEECH, id, 72, 4, 1);
	do
		i = rnd(TYPES);
	while (!table[i].to_modem || table[i].msg == OPEN || table[i].msg == HOST ||
	       (table[i].msg == OUT_REPLY && c->reply_due && rnd(8)));
	msg = table[i].msg;
	switch (msg) {
	case PROGRESS:
		return progress(id, steps[rnd(9)], rnd(2), rnd(2));
	case SPEECH:
		return with(msg, id, 72, 4, rnd(2));
	case OUT_REPLY:
		return with(msg, id, 76, 1, !rnd(3));
	case ANSWER_REPLY:
		return with(msg, id, 72, 4, !rnd(3));
	case FILTER_START:
	case FILTER_STOP:
		return with(msg, 0, 68, 4, rnd(8) ? 7 : 8);
	case OFFER:
	case CANCEL:
		return frame(msg, rnd(3) ? c->sequence : rnd(256));
	default:
		return frame(msg, id);
	}
}

/* only what a modem in this state can say, except for some that concern no call */
static struct frame random_from_modem(void)
{
	static const uint32_t about[] = { HANGUP, HANGUP, ANSWER, ANSWER, RTP_MISSING, RTP_ARRIVED, DROPPED };
	const struct ims_call *c = &s.calls[rnd(IMS_CALLS)];
	uint32_t id = c->id < 8 ? c->id : 1 + rnd(7), what = rnd(16), st;
	struct frame f;

	if (md.offer && rnd(2)) {
		uint32_t failed = !rnd(4);

		md.offer = 0;
		md.offer_id = failed ? 0 : new_id();
		return in_reply(md.sequence, failed ? 255 : md.offer_id, failed, 0);
	}
	if (what < 5) {
		id = new_id();
		if (!id)		/* with so much due it dials no more */
			return frame(RTP_ARRIVED, 1);
		f = frame(OUTGOING, id);
		if (!rnd(6))
			put(&f, 64 + 0x80, 4, EMERGENCY);
		return f;
	}
	if (what == 5) {
		st = rnd(5);
		if (st == 1)
			md.espeech = 0;
		if ((st == 1 || st == 4) && !s.refusals_due) {
			for (int i = 0; i < IMS_CALLS; i++)	/* the worst it may do, but not to a new call with an old id */
				if (s.calls[i].id < 8)
					md.known[s.calls[i].id] = 0;
			md.espeech = 0;
		} else if (st > 1) {
			for (int i = 0; i < IMS_CALLS; i++)
				if (s.calls[i].id < 8 && !md.known[s.calls[i].id])
					st = 1;		/* a failure means that it still knows the calls */
		}
		return moved(st);
	}
	return frame(about[rnd(7)], id);
}

static void random_event(uint64_t gen, struct frame f)
{
	struct imsc_event ev;
	enum ims_error e;
	uint8_t swept = s.sweep;

	if (decode(&f, &ev))
		return;
	if (f.to_modem && ims_session_may_send(&s, gen, now, &ev))
		return;
	e = ims_session_event(&s, gen, now, &ev);
	if (f.to_modem) {
		CHECK(!e);
		if (ev.type == IMSC_OUTGOING_REPLY || ev.type == IMSC_PROGRESS)
			md.offer_id = md.offer_id == ev.call ? 0 : md.offer_id;
		modem_reads(&f);
		if (ev.type == IMSC_PROGRESS && swept >> ev.call & 1)
			md.ignored = 0;		/* the media are those of an older call with this id */
	}
	if (md.stopped || md.ignored) {
		printf("message %x %s\n", ev.type, md.stopped ? "stops the modem" : "is ignored");
		CHECK(0);
		md.stopped = md.ignored = 0;
	}
	if (md.answer) {
		md.answer = 0;
		random_event(gen, frame(VERSIONS, 0));
	}
	for (uint32_t id = 1; id < 8; id++)
		CHECK(!md.known[id] || id == s.calls[0].id || id == s.calls[1].id || (s.refusals_due | s.sweep) >> id & 1 ||
		      ((s.calls[0].phase == IMS_CANCEL_DUE || s.calls[1].phase == IMS_CANCEL_DUE) && md.offer_id == (int)id));
	for (int i = 0; i < IMS_CALLS; i++) {
		const struct ims_call *c = &s.calls[i];

		CHECK(!c->voice_path || c->has_media);
		CHECK(!s.conflicts_due || c->phase != IMS_CALL || c->ending);
		CHECK(c->phase != IMS_IDLE || (c->id == 255 && !c->incoming && !c->speech));
		CHECK((c->phase == IMS_CALL) == (c->id < 8));
	}
	CHECK(s.calls[0].id != s.calls[1].id || s.calls[0].id == 255);
	CHECK(!(s.calls[0].speech && s.calls[1].speech) && !(s.calls[0].voice_path && s.calls[1].voice_path));
}

static void test_random(void)
{
	long sent = 0, ended = 0, activated = 0, again = 0, two = 0, both_media = 0;

	for (int run = 0; run < 3000; run++) {
		int type;

		seed = 0x9e3779b9u * (run + 1);
		memset(&md, 0, sizeof(md));
		begin();
		for (int i = 0; i < 400; i++) {
			enum ims_phase was = s.calls[0].phase;

			now += rnd(100);
			ims_session_expire(&s, now);
			type = owed();
			if (!type && !s.was_ready)
				random_event(GEN, frame(HOST, 0));
			else if (type && !rnd(3))
				random_event(GEN, due(type));
			else if (rnd(4))
				random_event(GEN, random_to_modem());
			else
				random_event(GEN, random_from_modem());
			sent++;
			two += s.calls[0].phase == IMS_CALL && s.calls[1].phase == IMS_CALL;
			both_media += s.calls[0].has_media && s.calls[1].has_media;
			ended += was == IMS_CALL && s.calls[0].phase == IMS_IDLE;
			again += was == IMS_IDLE && s.calls[0].id == 1;
		}
		/* the modem ends what is left, and we send what is due */
		if (s.calls[0].phase == IMS_OFFERED || s.calls[1].phase == IMS_OFFERED)
			ims_session_expire(&s, now + 500);
		for (int i = 0; i < 60; i++) {
			type = owed();
			if (type)
				random_event(GEN, due(type));
			else if (s.calls[i & 1].phase == IMS_CALL)
				random_event(GEN, frame(DROPPED, s.calls[i & 1].id));
		}
		CHECK(!owed() && s.calls[0].phase == IMS_IDLE && s.calls[1].phase == IMS_IDLE && modem_free());
		activated += md.activated;
		clean(with(HOST, 0, 64, 4, 0));
		CHECK(way_out() == 2);
	}
	/* so that the course is not empty */
	CHECK(ended > 3000 && activated > 1000 && again > 3000 && two > 10000 && both_media > 3000);
	printf("random: %ld steps, %ld calls ended, %ld times id 1 again, %ld times voice path on, %ld steps with two calls, "
	       "%ld of them with media for both\n", sent, ended, again, activated, two, both_media);
}

/* ---- emergency calls and the end of the process ---- */

static struct frame dialled(uint32_t id, uint32_t account, uint32_t mode)
{
	struct frame f = frame(OUTGOING, id);

	put(&f, 64 + 0x80, 4, account);
	put(&f, 64 + 0x89, 1, mode);
	return f;
}

static void test_emergency(void)
{
	static const uint8_t other[] = { 1, 2, 11, 12, 21, 22 };
	struct imsc_event ev;
	int emergencies = 0;

	/* the decoder: 24 only to refuse a call, a state only 0 and alone */
	CHECK(!locks(refusal_with(1, ACCOUNT, 24)));
	CHECK(locks(refusal_with(1, ACCOUNT, 26)) == IMSC_LOCK_CAUSE);
	CHECK(locks(with(OUT_REPLY, 1, 72, 4, 24)) == IMSC_LOCK_CAUSE);
	CHECK(locks(with(PROGRESS, 1, 64 + 0x20c, 4, 24)) & IMSC_LOCK_CAUSE);
	CHECK(!locks(registration(ACCOUNT, 0)) && !locks(registration(EMERGENCY, 0)));
	for (int st = 1; st < 4; st++)
		CHECK(locks(registration(ACCOUNT, st)) == (st == 3 ? IMSC_LOCK_REGISTRATION : 0));
	SAME(dec(registration(ACCOUNT, 4)), IMS_E_VALUE);
	for (int i = 2; i < 32; i++)
		CHECK(locks(with(REGISTRATION, 0, 64 + i, 1, 1)) == IMSC_LOCK_REGISTRATION);
	{
		struct frame f = frame(REGISTER, 0);

		SAME(decode(&f, &ev), IMS_OK);
		CHECK(ev.account == ACCOUNT && !memchr(&ev, 0xa5, sizeof(ev)));
	}

	/* any mode that is not known as another one, on either account, whether there is a call or not */
	begin();
	outgoing(1);
	outgoing(7);
	for (uint32_t account = ACCOUNT; account <= EMERGENCY; account++)
		for (uint32_t mode = 0; mode < 256; mode++) {
			int known = mode == 0 || memchr(other, mode, sizeof(other)) != NULL;

			if (dec(dialled(2, account, mode)))
				continue;
			if (known && account == ACCOUNT) {
				CHECK(on(dialled(2, account, mode)) == (mode ? IMS_E_UNSUPPORTED : IMS_E_BUSY));
				CHECK(ims_session_due(&s, &ev) && ev.cause == 24);
			} else {
				emergencies++;
				SAME(on(dialled(2, account, mode)), IMS_E_EMERGENCY);
				for (uint32_t cause = 0; cause < 41; cause++)
					if (cause != 24)
						CHECK(on(refusal_with(2, account, cause)) == IMS_E_EMERGENCY);
				SAME(on(with(OUT_REPLY, 2, 64, 4, account)), IMS_E_EMERGENCY);
				SAME(on(refusal(2, account ^ 1)), IMS_E_FOREIGN);
				SAME(on(progress(2, 133, 0, 0)), IMS_E_NO_CALL);
				CHECK(ims_session_due(&s, &ev) && ev.cause == 24 && ev.account == (int)account && ev.failed);
			}
			clean(due(OUT_REPLY));
			CHECK(!owed() && !s.refusals_odd && !s.refusals_emergency && s.calls[0].id == 1);
		}
	CHECK(emergencies >= 2 * 125);
	/* before other calls that wait */
	SAME(on(frame(OUTGOING, 2)), IMS_E_BUSY);
	SAME(on(dialled(3, ACCOUNT, 81)), IMS_E_EMERGENCY);
	SAME(on(frame(REGISTER, 0)), IMS_OK);
	CHECK(ims_session_due(&s, &ev) && ev.call == 3);
	SAME(on(with(REGISTER, 0, 64, 1, EMERGENCY)), IMS_E_EMERGENCY);
	CHECK(ims_session_due(&s, &ev) && ev.type == IMSC_REGISTRATION && ev.account == EMERGENCY);
	SAME(on(registration(EMERGENCY, 2)), IMS_E_EMERGENCY);
	SAME(on(registration(ACCOUNT, 0)), IMS_OK);
	CHECK(owed() == REGISTRATION);
	CHECK(way_out() == 3 && s.calls[0].phase == IMS_CALL);
	SAME(on(with(REGISTER, 0, 64, 1, 0)), IMS_E_FOREIGN);
	SAME(on(registration(ACCOUNT, 2)), IMS_E_ORDER);

	/* in every state of the start, and after a failure */
	for (int step = 0; step < 26; step++) {
		int type = 1;

		memset(&s, 0, sizeof(s));
		now = 0;
		ims_session_begin(&s, GEN, SLOT, 0, &limits);
		for (int i = 0; i < step && type; i++) {
			type = owed();
			if (type)
				clean(due(type));
			if (type == OPEN && (step < 24 || i < 10))
				SAME(on(frame(VERSIONS, 0)), IMS_OK);
		}
		if (step == 25)
			CHECK(ims_session_expire(&s, 5000) && s.link == IMS_FAILED);
		SAME(on(dialled(5, EMERGENCY, 81)), IMS_E_EMERGENCY);
		SAME(on(with(REGISTER, 0, 64, 1, EMERGENCY)), IMS_E_EMERGENCY);
		CHECK(ims_session_due(&s, &ev) && ev.type == IMSC_REGISTRATION && ev.account == EMERGENCY);
		clean(due(REGISTRATION));
		/* it may have crossed the end of all calls, from the message about this id to the next answer to IMSC_OPEN */
		CHECK(!!s.strays == ((step >= 16 && step < 19) || step >= 24));
		CHECK((ims_session_note(&s) >> 24 & 3) == (s.strays ? 3 : step >= 12 && step < 19 ? 2 : 0));
		if (s.strays) {
			SAME(on(refusal(5, EMERGENCY)), IMS_E_EMERGENCY);
			CHECK(s.sweep >> 5 & 1 && !s.refusals_due);
		} else {
			CHECK(ims_session_due(&s, &ev) && ev.call == 5 && ev.cause == 24);
			clean(due(OUT_REPLY));
		}
	}
}

/* what is left in the modem for one that dies */
static void test_note(void)
{
	struct imsc_event out[IMS_RESCUE_MAX], ev;
	struct frame f;
	uint64_t note, before;
	int n;

	/* nothing known: all of it, and no answer to a call nobody has read of */
	note = IMS_NOTE_LOST;
	n = ims_rescue(&note, SLOT, out);
	CHECK(n == 19 && note == (1ull << 25 | 2ull << 35));
	for (int i = 0; i < n; i++) {
		f = make(&out[i]);
		CHECK(!locks(f));
		CHECK((int)out[i].type == (i == 0 || i == 3 || i == 4 ? REGISTRATION : i == 1 ? CONFLICT + 1 : i == 2 ? HOST : i < 12 ? END :
		      PROGRESS));
	}
	CHECK(out[0].account == EMERGENCY && out[3].account == EMERGENCY && out[4].account == ACCOUNT);
	CHECK(out[5].call == 1 && out[11].call == 7 && out[12].call == 1 && out[18].call == 7);
	memset(&s, 0, sizeof(s));
	CHECK(ims_session_begin(&s, GEN, SLOT, IMS_NOTE_LOST, &limits) == -1);
	CHECK(ims_session_begin(&s, GEN, SLOT, 2, &limits) == -1);
	CHECK(!ims_session_begin(&s, GEN, SLOT, note, &limits));
	/* read before IMSC_OPEN was answered: may be over already */
	SAME(on(dialled(1, EMERGENCY, 81)), IMS_E_EMERGENCY);
	SAME(on(refusal(1, EMERGENCY)), IMS_E_EMERGENCY);
	for (int i = 0; i < 4; i++)
		clean(due(owed()));
	SAME(on(frame(VERSIONS, 0)), IMS_OK);
	SAME(on(frame(VERSIONS, 0)), IMS_OK);
	CHECK(s.link == IMS_OPENING);
	SAME(on(frame(VERSIONS, 0)), IMS_OK);
	CHECK(s.link == IMS_SWEEPING && start() == 17);

	/* a call with everything, others that wait */
	begin();
	outgoing(1);
	early_media(1);
	clean(frame(OUTGOING, 2));
	SAME(on(dialled(3, ACCOUNT, 90)), IMS_E_EMERGENCY);
	SAME(on(dialled(4, EMERGENCY, 81)), IMS_E_EMERGENCY);
	note = ims_session_note(&s);
	n = ims_rescue(&note, SLOT, out);
	CHECK(n == 13 && !note);
	for (int i = 0; i < n; i++)
		make(&out[i]);
	CHECK(out[0].type == IMSC_REGISTRATION && out[1].type == IMSC_CONFLICT_REPLY && out[2].call == 3 &&
	      out[2].account == ACCOUNT && out[2].cause == 24 && out[3].call == 4 && out[3].account == EMERGENCY &&
	      out[3].cause == 24 && out[4].type == IMSC_HOST_STATE && out[5].account == EMERGENCY && out[6].account == ACCOUNT &&
	      out[7].type == IMSC_SPEECH && out[7].call == 1 && out[8].type == IMSC_FILTER_STOP && out[8].bearer == 7 &&
	      out[9].type == IMSC_MEDIA_END && out[10].type == IMSC_MEDIA_END && out[11].type == IMSC_OUTGOING_REPLY &&
	      out[11].call == 2 && out[12].type == IMSC_PROGRESS && out[12].call == 1);

	/* two calls with a bearer each, and with the same */
	for (int bearer = 7; bearer < 9; bearer++) {
		begin();
		outgoing(1);
		early_media(1);
		outgoing(2);
		clean(progress(1, 131, 0, 0));
		clean(with(SPEECH, 1, 72, 4, 0));
		if (bearer == 8)
			clean(with(FILTER_START, 0, 68, 4, 8));
		clean(medium(SETUP, 2, 4, 0x0c - 0x20, 4, bearer));
		clean(progress(2, 132, 0, 0));
		clean(with(SPEECH, 2, 72, 4, 1));
		before = note = ims_session_note(&s);
		n = ims_rescue(&note, SLOT, out);
		CHECK(n == 11 + (bearer == 8) && !note);
		CHECK(out[5].type == IMSC_SPEECH && out[5].call == 2 && out[6].type == IMSC_FILTER_STOP && out[6].bearer == 7);
		CHECK(bearer == 7 || (out[7].type == IMSC_FILTER_STOP && out[7].bearer == 8));
		for (int i = 0; i < 2; i++)
			CHECK(out[n - 4 + i].type == IMSC_MEDIA_END && out[n - 4 + i].call == i + 1 &&
			      out[n - 2 + i].type == IMSC_PROGRESS && out[n - 2 + i].call == i + 1);
		/* the whole of it is still to do, or only the last of it */
		CHECK(bearer == 7 || ims_rescue_left(before, note, out, n, 0) == before);
		note = ims_rescue_left(before, note, out, n, n - 1);
		CHECK(ims_rescue(&note, SLOT, out) == 9 && out[7].call == 1 && out[8].call == 2);
	}
	begin();
	outgoing(1);
	early_media(1);
	clean(frame(OUTGOING, 2));
	SAME(on(dialled(4, EMERGENCY, 81)), IMS_E_EMERGENCY);
	/* an answer about to be written: never a second one */
	f = refusal(4, EMERGENCY);
	decode(&f, &ev);
	CHECK(ims_session_note(&s) >> 4 & 1);
	note = ims_session_note_before(&s, GEN, now, &ev);
	CHECK(!(note >> 4 & 1) && note & IMS_NOTE_CLOSED);
	f = refusal(6, EMERGENCY);
	decode(&f, &ev);
	CHECK(ims_session_note_before(&s, GEN, now, &ev) == ims_session_note(&s));	/* not allowed, not written */

	/* read by whoever holds the port afterwards */
	note = IMS_NOTE_CLEAR;
	f = dialled(2, EMERGENCY, 0);
	decode(&f, &ev);
	CHECK(ims_note_add(note, 0, &ev) == note);
	note = ims_note_add(note, SLOT, &ev);
	n = ims_rescue(&note, SLOT, out);
	CHECK(n == 6 && out[2].call == 2 && out[2].account == EMERGENCY && !note);
	/* after ids were ended blindly none is answered, but all are ended once more */
	note = ims_note_add(1ull << 25, SLOT, &ev);
	CHECK(note == 3ull << 24 && ims_rescue(&note, SLOT, out) == 19);
	/* the same after a handover, whatever waited before it */
	note = ims_note_add(ims_note_add(5ull << 32 | 1ull << 26, SLOT, &ev), SLOT, &(struct imsc_event){ .type = IMSC_HANDOVER,
			    .slot = SLOT, .account = ACCOUNT, .handover = IMSC_HANDOVER_SUCCEEDED });
	CHECK(note == 3ull << 24);
	/* answers to IMSC_OPEN are counted */
	f = frame(VERSIONS, 0);
	decode(&f, &ev);
	CHECK(ims_note_add(2ull << 35, SLOT, &ev) == 1ull << 35 && !ims_note_add(0, SLOT, &ev));
	/* an offer taken back; its answer read before, and after */
	begin();
	SAME(on(frame(OFFER, 200)), IMS_OK);
	note = ims_session_note(&s);
	f = in_reply(200, 3, 0, 0);
	decode(&f, &ev);
	CHECK(ims_note_add(ims_rescue(&note, SLOT, out) ? note : 1, SLOT, &ev) == IMS_NOTE_CLEAR);
	CHECK(out[5].type == IMSC_INCOMING_CANCEL && out[5].sequence == 200);
	note = ims_note_add(ims_session_note(&s), SLOT, &ev);
	n = ims_rescue(&note, SLOT, out);
	CHECK(n == 7 && out[6].call == 3 && out[6].type == IMSC_PROGRESS);
	/* nobody knows whether it was written, or taken back: that must not be done again, only what becomes of it ends */
	{
		struct frame g = frame(OFFER, 201);
		struct imsc_event reply = ev, w;

		reply.sequence = 201;
		for (int i = 0; i < 2; i++) {
			begin();
			if (i)
				SAME(on(g), IMS_OK);
			g = frame(i ? CANCEL : OFFER, 201);
			decode(&g, &w);
			note = ims_session_note_before(&s, GEN, now, &w);
			n = ims_rescue(&note, SLOT, out);
			CHECK(n == 5 && note);
			CHECK(!ims_session_begin(&s, GEN + 1, SLOT, note, &limits));
			CHECK(ims_session_note(&s) == note);
			note = ims_note_add(note, SLOT, &reply);
			n = ims_rescue(&note, SLOT, out);
			CHECK(n == 7 && out[6].call == 3 && out[6].type == IMSC_PROGRESS && !note);
			/* the next process gets the answer */
			start_of(GEN + 1);
			SAME(at(GEN + 1, frame(OFFER, 201)), IMS_E_REUSED);
			SAME(ims_session_event(&s, GEN + 1, now, &reply), IMS_E_STALE);
			CHECK(owed() == PROGRESS && !s.adrift);
		}
	}

	/* the answer to the IMSC_OPEN of the last process does not count for ours, unless it never comes */
	for (int i = 0; i < 2; i++) {
		memset(&s, 0, sizeof(s));
		ims_session_begin(&s, GEN, SLOT, 0, &limits);
		for (int k = 0; k < 4; k++)
			clean(due(owed()));
		note = ims_session_note(&s);
		CHECK(s.link == IMS_OPENING && ims_rescue(&note, SLOT, out) == 5);
		CHECK(!ims_session_begin(&s, GEN + 1, SLOT, note, &limits));
		for (int k = 0; k < 4; k++)
			SAME(at(GEN + 1, due(owed())), IMS_OK);
		SAME(at(GEN + 1, frame(VERSIONS, 0)), IMS_OK);
		CHECK(s.link == IMS_OPENING);
		if (i)
			CHECK(ims_session_expire(&s, s.deadline));
		else
			SAME(at(GEN + 1, frame(VERSIONS, 0)), IMS_OK);
		CHECK(s.link == IMS_SWEEPING);
	}
	/* a handover: the calls that wait may be forgotten, so none is answered */
	in_call();
	SAME(on(moved(0)), IMS_OK);
	SAME(on(dialled(2, ACCOUNT, 81)), IMS_E_EMERGENCY);
	SAME(on(moved(1)), IMS_OK);
	SAME(on(refusal(2, ACCOUNT)), IMS_E_NO_CALL);
	CHECK(owed() == PROGRESS);
	clean(due(PROGRESS));
	SAME(on(frame(HANGUP, 1)), IMS_OK);
	CHECK(way_out() == 4 && s.link == IMS_CLOSED);
	CHECK(start() == 21 && ims_session_note(&s) == IMS_NOTE_CLEAR);
	clean(frame(HOST, 0));
	outgoing(1);
}

/*
 * A modem that answers late, both ways, and a process that ends anywhere: before and after each write and each note, with
 * another one that keeps the port open, or with the port closed. A call dialled as an emergency call has to end up on the
 * circuit switched network, and nothing may stop the modem.
 */
#define QUEUE	256
struct queue {
	struct frame f[QUEUE];
	unsigned int in, out;
};

static struct world {
	struct { uint8_t live, waiting, emergency; } call[8];
	int host, offer, sequence;
	int mt;				/* the offer as call control sees it: 0 none, 255 refused, 256 open, or the call id */
	int reg;			/* 0..3 as in IMSC_REGISTRATION, 3: ends */
	int emergency;			/* 0 none, 1 waits for its registration, 2 for the answer to its call, 3 for the end of ours */
	int stopped;
	int excused;			/* a call may have been lost with a closed port or an answer nobody knows of */
} w;
static struct queue up, down;
static uint64_t note, gen;
static long other_way, lost_excused, lost_calls, crashes[6], registered;

static void push(struct queue *q, struct frame f)
{
	CHECK(q->in - q->out < QUEUE);
	q->f[q->in++ % QUEUE] = f;
}

static struct frame *pull(struct queue *q)
{
	return q->in == q->out ? NULL : &q->f[q->out++ % QUEUE];
}

static uint32_t world_id(void)
{
	for (uint32_t id = 1; id < 8; id++)
		if (!w.call[id].live) {
			memset(&w.call[id], 0, sizeof(w.call[id]));
			w.call[id].live = 1;
			return id;
		}
	return 0;
}

/* the call is over without another way */
static void world_lost(uint32_t id)
{
	if (w.call[id].live && w.call[id].waiting && w.call[id].emergency) {
		w.emergency = 0;
		if (w.excused)
			lost_excused++;
		else
			lost_calls++;
	}
	w.call[id].live = 0;
}

static void world_registers(void)
{
	w.reg = 1;
	push(&up, frame(PROFILE, 0));
	push(&up, frame(REGISTER, 0));
}

static void world_ends_registration(void)
{
	w.reg = 3;
	push(&up, frame(DEREGISTER, 0));
}

static void world_reads(void)
{
	struct frame *f = pull(&down);
	uint32_t msg, id, cause;

	if (!f)
		return;
	msg = number(f, 0);
	id = number(f, 68) & 7;
	switch (msg) {
	case OPEN:
		w.mt = w.reg = 0;
		w.host = 0;
		if (rnd(40))
			push(&up, frame(VERSIONS, 0));
		push(&up, frame(CARD_QUERY, 0));
		break;
	case CARD:
		push(&up, frame(CARD_READ, 0));
		break;
	case CARD_DATA:
		if (f->b[65] < 3)
			push(&up, with(CARD_READ, 0, 64, 1, f->b[65] + 1));
		break;
	case HOST:
		w.host = f->b[64];
		if (w.host && !w.reg)
			world_registers();
		else if (!w.host && w.reg)
			world_ends_registration();
		break;
	case REGISTRATION:
		if (f->b[64] == EMERGENCY) {
			if (w.emergency == 1) {
				w.emergency = 0;
				other_way++;
			}
			if (f->b[65])
				w.stopped = msg;
			break;
		}
		if (!f->b[65])
			w.reg = 0;
		else if (w.reg == 3)
			push(&up, frame(DEREGISTER, 0));
		else if ((!w.reg && f->b[65] > 1) || (w.reg == 1 && f->b[65] > 2) || (w.reg == 2 && f->b[65] == 1))
			w.stopped = msg;
		else
			w.reg = f->b[65];
		registered += w.reg == 2;
		break;
	case CONFLICT + 1:
		if (w.emergency == 3) {
			w.emergency = 0;
			other_way++;
		}
		break;
	case OUT_REPLY:
		cause = number(f, 72);
		if (!w.call[id].live || !w.call[id].waiting)
			w.stopped = msg;
		if (f->b[76] && w.call[id].emergency && (cause == 1 || cause == 3 || (cause >= 6 && cause <= 8) ||
		    (cause >= 10 && cause <= 12) || cause == 14 || cause == 23 || cause == 24 || cause == 39)) {
			w.emergency = 0;
			other_way++;
		} else if (w.call[id].emergency) {
			world_lost(id);
		}
		w.call[id].waiting = 0;
		w.call[id].live = !f->b[76];
		break;
	case SPEECH:
	case RING:
	case ANSWER_REPLY:
		if (!w.call[id].live)
			w.stopped = msg;
		break;
	case OFFER:
		w.offer = w.reg == 2;
		w.sequence = f->b[68];
		w.mt = w.offer ? 256 : 255;
		if (!w.offer)
			push(&up, in_reply(w.sequence, 255, 1, 0));
		break;
	case CANCEL:
		/* none there, or one that is over */
		if (!w.mt || (w.mt < 8 && !w.call[w.mt].live))
			w.stopped = msg;
		else if (w.mt < 8)
			w.call[w.mt].live = 0;
		w.offer = w.mt = 0;
		break;
	case PROGRESS:
		if (f->b[64 + 0x214] == 133)
			world_lost(id);
		break;
	}
	if (w.stopped) {
		printf("message %x call %u stops the modem\n", msg, id);
		CHECK(0);
		w.stopped = 0;
	}
}

static void host_reads(void);
static long rescues_stopped;

static void world_acts(void)
{
	static const uint32_t about[] = { HANGUP, DROPPED, ANSWER, RTP_ARRIVED };
	static const uint8_t modes[] = { 81, 82, 100, 205, 0 };
	uint32_t what = rnd(13), id, waiting = 0;
	struct frame f;

	if (what < 2 && !w.emergency) {
		if (!w.host) {
			other_way++;		/* the modem does not ask */
		} else if (rnd(2)) {
			push(&up, with(PROFILE, 0, 64, 1, EMERGENCY));
			push(&up, with(REGISTER, 0, 64, 1, EMERGENCY));
			w.emergency = 1;
		} else if (!rnd(3) && (w.call[1].live || w.call[2].live)) {
			w.emergency = 3;
			push(&up, frame(CONFLICT, 1));
		} else {
			id = world_id();
			if (!id)
				return;
			w.emergency = 2;
			w.call[id].waiting = w.call[id].emergency = 1;
			what = modes[rnd(5)];
			f = dialled(id, what ? ACCOUNT + rnd(2) : EMERGENCY, what);
			if (rnd(2)) {		/* only the number says it */
				f = dialled(id, ACCOUNT, 0);
				memcpy(f.b + 64, "112\0\0\0\0\0\0", 9);
			}
			push(&up, f);
		}
	} else if (what < 4 && w.host) {
		id = world_id();
		if (!id)
			return;
		w.call[id].waiting = 1;
		push(&up, dialled(id, ACCOUNT, 0));
	} else if (what < 7 && w.offer) {
		id = rnd(4) ? world_id() : 0;
		w.offer = 0;
		if (w.mt == 256)
			w.mt = id ? id : 255;
		push(&up, in_reply(w.sequence, id ? id : 255, !id, 0));
	} else if (what < 10) {
		id = 1 + rnd(7);
		what = about[rnd(4)];
		if (w.call[id].live)
			push(&up, frame(what, what == ANSWER ? 255 : id));
	} else if (what == 12) {
		if (!w.host)
			return;
		if (w.reg == 2 && !rnd(4))
			world_ends_registration();
		else if (!w.reg && !rnd(4))
			world_registers();
		else if (!rnd(4))
			push(&up, frame(END_WAITING + 2 * rnd(3) - 2, 0));
		else if (!rnd(4))
			push(&up, frame(USSD, 0));
	} else if (what == 10 && !rnd(4)) {
		/* A handover. A message that is on its way to a call it makes the modem forget would stop it; nothing here can
		 * prevent that, so it comes alone. */
		for (id = 1; id < 8; id++)
			waiting |= w.call[id].waiting;
		if (waiting || w.offer || w.emergency || down.in != down.out || !w.call[1].live)
			return;
		push(&up, moved(0));
		what = 1 + rnd(4);
		push(&up, moved(what));
		if (what == 1 || (what == 4 && rnd(2)))
			memset(w.call, 0, sizeof(w.call));
		w.excused = 1;
		while (up.in != up.out)
			host_reads();
	}
}

static void host_reads(void)
{
	struct frame *f = pull(&up);
	struct imsc_event ev;

	if (!f || decode(f, &ev))
		return;
	if (imsc_dials_one_of(f->b, f->len, "110,112"))
		ev.mode = IMSC_MODE_EMERGENCY;
	ims_session_event(&s, gen, now, &ev);
	note = ims_session_note(&s);
}

/* stop: 1 before the write, 2 after it; returns 1 if it was to be written */
static int host_writes(struct frame f, int stop)
{
	struct imsc_event ev;

	if (decode(&f, &ev) || ims_session_may_send(&s, gen, now, &ev))
		return 0;
	note = ims_session_note_before(&s, gen, now, &ev);
	if (stop && (ev.type == IMSC_OUTGOING_REPLY || ev.type == IMSC_PROGRESS))
		w.excused = 1;
	if (stop != 1)
		push(&down, f);
	if (stop)
		return 1;
	SAME(ims_session_event(&s, gen, now, &ev), IMS_OK);
	note = ims_session_note(&s);
	return 1;
}

/* now and then not to its end: the modem takes nothing, or the one who does it dies as well */
static void rescue(void)
{
	struct imsc_event out[IMS_RESCUE_MAX];
	uint64_t after = note;
	int n = ims_rescue(&after, SLOT, out), stop = rnd(6) ? n : (int)rnd(n);

	CHECK(n <= IMS_RESCUE_MAX);
	for (int i = 0; i < stop; i++)
		push(&down, make(&out[i]));
	if (stop < n) {
		rescues_stopped++;
		if (rnd(2)) {
			note = ims_rescue_left(note, after, out, n, stop);
		} else {
			note = ims_rescue_left(note, after, out, n, stop + 1);
			if (out[stop].type == IMSC_OUTGOING_REPLY || out[stop].type == IMSC_PROGRESS)
				w.excused = 1;
			if (rnd(2))
				push(&down, make(&out[stop]));
		}
		while (rnd(2))
			world_reads();
		rescue();
		return;
	}
	note = after;
}

/* whoever keeps the port open */
static void guard_reads(void)
{
	struct frame *f = pull(&up);
	struct imsc_event ev, answer;

	if (!f || decode(f, &ev))
		return;
	note = ims_note_add(note, SLOT, &ev);
	if (ims_answer(&ev, &answer))
		push(&down, make(&answer));
	if (ev.type == IMSC_REGISTER || ev.type == IMSC_OUTGOING || ev.type == IMSC_INCOMING_REPLY)
		rescue();
}

enum { KEPT, CLOSED, LOST, RESET, UNREAD, FAILED };

static void crash(int how)
{
	crashes[how]++;
	switch (how) {
	case UNREAD:			/* one was read and not noted */
		if (pull(&up)) {
			note |= IMS_NOTE_CLOSED;
			w.excused = 1;
		}
		/* fall through */
	case KEPT:
		for (uint32_t n = rnd(4); n--;)
			guard_reads();
		break;
	case CLOSED:
	case LOST:
		up.out = up.in;
		note = how == LOST ? IMS_NOTE_LOST : note | IMS_NOTE_CLOSED;
		w.excused = 1;
		break;
	case RESET:
		up.out = up.in;
		down.out = down.in;
		memset(&w, 0, sizeof(w));
		note = IMS_NOTE_CLEAR;
		break;
	}
	rescue();
}

static void world_begin(void)
{
	rescue();
	CHECK(!ims_session_begin(&s, ++gen, SLOT, note, &limits));
	note = ims_session_note(&s);
}

static void world_settles(int with_host)
{
	for (int i = 0, idle = 0; i < 400 && idle < 3; i++) {
		int type;

		if (with_host && up.in == up.out && down.in == down.out && s.deadline) {
			now = s.deadline;
			ims_session_expire(&s, now);
			note = ims_session_note(&s);
		}
		if (with_host && s.link == IMS_FAILED) {
			rescue();
			with_host = 0;
		}
		type = with_host ? owed() : 0;
		idle = up.in == up.out && down.in == down.out && !type ? idle + 1 : 0;
		if (type)
			host_writes(due(type), 0);
		world_reads();
		if (with_host)
			host_reads();
		else
			guard_reads();
	}
	CHECK(up.in == up.out && down.in == down.out && !w.emergency);
	for (int id = 1; id < 8; id++)
		CHECK(!w.call[id].live);
}

static void test_restart(void)
{
	long steps = 0, ready = 0;

	other_way = lost_excused = lost_calls = registered = 0;
	gen = 0;
	memset(&s, 0, sizeof(s));
	for (int run = 0; run < 3000; run++) {
		seed = 0x7f4a7c15u * (run + 1);
		memset(&w, 0, sizeof(w));
		up.in = up.out = down.in = down.out = 0;
		note = rnd(2) ? IMS_NOTE_LOST : IMS_NOTE_CLEAR;
		w.excused = 1;
		world_begin();
		for (int i = 0; i < 400; i++, steps++) {
			struct imsc_event ev;
			int type, stop = 0;

			/* the limit is far longer than the way to the modem and back */
			if (s.link != IMS_OPENING || (up.in == up.out && down.in == down.out))
				now += rnd(60);
			if (ims_session_expire(&s, now))
				note = ims_session_note(&s);
			if (s.link == IMS_CONFIRMED && !s.doubtful && !s.strays && s.calls[0].moving == IMS_NOT_MOVED &&
			    s.calls[1].moving == IMS_NOT_MOVED)
				w.excused = 0;
			ready += ims_session_ready(&s);
			type = owed();
			if (s.link == IMS_FAILED && !rnd(4)) {
				crashes[FAILED]++;
				world_begin();
				continue;
			}
			if (!rnd(60))
				stop = 1 + rnd(4);
			if (stop > 2) {
				crash(rnd(5));
			} else if (!type && s.link == IMS_CONFIRMED && !s.was_ready) {
				host_writes(frame(HOST, 0), stop);
			} else if (!type && s.registration == IMS_ASKED) {
				host_writes(registration(ACCOUNT, 1), stop);
			} else if (type && rnd(4)) {
				CHECK(ims_session_due(&s, &ev));
				host_writes(make(&ev), stop);
			} else if (rnd(3)) {
				struct frame f = rnd(300) ? random_to_modem() : with(HOST, 0, 64, 4, 0);

				if (f.b[76] && number(&f, 0) == OUT_REPLY)
					put(&f, 72, 4, rnd(27));
				stop = host_writes(f, stop) ? stop : 0;
			} else {
				stop = 0;
			}
			if (stop == 1 || stop == 2)
				crash(rnd(3));
			if (stop) {		/* for a while there is only the other one */
				for (uint32_t n = rnd(12); n--;) {
					world_reads();
					if (!rnd(4))
						world_acts();
					guard_reads();
				}
				world_begin();
			}
			if (rnd(3))
				world_reads();
			if (!rnd(3))
				world_acts();
			if (rnd(3))
				host_reads();
		}
		/* at last an orderly end, or one more crash and nobody who starts again */
		if (rnd(2)) {
			if (s.link == IMS_FAILED)
				world_begin();
			host_writes(with(HOST, 0, 64, 4, 0), 0);
			world_settles(1);
		} else {
			crash(rnd(3));
		}
		if (rnd(2))
			rescue();
		world_settles(0);
		CHECK(!w.host);
	}
	CHECK(!lost_calls && rescues_stopped > 1000 && other_way > 10000 && ready > steps / 10 && registered > 3000);
	for (int i = 0; i < 6; i++)
		CHECK(crashes[i] > 100);
	printf("restart: %ld steps, %ld ends of the process (%ld port kept, %ld closed, %ld nothing known, %ld modem reset, %ld one frame "
	       "lost), %ld times failed;\n  emergency calls: %ld went the other way, %ld ended without it as they were lost unread or "
	       "their answer unknown, %ld for no such reason\n", steps, crashes[0] + crashes[1] + crashes[2] + crashes[3] + crashes[4],
	       crashes[0], crashes[1], crashes[2], crashes[3], crashes[4], crashes[5], other_way, lost_excused, lost_calls);
}

/* Any bytes: no access outside the frame (sanitizer), and nothing outside the ranges in an event. */
static void test_noise(void)
{
	long good = 0;

	seed = 12345;
	for (int i = 0; i < 200000; i++) {
		struct frame f = frame(table[rnd(TYPES)].msg, rnd(8));
		struct imsc_event ev;
		size_t used = 64 + (f.b[16] | f.b[17] << 8);

		for (uint32_t n = rnd(4); n--;)
			f.b[rnd(rnd(2) ? 160 : used)] = rnd(256);
		if (!rnd(4))
			f.len = rnd(3500);
		if (decode(&f, &ev))
			continue;
		good++;
		CHECK((ev.call < 8 || ev.call == 255) && ev.slot < 2 && ev.media.direction < 4 && ev.media.receive_count <= 8 &&
		      ev.media.send.ptime <= 260 && ev.media.send.ptime % 20 == 0 && ev.sequence < 256 && ev.handover <= 4);
	}
	CHECK(good > 10000 && good < 199000);
}

/* ---- registration, SIM and what else waits for an answer ---- */

static void test_registration(void)
{
	struct imsc_event ev;

	memset(&s, 0, sizeof(s));
	ims_session_begin(&s, GEN, SLOT, 0, &limits);
	SAME(on(frame(CARD_QUERY, 0)), IMS_E_NOT_READY);
	while (owed() != OPEN)
		clean(due(owed()));
	clean(due(OPEN));
	SAME(on(frame(VERSIONS, 0)), IMS_OK);
	/* the SIM: one item after the other, only the IMSI with a value, each answer once */
	SAME(on(frame(CARD, 0)), IMS_E_ORDER);
	SAME(on(frame(CARD_QUERY, 0)), IMS_OK);
	clean(due(CARD));
	for (int item = 0; item < 4; item++) {
		SAME(on(frame(CARD_DATA, 0)), IMS_E_ORDER);
		SAME(on(with(CARD_READ, 0, 64, 1, item)), IMS_OK);
		CHECK(ims_session_due(&s, &ev) && ev.item == item && ev.failed == !!item);
		clean(due(CARD_DATA));
	}
	SAME(dec(with(CARD_READ, 0, 64, 1, 4)), IMS_E_VALUE);
	SAME(dec(with(CARD_DATA, 0, 65, 1, 4)), IMS_E_FATAL);
	SAME(dec(with(CARD_DATA, 0, 67, 1, 4)), IMS_E_VALUE);
	SAME(dec(with(CARD_DATA, 0, 80, 1, 'x')), IMS_E_VALUE);
	CHECK(owed() == END);

	/* nothing before the modem asks, 2 only right after 1, and no offer without */
	while (owed())
		clean(due(owed())), s.link == IMS_OPENING ? SAME(on(frame(VERSIONS, 0)), IMS_OK) : (void)0;
	SAME(on(registration(ACCOUNT, 1)), IMS_E_NOT_READY);
	SAME(on(frame(REGISTER, 0)), IMS_E_NOT_READY);
	clean(frame(HOST, 0));
	SAME(on(registration(ACCOUNT, 1)), IMS_E_NOT_READY);
	SAME(on(frame(PROFILE, 0)), IMS_OK);
	SAME(on(registration(ACCOUNT, 1)), IMS_E_ORDER);
	SAME(on(registration(ACCOUNT, 2)), IMS_E_ORDER);
	SAME(on(frame(OFFER, 1)), IMS_E_NOT_READY);
	SAME(on(frame(REGISTER, 0)), IMS_OK);
	CHECK(s.access == 3 && !owed());
	SAME(on(registration(ACCOUNT, 2)), IMS_E_ORDER);
	SAME(on(registration(EMERGENCY, 1)), IMS_E_EMERGENCY);
	clean(registration(ACCOUNT, 1));
	SAME(on(registration(ACCOUNT, 1)), IMS_E_ORDER);
	SAME(on(frame(OFFER, 1)), IMS_E_NOT_READY);
	/* even before an emergency call: the modem must not see anything in between */
	SAME(on(dialled(3, EMERGENCY, 81)), IMS_E_EMERGENCY);
	CHECK(ims_session_due(&s, &ev) && ev.type == IMSC_REGISTRATION && ev.registration == 2 && ev.access == 3);
	clean(due(REGISTRATION));
	clean(due(OUT_REPLY));
	SAME(on(registration(ACCOUNT, 1)), IMS_E_ORDER);
	SAME(on(registration(ACCOUNT, 2)), IMS_E_ORDER);
	clean(frame(OFFER, 1));
	clean(frame(CANCEL, 1));

	/* taken back: 0 at once; a new one from there */
	SAME(on(frame(DEREGISTER, 0)), IMS_OK);
	CHECK(s.registration == IMS_UNREGISTERED && ims_session_due(&s, &ev) && !ev.registration && ev.account == ACCOUNT);
	SAME(on(frame(OFFER, 2)), IMS_E_NOT_READY);
	SAME(on(frame(REGISTER, 0)), IMS_OK);
	SAME(on(registration(ACCOUNT, 1)), IMS_E_ORDER);
	clean(due(REGISTRATION));
	clean(registration(ACCOUNT, 1));
	clean(due(REGISTRATION));
	/* asked for once more: from 0 through all of it */
	SAME(on(frame(REGISTER, 0)), IMS_OK);
	clean(due(REGISTRATION));
	clean(registration(ACCOUNT, 1));
	clean(due(REGISTRATION));
	CHECK(s.registration == IMS_REGISTERED && !owed());
	SAME(on(with(DEREGISTER, 0, 64, 1, EMERGENCY)), IMS_OK);
	CHECK(s.registration == IMS_REGISTERED && ims_session_due(&s, &ev) && ev.account == EMERGENCY);
	clean(due(REGISTRATION));
	clean(with(HOST, 0, 64, 4, 0));
	CHECK(s.registration == IMS_UNREGISTERED && way_out() == 2);
}

static void test_answers(void)
{
	static const uint32_t asks[] = { SWITCH, END_WAITING, END_ACTIVE, END_ALL, ATH };
	struct imsc_event ev, a;
	struct frame f;

	for (int state = 0; state < 3; state++) {
		/* closed, in a call, with an offer */
		if (state)
			begin();
		else
			memset(&s, 0, sizeof(s)), ims_session_begin(&s, GEN, SLOT, 0, &limits), clean(due(REGISTRATION));
		for (uint32_t account = ACCOUNT; account <= EMERGENCY; account++) {
			if (state == 1 && s.calls[0].phase == IMS_IDLE)
				outgoing(1), early_media(1);
			if (state == 2 && s.calls[0].phase == IMS_IDLE)
				SAME(on(frame(OFFER, account)), IMS_OK);
			f = with(CONFLICT, 1, 64, 4, account);
			SAME(on(f), IMS_OK);
			CHECK(ims_session_due(&s, &ev) && ev.type == IMSC_CONFLICT_REPLY && ev.account == (int)account);
			clean(due(CONFLICT + 1));
			if (state) {
				CHECK(state == 1 ? s.calls[0].ending : s.calls[0].phase == IMS_CANCEL_DUE);
				CHECK(way_out() == (state == 1 ? 4 : 1) && s.calls[0].phase == IMS_IDLE);
			}
		}
		for (int i = 0; i < 5; i++) {
			int ends = i > 1;

			if (state == 1 && s.calls[0].phase == IMS_IDLE)
				outgoing(1), set_up(1);
			f = frame(asks[i], 0);
			decode(&f, &ev);
			CHECK(ims_answer(&ev, &a) && a.type == ev.type + 1 && a.failed == !i);
			SAME(on(make(&a)), IMS_E_ORDER);
			SAME(on(f), IMS_OK);
			CHECK(ims_session_due(&s, &ev) && !memcmp(&a, &ev, sizeof(a)));
			clean(due(asks[i] + 1));
			if (state == 1)
				CHECK(way_out() == (ends ? 3 : 0) && (s.calls[0].phase == IMS_IDLE) == ends);
		}
		if (state == 1) {
			SAME(on(frame(HANGUP, 1)), IMS_E_NO_CALL);
			CHECK(!owed());
		}
		SAME(on(frame(USSD, 0)), IMS_OK);
		CHECK(ims_session_due(&s, &ev) && ev.type == IMSC_USSD_REPLY && ev.source == 0x102 && ev.toolkit == 1);
		clean(due(USSD + 1));
	}
	f = frame(DEREGISTER, 0);
	decode(&f, &ev);
	CHECK(ev.reason == 7 && ev.cause == 9 && ims_answer(&ev, &a) && a.type == IMSC_REGISTRATION && !a.registration);
	f = frame(OUTGOING, 1);
	decode(&f, &ev);
	CHECK(!ims_answer(&ev, &a));
	/* whatever id it names */
	SAME(dec(with(CONFLICT, 1, 68, 4, 0xffffffff)), IMS_OK);

	/* the user answers: the modem does not say which call */
	begin();
	SAME(on(frame(ANSWER, 255)), IMS_E_NO_CALL);
	incoming(1, 2);
	set_up(2);
	SAME(on(frame(ANSWER, 255)), IMS_OK);
	SAME(on(frame(ANSWER, 255)), IMS_E_DUPLICATE);
	SAME(on(frame(ANSWER_REPLY, 255)), IMS_E_CALL_ID);
	clean(frame(ANSWER_REPLY, 2));
	CHECK(s.calls[0].answered);
}

/* the caller ends it, in every state of a call and with every cause */
static void test_end(void)
{
	static const uint8_t causes[] = { 0, 5, 6, 24, 25 };
	struct imsc_event ev;

	for (int i = 0; i < 5; i++) {
		uint8_t c = causes[i];

		begin();
		ims_session_end(&s, 0, c);
		CHECK(!owed());
		SAME(on(frame(OFFER, 1)), IMS_OK);
		ims_session_end(&s, 0, i % 2 ? 0 : 4);
		CHECK(ims_session_due(&s, &ev) && ev.type == IMSC_INCOMING_CANCEL && ev.cause == (i % 2 ? 0 : 4) && !s.deadline);
		CHECK(way_out() == 1 && s.calls[0].phase == IMS_IDLE);
		/* before the answer to the modem: its own cause */
		SAME(on(frame(OUTGOING, 1)), IMS_OK);
		ims_session_end(&s, 0, c);
		ims_session_end(&s, 0, 13);
		CHECK(ims_session_due(&s, &ev) && ev.type == IMSC_OUTGOING_REPLY && ev.failed && ev.cause == c);
		CHECK(way_out() == 1 && s.calls[0].phase == IMS_IDLE);
		/* hung up meanwhile: not to be made another way */
		SAME(on(frame(OUTGOING, 1)), IMS_OK);
		SAME(on(frame(HANGUP, 1)), IMS_OK);
		ims_session_end(&s, 0, c);
		CHECK(ims_session_due(&s, &ev) && ev.type == IMSC_PROGRESS && ev.step == 133 && ev.cause == 0);
		CHECK(way_out() == 2);
		/* later 24 has no meaning any more */
		outgoing(1);
		early_media(1);
		ims_session_end(&s, 0, c);
		for (int n = 0; n < 3; n++)
			clean(due(owed()));
		CHECK(ims_session_due(&s, &ev) && ev.type == IMSC_PROGRESS && ev.cause == (c == 24 ? 0 : c));
		CHECK(way_out() == 1 && s.calls[0].phase == IMS_IDLE);
		/* circuit switched now: only the media */
		in_call();
		SAME(on(moved(0)), IMS_OK);
		SAME(on(moved(1)), IMS_OK);
		ims_session_end(&s, 0, c);
		CHECK(way_out() == 2 && s.calls[0].phase == IMS_CALL && !s.calls[0].ending);
	}
}

static struct frame number_dialled(const char *n)
{
	struct frame f = frame(OUTGOING, 1);

	memset(f.b + 64, 0, 128);
	memcpy(f.b + 64, n, strlen(n));
	return f;
}

static void test_numbers(void)
{
	static const struct { const char *a, *b; int same; } pairs[] = {
		{ "+15550100", "+15550100", 1 }, { "15550100", "+1 (555) 01-00", 1 }, { "+15550100", "+15550101", 0 },
		{ "+1555010", "+15550100", 0 }, { "+15550100", "+1555010", 0 }, { "", "", 0 }, { "+", "+", 0 }, { "", "1", 0 },
		{ "*21#", "*21#", 0 }, { "112", "112", 1 }, { "1p12", "112", 0 },
	};
	struct imsc_event ev;
	struct frame f;

	for (size_t i = 0; i < sizeof(pairs) / sizeof(pairs[0]); i++) {
		f = number_dialled(pairs[i].a);
		CHECK(imsc_dials(f.b, f.len, pairs[i].b) == pairs[i].same);
	}
	f = number_dialled("112");
	CHECK(imsc_dials_one_of(f.b, f.len, "110,112") && imsc_dials_one_of(f.b, f.len, "112,") && imsc_dials_one_of(f.b, f.len, ",112"));
	CHECK(!imsc_dials_one_of(f.b, f.len, "110,1120,11") && !imsc_dials_one_of(f.b, f.len, "") && !imsc_dials_one_of(f.b, f.len, NULL));
	CHECK(!imsc_dials(f.b, f.len, NULL) && !imsc_dials(f.b, 64 + 0x187, "112") && !imsc_dials(f.b, 0, "112"));
	memset(f.b + 64, '1', 128);		/* no end */
	CHECK(!imsc_dials(f.b, f.len, "1"));
	f = frame(HANGUP, 1);
	CHECK(!imsc_dials(f.b, f.len, "2"));
	/* a call nobody announced goes the other way, whether there is another one or not */
	begin();
	f = number_dialled("+15550100");
	decode(&f, &ev);
	ev.unexpected = 1;
	SAME(ims_session_event(&s, GEN, now, &ev), IMS_E_UNEXPECTED);
	CHECK(ims_session_due(&s, &ev) && ev.cause == 24 && s.calls[0].phase == IMS_IDLE);
	clean(due(OUT_REPLY));
}

/* what is sent says what was meant, and nothing goes out that the decoder would not let pass */
static void test_encoder(void)
{
	static const uint8_t pcscf[16] = { 0x20, 1, 0x0d, 0xb8, [15] = 9 };
	struct imsc_details d = { .number = "+15550101", .subscriber = "001010123456789", .mnc_digits = 2, .pcscf = pcscf,
		.device = "ims0", .cname = "test", .time = 0x5a5b5c5d };
	uint8_t out[IMSC_FRAME_MAX];
	struct imsc_event ev, back;
	int written = 0;

	for (size_t i = 0; i < TYPES; i++) {
		struct frame f = frame(table[i].msg, 1);

		if (table[i].msg == SETUP || table[i].msg == CHANGE)
			continue;
		SAME(decode(&f, &ev), IMS_OK);
		CHECK(!imsc_encode(&ev, &d, out) == (table[i].to_modem && ev.type != IMSC_HANDOVER_CALLS && ev.type != IMSC_SIP_STATUS));
		if (imsc_encode(&ev, &d, out))
			continue;
		written++;
		put(&f, 4, 2, 0);
		CHECK(!memcmp(out, f.b, sizeof(out)));
	}
	CHECK(written == 23);

	for (int msg = SETUP; msg <= CHANGE; msg++)
		for (int v4 = 0; v4 < 2; v4++) {
			struct frame f = frame(msg, 3);

			SAME(decode(&f, &ev), IMS_OK);
			CHECK(imsc_encode(&ev, &d, out));	/* no EVS */
			ev.media.groups = msg == SETUP ? 4 : 0x37;
			ev.media.send = (struct imsc_payload){ .ptime = 20, .max_ptime = 240, .payload = 104, .codec = 2, .clock = 1,
				.octet_aligned = 1, .modes = 7, .change_period = 1, .change_capability = 2, .channels = 1 };
			ev.media.receive[0] = ev.media.send;
			ev.media.ipv6 = !v4;
			if (v4) {
				memcpy(ev.media.local, (uint8_t[16]){ 192, 0, 2, 1 }, 16);
				memcpy(ev.media.remote_rtp, (uint8_t[16]){ 192, 0, 2, 2 }, 16);
				memcpy(ev.media.remote_rtcp, (uint8_t[16]){ 192, 0, 2, 2 }, 16);
			}
			CHECK(!imsc_encode(&ev, &d, out));
			SAME(imsc_decode(IMSC_TO_MODEM, out, sizeof(out), &back), IMS_OK);
			CHECK(!memcmp(&ev, &back, sizeof(ev)) && back.locked == IMSC_LOCK_RTCP_INTERVAL);
			if (msg == SETUP) {
				CHECK(!memcmp(out + 64, "\x5d\x5c\x5b\x5a", 4) && !memcmp(out + 68 + 0x984, "ims0", 5));
				CHECK(!memcmp(out + 68 + 0x974, pcscf, v4 ? 4 : 16));
				d.device = "a-name-too-long-for-it";
				CHECK(imsc_encode(&ev, &d, out));
				d.device = "ims0";
				d.pcscf = NULL;
				CHECK(imsc_encode(&ev, &d, out));
				d.pcscf = pcscf;
			}
			back = ev;
			back.media.remote_rtp_port = 0;
			CHECK(imsc_encode(&back, &d, out));
			back = ev;
			back.media.send.modes = 1 << 9;
			CHECK(imsc_encode(&back, &d, out) && !out[0]);
			back = ev;
			back.media.default_bearer = 0;
			CHECK(imsc_encode(&back, &d, out));
			d.cname = "";
			CHECK(imsc_encode(&ev, &d, out));
			d.cname = "test";
		}
	/* a step that would stop the modem, a call id it cannot have, no IMSI, a number that is none */
	ev = (struct imsc_event){ .type = IMSC_PROGRESS, .dir = IMSC_TO_MODEM, .slot = 1, .account = 2, .call = 1, .step = 7, .voice = 3 };
	CHECK(imsc_encode(&ev, &d, out));
	ev.step = 6;
	CHECK(!imsc_encode(&ev, &d, out));
	ev.call = 8;
	CHECK(imsc_encode(&ev, &d, out));
	ev = (struct imsc_event){ .type = IMSC_CARD_DATA, .dir = IMSC_TO_MODEM, .slot = 1, .call = 255 };
	CHECK(!imsc_encode(&ev, &d, out) && imsc_encode(&ev, NULL, out));
	ev = (struct imsc_event){ .type = IMSC_INCOMING_OFFER, .dir = IMSC_TO_MODEM, .account = 2, .slot = 1, .call = 255, .sequence = 9 };
	CHECK(!imsc_encode(&ev, NULL, out));
	d.number = "sip:x@example.org";
	CHECK(imsc_encode(&ev, &d, out));
}

int main(void)
{
	static const struct { const char *name; void (*run)(void); } tests[] = {
		{ "frames", test_frames }, { "call ids", test_call_ids }, { "replies", test_replies }, { "progress", test_progress },
		{ "filter", test_filter }, { "profile", test_profile }, { "media", test_media }, { "calls", test_calls }, { "reuse", test_reuse },
		{ "two calls", test_two },
		 { "versions", test_versions }, { "outgoing", test_outgoing }, { "not taken", test_not_taken },
		{ "incoming", test_incoming }, { "cancel", test_cancel }, { "time", test_time }, { "reset", test_reset },
		{ "changes", test_changes }, { "handover", test_handover }, { "rtp", test_rtp }, { "sound", test_sound },
		{ "registration", test_registration }, { "answers", test_answers }, { "numbers", test_numbers }, { "end", test_end },
		{ "encoder", test_encoder }, { "emergency", test_emergency }, { "note", test_note },
		{ "random", test_random }, { "restart", test_restart }, { "noise", test_noise },
	};
	size_t n = sizeof(tests) / sizeof(tests[0]);

	for (size_t i = 0; i < n; i++) {
		test = tests[i].name;
		tests[i].run();
	}
	printf("%zu tests, %d checks, %d failures\n", n, checks, failures);
	return failures != 0;
}

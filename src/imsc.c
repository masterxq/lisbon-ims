/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "imsc.h"

#include <string.h>

#define BODY	0x40
#define P_SIZE	0x9d0
#define M	0x20		/* media parameters in the media block */

static const struct {
	uint32_t type;
	enum imsc_dir dir;
	uint16_t size;
} messages[] = {
	{ IMSC_VERSIONS,	IMSC_FROM_MODEM, 0xd0 },
	{ IMSC_OPEN,		IMSC_TO_MODEM,	 0x4 },
	{ IMSC_HOST_STATE,	IMSC_TO_MODEM,	 0x4 },
	{ IMSC_CARD_QUERY,	IMSC_FROM_MODEM, 0x4 },
	{ IMSC_CARD,		IMSC_TO_MODEM,	 0x5 },
	{ IMSC_CARD_READ,	IMSC_FROM_MODEM, 0x4 },
	{ IMSC_CARD_DATA,	IMSC_TO_MODEM,	 0x108 },
	{ IMSC_PROFILE,		IMSC_FROM_MODEM, 0xae0 },
	{ IMSC_DEREGISTER,	IMSC_FROM_MODEM, 0x78 },
	{ IMSC_REGISTER,	IMSC_FROM_MODEM, 0x7c },
	{ IMSC_REGISTRATION,	IMSC_TO_MODEM,	 0x20 },
	{ IMSC_PROGRESS,	IMSC_TO_MODEM,	 0x228 },
	{ IMSC_SIP_STATUS,	IMSC_TO_MODEM,	 0x90 },
	{ IMSC_SPEECH,		IMSC_TO_MODEM,	 0xc },
	{ IMSC_OUTGOING,	IMSC_FROM_MODEM, 0x188 },
	{ IMSC_OUTGOING_REPLY,	IMSC_TO_MODEM,	 0x128 },
	{ IMSC_INCOMING_CANCEL,	IMSC_TO_MODEM,	 0xc },
	{ IMSC_INCOMING_OFFER,	IMSC_TO_MODEM,	 0x108 },
	{ IMSC_INCOMING_REPLY,	IMSC_FROM_MODEM, 0x88 },
	{ IMSC_INCOMING_RING,	IMSC_TO_MODEM,	 0x208 },
	{ IMSC_DROPPED,		IMSC_FROM_MODEM, 0x80 },
	{ IMSC_ANSWER,		IMSC_FROM_MODEM, 0x80 },
	{ IMSC_ANSWER_REPLY,	IMSC_TO_MODEM,	 0x10 },
	{ IMSC_HANGUP,		IMSC_FROM_MODEM, 0x80 },
	{ IMSC_HANGUP_REPLY,	IMSC_TO_MODEM,	 0x10 },
	{ IMSC_HANDOVER,	IMSC_FROM_MODEM, 0x8 },
	{ IMSC_HANDOVER_CALLS,	IMSC_TO_MODEM,	 0x2dc },
	{ IMSC_MEDIA_SETUP,	IMSC_TO_MODEM,	 4 + P_SIZE },
	{ IMSC_MEDIA_CHANGE,	IMSC_TO_MODEM,	 P_SIZE },
	{ IMSC_MEDIA_END,	IMSC_TO_MODEM,	 P_SIZE },
	{ IMSC_CALLS_SWITCH,	IMSC_FROM_MODEM, 0x7c },
	{ IMSC_CALLS_SWITCH_REPLY, IMSC_TO_MODEM, 0x10 },
	{ IMSC_END_WAITING,	IMSC_FROM_MODEM, 0x7c },
	{ IMSC_END_WAITING_REPLY, IMSC_TO_MODEM, 0x10 },
	{ IMSC_END_ACTIVE,	IMSC_FROM_MODEM, 0x7c },
	{ IMSC_END_ACTIVE_REPLY, IMSC_TO_MODEM,	 0x10 },
	{ IMSC_END_ALL,		IMSC_FROM_MODEM, 0x7c },
	{ IMSC_END_ALL_REPLY,	IMSC_TO_MODEM,	 0x10 },
	{ IMSC_ATH,		IMSC_FROM_MODEM, 0x7c },
	{ IMSC_ATH_REPLY,	IMSC_TO_MODEM,	 0x10 },
	{ IMSC_RTP_MISSING,	IMSC_FROM_MODEM, 0x80 },
	{ IMSC_RTP_ARRIVED,	IMSC_FROM_MODEM, 0x80 },
	{ IMSC_USSD,		IMSC_FROM_MODEM, 0x498 },
	{ IMSC_USSD_REPLY,	IMSC_TO_MODEM,	 0xc },
	{ IMSC_FILTER_START,	IMSC_TO_MODEM,	 0x8 },
	{ IMSC_FILTER_STOP,	IMSC_TO_MODEM,	 0x8 },
	{ IMSC_CONFLICT,	IMSC_FROM_MODEM, 0x80 },
	{ IMSC_CONFLICT_REPLY,	IMSC_TO_MODEM,	 0x10 },
};

/* Ranges in which anything but 0 is locked. type 0: media block of a setup or change. */
static const struct {
	uint32_t type;
	uint16_t at, len;
	uint32_t lock;
} locked[] = {
	/* 0x08 only says whether settings were kept since the last start of the modem; the build text at 0x10 is left alone */
	{ IMSC_VERSIONS,	0x00c, 0x004, IMSC_LOCK_VERSIONS },
	{ IMSC_VERSIONS,	0x050, 0x080, IMSC_LOCK_VERSIONS },
	{ IMSC_REGISTRATION,	0x002, 0x002, IMSC_LOCK_REGISTRATION },
	{ IMSC_REGISTRATION,	0x008, 0x004, IMSC_LOCK_REGISTRATION },
	{ IMSC_REGISTRATION,	0x00d, 0x002, IMSC_LOCK_REGISTRATION },
	{ IMSC_REGISTRATION,	0x014, 0x00c, IMSC_LOCK_REGISTRATION },
	{ IMSC_PROGRESS,	0x224, 0x002, IMSC_LOCK_PROGRESS },
	{ IMSC_PROGRESS,	0x226, 0x001, IMSC_LOCK_RTP_WATCH },
	{ IMSC_PROGRESS,	0x227, 0x001, IMSC_LOCK_PROGRESS },
	{ IMSC_OUTGOING,	0x088, 0x001, IMSC_LOCK_CALL },
	{ IMSC_OUTGOING,	0x08a, 0x002, IMSC_LOCK_CALL },
	{ IMSC_OUTGOING,	0x100, 0x004, IMSC_LOCK_CALL },
	{ IMSC_OUTGOING,	0x184, 0x004, IMSC_LOCK_CALL },
	{ IMSC_OUTGOING_REPLY,	0x00e, 0x00a, IMSC_LOCK_CALL },
	{ IMSC_OUTGOING_REPLY,	0x098, 0x008, IMSC_LOCK_CALL },
	{ IMSC_OUTGOING_REPLY,	0x0a4, 0x084, IMSC_LOCK_CALL },
	{ IMSC_INCOMING_OFFER,	0x005, 0x001, IMSC_LOCK_CALL },
	{ IMSC_INCOMING_OFFER,	0x007, 0x001, IMSC_LOCK_CALL },
	{ IMSC_INCOMING_REPLY,	0x084, 0x004, IMSC_LOCK_CALL },
	{ IMSC_FILTER_START,	0x001, 0x003, IMSC_LOCK_FILTER },
	{ IMSC_FILTER_STOP,	0x001, 0x003, IMSC_LOCK_FILTER },
	{ 0, 0x010,	0x004, IMSC_LOCK_VIDEO },
	{ 0, 0x016,	0x002, IMSC_LOCK_VIDEO },
	{ 0, M + 0x044, 0x034, IMSC_LOCK_VIDEO },
	{ 0, M + 0x07a, 0x002, IMSC_LOCK_VIDEO },
	{ 0, M + 0x084, 0x004, IMSC_LOCK_VIDEO },
	{ 0, M + 0x08c, 0x004, IMSC_LOCK_VIDEO },
	{ 0, M + 0x096, 0x006, IMSC_LOCK_RESERVED },		/* parameters of further codecs, ECN */
	{ 0, M + 0x0be, 0x006, IMSC_LOCK_RTCP },
	{ 0, M + 0x0c4, 0x004, IMSC_LOCK_NETWORK },
	{ 0, M + 0x0c8, 0x060, IMSC_LOCK_RTCP },
	{ 0, M + 0x174, 0x00c, IMSC_LOCK_RTCP },
	{ 0, M + 0x180, 0x03c, IMSC_LOCK_TEXT },
	{ 0, M + 0x1bc, 0x004, IMSC_LOCK_RESERVED },
	{ 0, M + 0x1c0, 0x010, IMSC_LOCK_TEXT },
	{ 0, M + 0x4b4, 0x49c, IMSC_LOCK_RESERVED },
	{ 0, 0x998,	0x006, IMSC_LOCK_TEXT },
	{ 0, 0x99e,	0x032, IMSC_LOCK_BIT_RATES },
};

static uint16_t u16(const uint8_t *p)
{
	return p[0] | p[1] << 8;
}

static uint32_t u32(const uint8_t *p)
{
	return u16(p) | (uint32_t)u16(p + 2) << 16;
}

static int zero(const uint8_t *p, size_t len)
{
	while (len--)
		if (*p++)
			return 0;
	return 1;
}

/* 1 = a text that ends inside its field; it is not looked at any further */
static int text(const uint8_t *p, size_t len)
{
	return memchr(p, 0, len) != NULL;
}

static void find_locked(struct imsc_event *ev, uint32_t type, const uint8_t *p)
{
	for (size_t i = 0; i < sizeof(locked) / sizeof(locked[0]); i++)
		if (locked[i].type == type && !zero(p + locked[i].at, locked[i].len))
			ev->locked |= locked[i].lock;
}

static enum ims_error call_id(struct imsc_event *ev, uint32_t id)
{
	if (!id || id >= IMSC_CALLS)
		return IMS_E_CALL_ID;
	ev->call = id;
	return IMS_OK;
}

static enum ims_error result(struct imsc_event *ev, uint32_t value)
{
	if (value > 1)
		return IMS_E_VALUE;
	ev->failed = value;
	return IMS_OK;
}

/* an address with its port: present, IPv4 with nothing behind it */
static int address(const uint8_t *p, int ipv6, unsigned int port, uint8_t out[16])
{
	size_t len = ipv6 ? 16 : 4;

	memcpy(out, p, 16);
	return port && !zero(p, len) && zero(p + len, 16 - len);
}

static int codec_known(uint8_t codec)
{
	return codec == IMSC_AMR || codec == IMSC_AMR_WB || codec == IMSC_PCMA || codec == IMSC_PCMU || codec == IMSC_EVS;
}

/* 14 frames of 20 ms in one packet stop the modem */
static enum ims_error packet_time(struct imsc_event *ev, struct imsc_payload *out, const uint8_t *time, const uint8_t *max)
{
	out->ptime = u32(time);
	out->max_ptime = u32(max);
	if (out->ptime % 20 || out->ptime >= 280)
		return IMS_E_FATAL;
	if (out->max_ptime && out->max_ptime < out->ptime)
		return IMS_E_VALUE;
	if (!out->ptime || out->ptime > 240 || !out->max_ptime || out->max_ptime > 240)
		ev->locked |= IMSC_LOCK_PTIME;
	return IMS_OK;
}

static enum ims_error amr(struct imsc_event *ev, struct imsc_payload *out, const uint8_t *a)
{
	int i;

	for (i = 0; i < 16 && a[i] != 0xff; i++) {
		if (a[i] > (out->codec == IMSC_AMR ? 7 : 8))
			return IMS_E_VALUE;
		out->modes |= 1u << a[i];
	}
	if (i == 16 || a[0x10] > 1)
		return IMS_E_VALUE;
	out->octet_aligned = a[0x10];
	out->change_period = a[0x11];
	out->change_capability = a[0x12];
	out->channels = a[0x17];
	if (!a[0x11] || a[0x11] > a[0x12] || a[0x12] > 2 || a[0x17] > 1 || !zero(a + 0x13, 4) || !zero(a + 0x18, 2))
		ev->locked |= IMSC_LOCK_AMR;
	return IMS_OK;
}

/* places of the EVS parameters: in M from 0x15c, in an entry of the list from 0x3c */
struct evs_places {
	uint8_t bit_rate, bandwidth, channels, aware, requests;
};
static const struct evs_places evs_main = { 0x08, 0x0e, 0x14, 0x16, 0x17 };
static const struct evs_places evs_entry = { 0x08, 0x0e, 0x05, 0x17, 0x18 };

static int range(const uint8_t *p, uint8_t most, int may_be_open, uint8_t out[2])
{
	out[0] = p[0];
	out[1] = p[1];
	return (p[0] <= p[1] && p[1] <= most) || (may_be_open && p[0] == 15 && p[1] == 15);
}

static void evs(struct imsc_event *ev, struct imsc_payload *out, const uint8_t *e, const struct evs_places *at)
{
	int ok = e[0] == 1 && !e[1] && !e[2] && e[3] == 1 && e[4] == 1 && e[at->channels] == 1 && e[at->channels + 1] == 1 &&
		 (!e[at->aware] || e[at->aware] == 2) && !e[at->requests];

	for (int i = 0; i < 3; i++) {
		ok &= range(e + at->bit_rate + 2 * i, 6, !i, out->bit_rate[i]);
		ok &= range(e + at->bandwidth + 2 * i, 2, !i, out->bandwidth[i]);
	}
	out->channel_aware = e[at->aware];
	if (!ok)
		ev->locked |= IMSC_LOCK_EVS;
}

static enum ims_error payload(struct imsc_payload *out, uint8_t type, uint8_t codec, uint8_t clock)
{
	if (type > 127 || clock > 2)
		return IMS_E_VALUE;
	out->payload = type;
	out->codec = codec;
	out->clock = clock;
	return IMS_OK;
}

static enum ims_error receive(struct imsc_event *ev, struct imsc_payload *out, const uint8_t *c)
{
	const struct imsc_media *med = &ev->media;
	int is_amr = c[1] == IMSC_AMR || c[1] == IMSC_AMR_WB, is_evs = c[1] == IMSC_EVS;
	enum ims_error e;

	if (!codec_known(c[1]) && c[1] != IMSC_TELEPHONE_EVENT)
		return IMS_E_FATAL;
	e = payload(out, c[0], c[1], c[2]);
	if (e)
		return e;
	if (c[1] == IMSC_TELEPHONE_EVENT ? !med->dtmf : c[1] != med->send.codec)
		ev->locked |= IMSC_LOCK_CODEC_LIST;
	/* the parameters of the other codec stay 0, those without a known default as well */
	if (!zero(c + 3, 5) || (!is_amr && !zero(c + 0x10, 0x1c)) || !zero(c + 0x2a, 2) || (!is_evs && !zero(c + 0x2c, 0x2c)) ||
	    (is_evs && (!zero(c + 0x2c, 16) || !zero(c + 0x43, 1) || !zero(c + 0x50, 3) || !zero(c + 0x55, 3))) ||
	    !zero(c + 0x58, 4))
		ev->locked |= IMSC_LOCK_CODEC_LIST;
	if (c[1] != IMSC_TELEPHONE_EVENT || !zero(c + 8, 8)) {
		e = packet_time(ev, out, c + 8, c + 0x0c);
		if (e)
			return e;
	}
	if (is_evs)
		evs(ev, out, c + 0x3c, &evs_entry);
	return is_amr ? amr(ev, out, c + 0x10) : IMS_OK;
}

static enum ims_error media(struct imsc_event *ev, const uint8_t *p)
{
	struct imsc_media *med = &ev->media;
	const uint8_t *m = p + M, *c;
	uint32_t bearer = u32(p + 0x0c), standard = u32(p + 0x1c), text_session = u32(p + 0x994);
	enum ims_error e;

	med->groups = u32(p + 0x18);
	if (med->groups & (IMSC_GROUP_VIDEO | IMSC_GROUP_TEXT) ||
	    u32(p + 0x08) || (text_session && text_session != UINT32_MAX))
		return IMS_E_UNSUPPORTED;
	if (med->groups > 0xff || !(med->groups & IMSC_GROUP_VOICE) || u16(p + 0x14) > 1)
		return IMS_E_VALUE;
	if (ev->type == IMSC_MEDIA_SETUP && med->groups != IMSC_GROUP_VOICE)
		return IMS_E_VALUE;

	/* the modem takes these from every change, whatever groups it names */
	med->voice_session = (int32_t)u32(p + 0x04);
	med->wlan = u16(p + 0x14);
	if (med->voice_session < 1 || !(bearer ? bearer >= 5 && bearer <= 15 : med->wlan) ||
	    !(standard ? standard >= 5 && standard <= 15 : med->wlan))
		return IMS_E_VALUE;
	med->voice_bearer = bearer;
	med->default_bearer = standard;

	/* two numberings for the address family; the modem uses the second one only from a setup */
	med->ipv6 = m[0x78];
	if (med->ipv6 > 1)
		return IMS_E_VALUE;
	if (ev->type == IMSC_MEDIA_SETUP) {
		uint8_t pcscf[16];

		if (u32(p + 0x970) != med->ipv6 + 1u || !address(p + 0x974, med->ipv6, 1, pcscf) ||
		    !p[0x984] || !text(p + 0x984, 16))
			return IMS_E_VALUE;
	}
	med->remote_rtp_port = u16(m + 0x1c);
	med->remote_rtcp_port = u16(m + 0x1e);
	med->local_rtcp_port = u16(m + 0x20);
	med->local_rtp_port = u16(m + 0x22);
	if (!address(m, med->ipv6, med->local_rtp_port, med->local) ||
	    !address(m + 0x24, med->ipv6, med->remote_rtp_port, med->remote_rtp) ||
	    !address(m + 0x34, med->ipv6, med->remote_rtcp_port, med->remote_rtcp))
		return IMS_E_VALUE;
	/* one port for both here only if the other side has one for both as well */
	if (med->local_rtcp_port != med->local_rtp_port + (med->remote_rtcp_port != med->remote_rtp_port))
		return IMS_E_VALUE;
	med->direction = m[0x79];
	if (med->direction > (IMSC_SEND | IMSC_RECEIVE))
		return IMS_E_VALUE;

	for (int i = 0; i < 3; i++)
		med->bandwidth[i] = u32(m + 0x10 + 4 * i);
	med->rtcp_interval = u32(m + 0x7c);
	med->dscp = u32(m + 0x80);
	med->priority = u32(m + 0x88);
	if (med->dscp > 63)
		return IMS_E_VALUE;
	if (med->rtcp_interval)		/* 0 only takes away the lower limit */
		ev->locked |= IMSC_LOCK_RTCP_INTERVAL;
	if (med->dscp != 40 || med->priority != 5)
		ev->locked |= IMSC_LOCK_QOS;
	/* the modem looks for the end of the CNAME without a limit */
	if (!text(m + 0x128, 52))
		return IMS_E_VALUE;
	if (!m[0x128])
		ev->locked |= IMSC_LOCK_RTCP;

	if (!codec_known(m[0x90]))
		return IMS_E_FATAL;
	e = payload(&med->send, m[0x91], m[0x90], m[0x92]);
	if (!e)
		e = packet_time(ev, &med->send, m + 0x9c, m + 0xa0);
	if (e)
		return e;
	if (med->send.codec == IMSC_AMR || med->send.codec == IMSC_AMR_WB) {
		e = amr(ev, &med->send, m + 0xa4);
		if (e)
			return e;
	} else if ((!zero(m + 0xa4, 16) && m[0xa4] != 0xff) || !zero(m + 0xb4, 10)) {
		ev->locked |= IMSC_LOCK_AMR;
	}
	if (med->send.codec == IMSC_EVS)
		evs(ev, &med->send, m + 0x15c, &evs_main);
	else if (!zero(m + 0x15c, 0x18))
		ev->locked |= IMSC_LOCK_EVS;
	if (!zero(m + 0x161, 3))
		ev->locked |= IMSC_LOCK_EVS;
	med->dtmf = m[0x93];
	if (med->dtmf > 1)
		return IMS_E_VALUE;
	if (med->dtmf) {
		med->dtmf_payload = m[0x94];
		med->dtmf_clock = m[0x95];
		if (med->dtmf_payload > 127 || med->dtmf_payload == med->send.payload || med->dtmf_clock > 2)
			return IMS_E_VALUE;
	}

	med->receive_count = u32(m + 0x1d0);
	if (med->receive_count > 8)
		return IMS_E_VALUE;
	for (uint32_t i = 0; i < med->receive_count; i++) {
		c = m + 0x1d4 + 92 * i;
		e = receive(ev, &med->receive[i], c);
		if (e)
			return e;
	}
	/* entries behind the count */
	if (!zero(m + 0x1d4 + 92 * med->receive_count, 92 * (8 - med->receive_count)))
		ev->locked |= IMSC_LOCK_CODEC_LIST;
	find_locked(ev, 0, p);
	return IMS_OK;
}

static void cause(struct imsc_event *ev, uint32_t value)
{
	ev->cause = value;
	if (ev->dir == IMSC_FROM_MODEM ? value <= 40 : value == 0 || value == 5 || value == 6 || value == 11 || value == 13 ||
	    value == 15 || value == 17 || value == 25 ||
	    (value == IMSC_CAUSE_OTHER_WAY && ev->type == IMSC_OUTGOING_REPLY && ev->failed))
		return;
	ev->locked |= IMSC_LOCK_CAUSE;
}

static enum ims_error progress(struct imsc_event *ev, const uint8_t *b)
{
	uint32_t tone = u32(b + 0x08), holder = u32(b + 0x218), voice = u32(b + 0x21c);
	int ok;

	ev->step = u32(b + 0x214);
	ev->mode = u32(b + 0x210);
	switch (ev->step) {
	case 0:
	case 6:
	case IMSC_STEP_ALERTING:
	case IMSC_STEP_HELD:
	case IMSC_STEP_ACTIVE:
	case IMSC_STEP_ENDED:
		break;
	default:
		return IMS_E_FATAL;
	}
	if (holder > (ev->step == IMSC_STEP_ACTIVE ? 2 : 1))
		return IMS_E_FATAL;
	ev->q850 = u32(b + 0x220);
	if (tone > 1 || voice > 3 || ev->q850 > 127 || !text(b + 0x0c, 512))
		return IMS_E_VALUE;
	ev->network_tone = tone;
	ev->holder = holder;
	ev->voice = voice;
	cause(ev, u32(b + 0x20c));
	/* always both ways, whatever was negotiated; that is the matter of the media block */
	ok = voice == (IMSC_SEND | IMSC_RECEIVE);
	if (ev->step == IMSC_STEP_ALERTING)
		ok |= voice == (tone ? IMSC_RECEIVE : 0);
	if (!ok)
		ev->locked |= IMSC_LOCK_VOICE_DIR;
	return call_id(ev, u32(b + 0x04));
}

static enum ims_error body(struct imsc_event *ev, const uint8_t *b)
{
	enum ims_error e;
	uint32_t v;

	find_locked(ev, ev->type, b);
	switch (ev->type) {
	case IMSC_VERSIONS:
		ev->versions[1] = u32(b + 4);
		/* fall through */
	case IMSC_OPEN:
		ev->versions[0] = u32(b);
		return IMS_OK;
	case IMSC_HOST_STATE:
		v = u32(b);
		ev->on = v == 1;
		return v > 1 ? IMS_E_VALUE : IMS_OK;
	case IMSC_FILTER_START:
	case IMSC_FILTER_STOP:
		v = u32(b + 4);
		if (b[0] > 4)
			return IMS_E_FATAL;
		if (v < 5 || v > 15)
			return IMS_E_VALUE;
		if (b[0] != 2)
			ev->locked |= IMSC_LOCK_FILTER;
		ev->bearer = v;
		return IMS_OK;
	case IMSC_CARD_QUERY:
		return IMS_OK;
	case IMSC_CARD:
		return b[0] == 1 && b[1] == 3 && !b[2] ? IMS_OK : IMS_E_VALUE;
	case IMSC_CARD_READ:
		ev->item = b[0];
		return b[0] > 3 ? IMS_E_VALUE : IMS_OK;
	case IMSC_CARD_DATA:
		ev->item = b[1];
		ev->failed = !b[0];
		if (b[0] > 1)
			return IMS_E_VALUE;
		if (b[1] > 3)
			return IMS_E_FATAL;
		if (ev->failed)
			return zero(b + 2, 0x106) ? IMS_OK : IMS_E_VALUE;
		if (b[1] || b[2] != 1 || b[3] < 2 || b[3] > 3 || b[4] < 6 || b[4] > 15)
			return IMS_E_VALUE;
		for (v = 0; v < b[4]; v++)
			if (b[8 + v] < '0' || b[8 + v] > '9')
				return IMS_E_VALUE;
		return zero(b + 8 + b[4], 0x100 - b[4]) ? IMS_OK : IMS_E_VALUE;
	case IMSC_REGISTER:
		ev->account = b[0];
		ev->access = b[1];
		return IMS_OK;
	case IMSC_DEREGISTER:
		ev->account = b[0];
		ev->reason = b[1];
		ev->cause = b[2];
		return IMS_OK;
	case IMSC_REGISTRATION:
		ev->account = b[0];
		ev->registration = b[1];
		ev->access = b[0x0c];
		if (b[1] > 3)
			return IMS_E_VALUE;
		if (b[1] ? b[1] > 2 || u32(b + 4) != (b[1] == 2 ? 200 : 0) || b[0x0c] < IMSC_ACCESS_LTE_FDD || b[0x0c] > IMSC_ACCESS_WLAN || b[0x0f] != 1 ||
			   u32(b + 0x10) != 1 :
			   !zero(b + 2, 0x1e))
			ev->locked |= IMSC_LOCK_REGISTRATION;
		return IMS_OK;
	case IMSC_PROFILE:	/* identities all around: nothing but these */
		ev->account = b[0];
		ev->profile.rtcp_interval = u32(b + 0x8cc);
		ev->profile.dscp = u32(b + 0x8d8);
		ev->profile.priority = u32(b + 0x8dc);
		ev->profile.max_ptime = b[0x91e];
		ev->profile.ptime = b[0x91f];
		return ev->profile.dscp > 63 ? IMS_E_VALUE : IMS_OK;
	case IMSC_MEDIA_SETUP:
	case IMSC_MEDIA_CHANGE:
	case IMSC_MEDIA_END:
		if (ev->type == IMSC_MEDIA_SETUP)
			b += 4;
		e = call_id(ev, u32(b));
		if (e || ev->type == IMSC_MEDIA_END)
			return e;
		return media(ev, b);
	case IMSC_USSD:
		ev->account = (int32_t)u32(b);
		ev->source = u16(b + 0x494);
		ev->toolkit = b[0x496];
		return IMS_OK;
	case IMSC_USSD_REPLY:
		ev->account = (int32_t)u32(b);
		ev->failed = 1;
		ev->source = u16(b + 8);
		ev->toolkit = b[0x0a];
		return u32(b + 4) == 1 ? IMS_OK : IMS_E_VALUE;
	case IMSC_CALLS_SWITCH:
	case IMSC_END_WAITING:
	case IMSC_END_ACTIVE:
	case IMSC_END_ALL:
	case IMSC_ATH:
		ev->account = (int32_t)u32(b);
		return IMS_OK;
	case IMSC_CALLS_SWITCH_REPLY:
	case IMSC_END_WAITING_REPLY:
	case IMSC_END_ACTIVE_REPLY:
	case IMSC_END_ALL_REPLY:
	case IMSC_ATH_REPLY:
		ev->account = (int32_t)u32(b);
		if (u32(b + 4))
			return IMS_E_VALUE;
		cause(ev, u32(b + 0x0c));
		return result(ev, u32(b + 8));
	case IMSC_CONFLICT:		/* whatever it says, it has to be answered */
	case IMSC_CONFLICT_REPLY:
		ev->account = (int32_t)u32(b);
		v = u32(b + 4);
		ev->call = v && v < IMSC_CALLS ? v : IMSC_NO_CALL;
		return IMS_OK;
	case IMSC_OUTGOING:
		ev->account = (int32_t)u32(b + 0x80);
		ev->mode = b[0x89];
		return call_id(ev, u32(b + 0x84));
	default:
		break;
	}

	ev->account = (int32_t)u32(b);
	switch (ev->type) {
	case IMSC_PROGRESS:
		return progress(ev, b);
	case IMSC_SIP_STATUS:
		ev->mode = b[0x08];
		ev->locked |= IMSC_LOCK_PROGRESS;	/* kinds and methods are not confirmed, 0 included */
		ev->sip_status = u16(b + 0x0c);
		if (!text(b + 0x10, 128) || (ev->sip_status && (ev->sip_status < 100 || ev->sip_status > 699)))
			return IMS_E_VALUE;
		break;
	case IMSC_SPEECH:
		v = u32(b + 0x08);
		if (v > 1)
			return IMS_E_VALUE;
		ev->on = v;
		break;
	case IMSC_OUTGOING_REPLY:
		ev->mode = b[0x0d];
		ev->q850 = u32(b + 0xa0);
		if (ev->q850 > 127 || !text(b + 0x18, 128))
			return IMS_E_VALUE;
		e = result(ev, b[0x0c]);
		if (e)
			return e;
		cause(ev, u32(b + 0x08));
		break;
	case IMSC_INCOMING_CANCEL:
		ev->sequence = u32(b + 0x04);
		ev->cause = u32(b + 0x08);
		if (ev->cause != IMSC_CAUSE_NORMAL && ev->cause != IMSC_CAUSE_LOST && ev->cause != IMSC_CAUSE_TIMEOUT)
			ev->locked |= IMSC_LOCK_CAUSE;
		return ev->sequence > 0xff ? IMS_E_VALUE : IMS_OK;
	case IMSC_INCOMING_OFFER:
		ev->sequence = b[0x04];
		ev->mode = b[0x06];
		return text(b + 0x08, 128) && text(b + 0x88, 128) ? IMS_OK : IMS_E_VALUE;
	case IMSC_INCOMING_REPLY:
		ev->sequence = b[0x08];
		ev->mode = b[0x09];
		e = result(ev, u16(b + 0x0a));
		if (e)
			return e;
		v = u32(b + 0x0c);
		if (ev->failed) {	/* the call id means nothing then */
			if (v >= 400 && v <= 642)
				ev->sip_status = v;
			else if (v == 1001)
				ev->sip_status = 488;
			return IMS_OK;
		}
		if (v)
			ev->locked |= IMSC_LOCK_RESPONSE;
		break;
	case IMSC_INCOMING_RING:
		if (!text(b + 0x08, 512))
			return IMS_E_VALUE;
		break;
	case IMSC_ANSWER_REPLY:
	case IMSC_HANGUP_REPLY:
		cause(ev, u32(b + 0x0c));
		e = result(ev, u32(b + 0x08));
		if (e)
			return e;
		break;
	case IMSC_HANDOVER:
		v = u32(b + 0x04);
		if (v > IMSC_HANDOVER_UNKNOWN)
			return IMS_E_VALUE;
		ev->handover = v;
		return IMS_OK;
	case IMSC_HANDOVER_CALLS:	/* holds numbers; nothing of it is read before its use is confirmed */
		ev->account = (int32_t)u32(b + 0x58);
		ev->locked |= IMSC_LOCK_HANDOVER;
		return IMS_OK;
	default:			/* dropped, answer, hangup, RTP */
		cause(ev, u32(b + 0x7c));
		if (ev->type == IMSC_ANSWER && u32(b + 0x04) == IMSC_NO_CALL)
			return IMS_OK;
		break;
	}
	return call_id(ev, u32(b + 0x04));
}

enum ims_error imsc_decode(enum imsc_dir dir, const void *frame, size_t len, struct imsc_event *ev)
{
	const uint8_t *f = frame;
	size_t i, n = sizeof(messages) / sizeof(messages[0]);
	enum ims_error e;
	uint32_t slot;

	memset(ev, 0, sizeof(*ev));
	if (len < IMSC_FRAME_MIN || len > IMSC_FRAME_MAX)
		return IMS_E_LENGTH;
	slot = u32(f + 0x08);
	if (slot > 1 || u32(f + 0x14) || (dir == IMSC_TO_MODEM && f[0x06] != 2))
		return IMS_E_HEADER;
	for (i = 0; i < n && messages[i].type != u32(f); i++)
		;
	if (i == n)
		return IMS_E_OTHER;
	if (messages[i].dir != dir)
		return IMS_E_DIRECTION;
	if (u32(f + 0x10) != messages[i].size || len < BODY + (size_t)messages[i].size)
		return IMS_E_LENGTH;

	ev->type = messages[i].type;
	ev->dir = dir;
	ev->slot = slot;
	ev->call = IMSC_NO_CALL;
	if (f[0x07] || !zero(f + 0x0c, 4) || !zero(f + 0x18, 40))
		ev->locked |= IMSC_LOCK_HEADER;
	e = body(ev, f + BODY);
	if (e)
		memset(ev, 0, sizeof(*ev));
	return e;
}

const char *ims_error_name(enum ims_error e)
{
	static const char *const names[IMS_ERRORS] = {
		[IMS_OK] = "ok",
		[IMS_E_LENGTH] = "length",
		[IMS_E_HEADER] = "header",
		[IMS_E_OTHER] = "other-message",
		[IMS_E_DIRECTION] = "direction",
		[IMS_E_CALL_ID] = "call-id",
		[IMS_E_VALUE] = "value",
		[IMS_E_FATAL] = "stops-modem",
		[IMS_E_UNSUPPORTED] = "unsupported",
		[IMS_E_GENERATION] = "old-generation",
		[IMS_E_FOREIGN] = "foreign",
		[IMS_E_NOT_READY] = "not-ready",
		[IMS_E_VERSION] = "version-mismatch",
		[IMS_E_EMERGENCY] = "emergency",
		[IMS_E_BUSY] = "busy",
		[IMS_E_UNEXPECTED] = "unexpected",
		[IMS_E_NO_CALL] = "no-call",
		[IMS_E_REUSED] = "reused",
		[IMS_E_STALE] = "stale",
		[IMS_E_DUPLICATE] = "duplicate",
		[IMS_E_ORDER] = "order",
		[IMS_E_NO_MEDIA] = "no-media",
		[IMS_E_UNMASKED] = "unmasked-change",
		[IMS_E_HANDOVER] = "handover",
		[IMS_E_LOCKED] = "locked",
	};

	return (unsigned int)e < IMS_ERRORS ? names[e] : "unknown";
}

/* ---- frames for the modem ---- */

static void put16(uint8_t *p, uint16_t v)
{
	p[0] = v;
	p[1] = v >> 8;
}

static void put32(uint8_t *p, uint32_t v)
{
	put16(p, v);
	put16(p + 2, v >> 16);
}

/* 0 if it does not fit or is no such text */
static int put_text(uint8_t *p, size_t size, const char *text)
{
	size_t len = text ? strlen(text) : 0;

	if (len >= size)
		return 0;
	for (size_t i = 0; i < len; i++)
		if (text[i] < 0x21 || text[i] > 0x7e)
			return 0;
	memcpy(p, text ? text : "", len);
	return 1;
}

static int is_number(const char *n)
{
	n += *n == '+';
	return *n && !n[strspn(n, "0123456789")];
}

static void put_amr(uint8_t *a, const struct imsc_payload *pl)
{
	int n = 0;

	for (int mode = 0; mode < 9; mode++)
		if (pl->modes >> mode & 1)
			a[n++] = mode;
	memset(a + n, 0xff, 16 - n);
	a[0x10] = pl->octet_aligned;
	a[0x11] = pl->change_period;
	a[0x12] = pl->change_capability;
	a[0x17] = pl->channels;
}

static int put_media(uint8_t *p, const struct imsc_event *ev, const struct imsc_details *d)
{
	const struct imsc_media *med = &ev->media;
	uint8_t *m = p + M, *c;
	int setup = ev->type == IMSC_MEDIA_SETUP;

	if (!d->cname || !*d->cname || (setup && (!d->pcscf || !d->device || !*d->device)))
		return 0;
	if ((med->send.codec != IMSC_AMR && med->send.codec != IMSC_AMR_WB) || med->receive_count > 8)
		return 0;
	put32(p, ev->call);
	put32(p + 0x04, med->voice_session);
	put32(p + 0x0c, med->voice_bearer);
	put16(p + 0x14, med->wlan);
	put32(p + 0x18, med->groups);
	put32(p + 0x1c, med->default_bearer);
	if (setup) {
		put32(p + 0x970, med->ipv6 + 1u);
		memcpy(p + 0x974, d->pcscf, med->ipv6 ? 16 : 4);
		if (!put_text(p + 0x984, 16, d->device))
			return 0;
	}
	memcpy(m, med->local, 16);
	for (int i = 0; i < 3; i++)
		put32(m + 0x10 + 4 * i, med->bandwidth[i]);
	put16(m + 0x1c, med->remote_rtp_port);
	put16(m + 0x1e, med->remote_rtcp_port);
	put16(m + 0x20, med->local_rtcp_port);
	put16(m + 0x22, med->local_rtp_port);
	memcpy(m + 0x24, med->remote_rtp, 16);
	memcpy(m + 0x34, med->remote_rtcp, 16);
	m[0x78] = med->ipv6;
	m[0x79] = med->direction;
	put32(m + 0x7c, med->rtcp_interval);
	put32(m + 0x80, med->dscp);
	put32(m + 0x88, med->priority);
	m[0x90] = med->send.codec;
	m[0x91] = med->send.payload;
	m[0x92] = med->send.clock;
	m[0x93] = med->dtmf;
	m[0x94] = med->dtmf_payload;
	m[0x95] = med->dtmf_clock;
	put32(m + 0x9c, med->send.ptime);
	put32(m + 0xa0, med->send.max_ptime);
	put_amr(m + 0xa4, &med->send);
	if (!put_text(m + 0x128, 52, d->cname))
		return 0;
	put32(m + 0x1d0, med->receive_count);
	for (uint32_t i = 0; i < med->receive_count; i++) {
		c = m + 0x1d4 + 92 * i;
		c[0] = med->receive[i].payload;
		c[1] = med->receive[i].codec;
		c[2] = med->receive[i].clock;
		put32(c + 0x08, med->receive[i].ptime);
		put32(c + 0x0c, med->receive[i].max_ptime);
		if (c[1] != IMSC_TELEPHONE_EVENT)
			put_amr(c + 0x10, &med->receive[i]);
	}
	return 1;
}

static int put_body(uint8_t *b, const struct imsc_event *ev, const struct imsc_details *d)
{
	size_t len;

	switch (ev->type) {
	case IMSC_OPEN:
		put32(b, ev->versions[0]);
		return 1;
	case IMSC_HOST_STATE:
		put32(b, ev->on);
		return 1;
	case IMSC_CARD:
		b[0] = 1;
		b[1] = 3;
		return 1;
	case IMSC_CARD_DATA:
		b[0] = !ev->failed;
		b[1] = ev->item;
		if (ev->failed)
			return 1;
		len = d->subscriber ? strlen(d->subscriber) : 0;
		if (len < 6 || len > 15)
			return 0;
		b[2] = 1;
		b[3] = d->mnc_digits;
		b[4] = len;
		memcpy(b + 8, d->subscriber, len);
		return 1;
	case IMSC_REGISTRATION:
		b[0] = ev->account;
		b[1] = ev->registration;
		if (!ev->registration)
			return 1;
		put32(b + 0x04, ev->registration == 2 ? 200 : 0);
		b[0x0c] = ev->access;
		b[0x0f] = 1;
		put32(b + 0x10, 1);
		return 1;
	case IMSC_FILTER_START:
	case IMSC_FILTER_STOP:
		b[0] = 2;
		put32(b + 4, ev->bearer);
		return 1;
	case IMSC_MEDIA_SETUP:
		put32(b, d->time);
		return put_media(b + 4, ev, d);
	case IMSC_MEDIA_CHANGE:
		return put_media(b, ev, d);
	case IMSC_MEDIA_END:
		put32(b, ev->call);
		put32(b + 0x18, IMSC_GROUP_VOICE);
		return 1;
	default:
		break;
	}
	put32(b, ev->account);
	put32(b + 4, ev->call);
	switch (ev->type) {
	case IMSC_PROGRESS:
		put32(b + 0x08, ev->network_tone);
		put32(b + 0x20c, ev->cause);
		put32(b + 0x210, ev->mode);
		put32(b + 0x214, ev->step);
		put32(b + 0x218, ev->holder);
		put32(b + 0x21c, ev->voice);
		put32(b + 0x220, ev->q850);
		return 1;
	case IMSC_SPEECH:
		put32(b + 8, ev->on);
		return 1;
	case IMSC_OUTGOING_REPLY:
		put32(b + 0x08, ev->cause);
		b[0x0c] = ev->failed;
		b[0x0d] = ev->mode;
		put32(b + 0xa0, ev->q850);
		return 1;
	case IMSC_INCOMING_CANCEL:
		put32(b + 0x04, ev->sequence);
		put32(b + 0x08, ev->cause);
		return 1;
	case IMSC_INCOMING_OFFER:
		put32(b + 0x04, 0);
		b[0x04] = ev->sequence;
		b[0x06] = ev->mode;
		return !d->number || !*d->number || (is_number(d->number) && put_text(b + 0x08, 128, d->number));
	case IMSC_INCOMING_RING:	/* without the caller's URI; the offer had the number */
		return 1;
	case IMSC_ANSWER_REPLY:
	case IMSC_HANGUP_REPLY:
		put32(b + 0x08, ev->failed);
		put32(b + 0x0c, ev->cause);
		return 1;
	case IMSC_CALLS_SWITCH_REPLY:
	case IMSC_END_WAITING_REPLY:
	case IMSC_END_ACTIVE_REPLY:
	case IMSC_END_ALL_REPLY:
	case IMSC_ATH_REPLY:
		put32(b + 0x04, 0);
		put32(b + 0x08, ev->failed);
		put32(b + 0x0c, ev->cause);
		return 1;
	case IMSC_USSD_REPLY:
		put32(b + 0x04, 1);
		put16(b + 0x08, ev->source);
		b[0x0a] = ev->toolkit;
		return 1;
	case IMSC_CONFLICT_REPLY:
		put32(b + 0x04, ev->call == IMSC_NO_CALL ? 0 : ev->call);
		return 1;
	default:
		return 0;
	}
}

int imsc_encode(const struct imsc_event *ev, const struct imsc_details *d, uint8_t frame[IMSC_FRAME_MAX])
{
	static const struct imsc_details none;
	struct imsc_event back;
	size_t i, n = sizeof(messages) / sizeof(messages[0]);

	memset(frame, 0, IMSC_FRAME_MAX);
	for (i = 0; i < n && messages[i].type != ev->type; i++)
		;
	if (i == n || messages[i].dir != IMSC_TO_MODEM || ev->dir != IMSC_TO_MODEM || ev->slot > 1)
		return -1;
	put32(frame, ev->type);
	frame[0x06] = 2;
	put32(frame + 0x08, ev->slot);
	put32(frame + 0x10, messages[i].size);
	if (put_body(frame + BODY, ev, d ? d : &none) && !imsc_decode(IMSC_TO_MODEM, frame, IMSC_FRAME_MAX, &back)) {
		back.locked = ev->locked;
		if (ev->type == IMSC_FILTER_START)
			back.call = ev->call;		/* only the caller knows for which one it is */
		if (!memcmp(&back, ev, sizeof(back)))
			return 0;
	}
	memset(frame, 0, IMSC_FRAME_MAX);
	return -1;
}

/* the next digit of a text that ends at end or with a 0; -1 behind the last one, -2 for what no number has */
static int digit(const char **p, const char *end)
{
	while (*p < end && **p) {
		char c = *(*p)++;

		if (c >= '0' && c <= '9')
			return c - '0';
		if (!strchr("+-. ()", c))
			return -2;
	}
	return -1;
}

static int same_number(const char *a, const char *a_end, const char *b, const char *b_end)
{
	int x, y, digits = 0;

	do {
		x = digit(&a, a_end);
		y = digit(&b, b_end);
		if (x == -2 || x != y)
			return 0;
		digits += x >= 0;
	} while (x >= 0);
	return digits > 0;
}

static const char *dialled(const void *frame, size_t len)
{
	const uint8_t *f = frame;

	return len >= BODY + 0x188 && u32(f) == IMSC_OUTGOING ? (const char *)f + BODY : NULL;
}

int imsc_dials(const void *frame, size_t len, const char *number)
{
	const char *n = dialled(frame, len);

	return n && number && same_number(n, n + 128, number, number + strlen(number));
}

int imsc_dials_one_of(const void *frame, size_t len, const char *numbers)
{
	const char *n = dialled(frame, len), *end;

	for (; n && numbers && *numbers; numbers = *end ? end + 1 : end) {
		end = numbers + strcspn(numbers, ",");
		if (same_number(n, n + 128, numbers, end))
			return 1;
	}
	return 0;
}

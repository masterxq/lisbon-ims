/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Frames on /dev/ccci_imsc, the channel between an IMS service on the host and the call and media control of the
 * modem. imsc_decode() checks one frame of either direction strictly and turns it into an event, imsc_encode() builds
 * the frame of an event for the modem. Neither opens the device.
 *
 * Frame, little endian; one read or write of the port is one frame:
 *   0x00 u32 message        0x04 u16 counter      0x06 u8 target (host to modem: 2)   0x07 u8 log flag
 *   0x08 u32 SIM slot, 0/1  0x0c u32 reserved     0x10 u32 body length                0x14 u32 data length: 0
 *   0x18 40 bytes, unknown  0x40 body, at most 0xd40 bytes
 * The host always writes 0xd80 bytes. The counter belongs to the transport and says nothing about a call, so the
 * event does not carry it. A data length other than 0 stops the modem.
 *
 * Call ids, 1..7, come from the modem alone: with IMSC_OUTGOING for a call dialled here, with IMSC_INCOMING_REPLY for one
 * from the network. Never derive one from a SIP dialog or a counter. The modem gives the same id to the next call as soon as
 * it has read IMSC_STEP_ENDED or a refusal. If it gives out an id that was not freed that way, it stops.
 *
 * Account: 2 * slot, + 1 for emergency calls. An emergency call may also come on the normal account and then shows only in
 * its mode. Until the host has answered IMSC_REGISTER or IMSC_OUTGOING of an emergency call, the call waits.
 *
 * Media block P of IMSC_MEDIA_*; it starts at body + 4 in IMSC_MEDIA_SETUP, which has the time of day (u32, seconds)
 * before it, and at body + 0 in the other two:
 *   0x000 i32 call         0x004 i32 voice session   0x008 i32 video session   0x00c i32 voice bearer (EBI)
 *   0x010 i32 video bearer 0x014 u16 voice access: 0 mobile network, 1 WLAN             0x016 u16 video access
 *   With voice access 1 the modem looks at no bearer: the packets go through /dev/ccci_imsa, see imsa.h.
 *   0x018 u32 groups, IMSC_GROUP_*                   0x01c u32 default bearer (EBI)
 *   0x020 M, 0x950 bytes, see below
 *   0x970 u32 1 IPv4, 2 IPv6     0x974 u8[16] P-CSCF     0x984 char[16] network interface
 *   0x994 i32 text session 0x998 i32 text bearer     0x99c u16 text access     0x99e u16 mask of bit rates
 *   0x9a0 bit rates of the voice, video and text bearer, 16 bytes each; the host leaves them and the mask 0
 * M, addresses in network order (IPv4 in the first four bytes, the rest 0), ports as little endian numbers:
 *   0x000 u8[16] local address   0x010 u32[3] bandwidth AS (kbit/s), RS, RR (bit/s); RS and RR 0: no RTCP
 *   0x01c u16 remote RTP port    0x01e u16 remote RTCP port  0x020 u16 local RTCP port  0x022 u16 local RTP port
 *   0x024 u8[16] remote RTP address                          0x034 u8[16] remote RTCP address
 *   0x044 video                  0x078 u8 0 IPv4, 1 IPv6     0x079 u8 direction, IMSC_SEND | IMSC_RECEIVE
 *   0x07a video                  0x07c u32 RTCP interval, ms 0x080 u32 DSCP, 6 bit, not shifted
 *   0x088 u32 socket priority
 *   0x090 u8 codec 0x091 u8 payload type 0x092 u8 clock      0x093 u8 DTMF events 0x094 u8 payload type 0x095 u8 clock
 *   0x09c u32 ptime 0x0a0 u32 maximal ptime 0x0a4 AMR parameters              0x0be RTCP feedback
 *   0x0c4 u32 network id, 0      0x128 char[52] CNAME        0x15c EVS parameters 0x174 RTCP XR
 *   0x180 text                   0x1d0 u32 number of codecs we receive, at most 8
 *   0x1d4 92 bytes each: u8 payload type, u8 codec, u8 clock, 0x08 u32 ptime, 0x0c u32 maximal ptime, 0x10 AMR parameters,
 *         0x2c EVS parameters; only the codec of the call and telephone events       0x4b4 reserved
 * AMR parameters: 0x00 u8[16] modes, ends with 0xff 0x10 u8 octet aligned 0x11 u8 period of mode changes 0x12 u8 their
 *   capability 0x13 u8 neighbours only 0x14 u8 CRC 0x15 u8 robust sorting 0x16 u8 interleaving 0x17 u8 channels
 *   0x18 u16 maximal redundancy
 * EVS parameters in M; the entries of the list have the same ones at other places. "Send" and "receive" as seen by the
 *   phone, ranges as lowest and highest index:
 *   0x00 u8 used 0x01 u8 AMR-WB IO switching 0x02 u8 header-full only 0x03 u8 DTX 0x04 u8 DTX in what we receive
 *   0x08 u8[2] bit rate, both ways 0x0a send 0x0c receive (0..6: 5.9..24.4 kbit/s)
 *   0x0e u8[2] bandwidth, both ways 0x10 send 0x12 receive (0 narrow, 1 wide, 2 super wide)
 *   0x14 u8 channels sent 0x15 received 0x16 u8 channel aware mode 0x17 u8 codec mode requests
 *
 * IMSC_FILTER_*: 0x00 u8 type: 2, above 4 the modem stops 0x04 u32 bearer (EBI). They name neither call nor account.
 *
 * IMSC_REGISTRATION: 0x00 u8 account 0x01 u8 state 0x04 u32 SIP status, 200 with state 2 0x0c u8 radio access
 *   0x0f u8 1: the network connection stands 0x10 u32 services: 1 voice, 4 short messages. Only voice is served here:
 *   with the other one the modem would hand over short messages nobody sends.
 *
 * IMSC_CARD, 5 bytes: 0x00 u8 1 USIM there 0x01 u8 3 no ISIM. IMSC_CARD_READ: 0x00 u8 item, 0 IMSI, 1..3 not needed. The modem
 *   asks for the next one after each answer, a refusal included, and for 3 with few networks only.
 * IMSC_CARD_DATA: 0x00 u8 1 read 0x01 u8 item 0x02 u8 number of values 0x03 u8 digits of the MNC 0x04 u8 length 0x08 the
 *   value. Without these the modem does not begin a registration.
 *
 * IMSC_NETWORK_VOICE: 0x00 i32 account 0x04 u32 1 the network offers voice over IMS (VoPS). Told after IMSC_HOST_STATE 1 and with
 *   every change.
 *
 * IMSC_REGISTER needs more than the answers of the host: IMS switched on in the modem (AT+EIMSCFG, voice over LTE and the last
 * field, which it reports as +EIMS: 1), an operator it knows or finds in its setting mncmcc_whitelist, voice over IMS in the
 * network, no roaming, no circuit switched call. The modem names none that is missing. After IMSC_REGISTRATION 0 it waits before
 * it asks again.
 *
 * IMSC_PROFILE: 0x00 u8 account, other things in the bytes behind it. It holds IMEI, subscriber identities and the phone number.
 * Only the numbers of struct imsc_profile are read; never log or store such a frame.
 */
#ifndef IMSC_H
#define IMSC_H

#include <stddef.h>
#include <stdint.h>

#define IMSC_FRAME_MIN	0x40
#define IMSC_FRAME_MAX	0xd80
#define IMSC_VERSION	121	/* version of the structures, both sides */
#define IMSC_MESSAGES	1	/* version of the message numbers, from the modem */
#define IMSC_CALLS	8	/* call ids are 1..7, the modem never gives out 0 */
#define IMSC_NO_CALL	255	/* on the wire: no call */

enum imsc_dir {
	IMSC_FROM_MODEM,
	IMSC_TO_MODEM,
};

/* The value is the number on the wire. (M) from the modem, (H) from the host. */
enum imsc_type {
	IMSC_VERSIONS		= 0x186a8, /* M: answer to IMSC_OPEN */
	IMSC_OPEN		= 0x186ac, /* H: resets the IMS state of the SIMs, so never a sign of life */
	IMSC_HOST_STATE		= 0x186ad, /* H: 0 no call control on the host, 1 ready */
	IMSC_CARD_QUERY		= 0x186ae, /* M: which applications does the SIM have; follows IMSC_VERSIONS */
	IMSC_CARD		= 0x186af, /* H */
	IMSC_CARD_READ		= 0x186b0, /* M: a value from the SIM */
	IMSC_CARD_DATA		= 0x186b1, /* H */
	IMSC_PROFILE		= 0x186b6, /* M: settings of the SIM, at the start of a registration */
	/* these three only for the log, imsc_decode() does not take them */
	IMSC_NETWORK_VOICE	= 0x186c3, /* M */
	IMSC_SETTINGS		= 0x18714, /* M: needs no answer; may contain identities */
	IMSC_DEBUG_SETTINGS	= 0x18716, /* M: needs no answer */
	IMSC_REGISTER		= 0x186b7, /* M: register this account */
	IMSC_DEREGISTER		= 0x186b9, /* M: end the registration of this account; 0 is the answer, and the modem waits for it */
	/*
	 * H: state of the registration of an account: 0 not registered, 1 registering, 2 registered. The modem stops at 2
	 * when it is at 0, but not at 1 followed by 2, whatever it did meanwhile.
	 */
	IMSC_REGISTRATION	= 0x186ba,
	IMSC_PROGRESS		= 0x186d3, /* H: progress of a call; also switches the voice path, see IMSC_STEP_* */
	IMSC_SIP_STATUS		= 0x186d4, /* H: a SIP message of the call */
	IMSC_SPEECH		= 0x186d5, /* H: 1 speech path needed, 0 no more; starts no media */
	IMSC_OUTGOING		= 0x186d6, /* M: a number was dialled, carries the call id */
	IMSC_OUTGOING_REPLY	= 0x186d7, /* H: refused: the modem forgets the call id at once */
	IMSC_INCOMING_CANCEL	= 0x186d8, /* H: takes back an offer; no answer */
	IMSC_INCOMING_OFFER	= 0x186d9, /* H: a call from the network, no call id yet */
	IMSC_INCOMING_REPLY	= 0x186da, /* M: carries the call id if accepted */
	IMSC_INCOMING_RING	= 0x186db, /* H */
	IMSC_DROPPED		= 0x186dc, /* M: the modem ended the call itself; the call id stays until IMSC_STEP_ENDED */
	IMSC_ANSWER		= 0x186dd, /* M: the user answers; names no call, means the one that rings */
	IMSC_ANSWER_REPLY	= 0x186de, /* H */
	IMSC_HANGUP		= 0x186df, /* M: the user hangs up */
	IMSC_HANGUP_REPLY	= 0x186e0, /* H */
	IMSC_HANDOVER		= 0x186e1, /* M: handover to the circuit switched network (SRVCC) */
	IMSC_HANDOVER_CALLS	= 0x186e2, /* H: the calls to hand over */
	IMSC_MEDIA_SETUP	= 0x186ea, /* H; the modem confirms none of the three */
	IMSC_MEDIA_CHANGE	= 0x186eb, /* H */
	IMSC_MEDIA_END		= 0x186ec, /* H: ends all media of the call, only the call id counts */
	/* M: AT+CHLD and ATH for calls over IMS; H: the answers, without them the AT channel hangs */
	IMSC_CALLS_SWITCH	= 0x186f1,
	IMSC_CALLS_SWITCH_REPLY	= 0x186f2,
	IMSC_END_WAITING	= 0x186f3, /* the waiting or all held ones */
	IMSC_END_WAITING_REPLY	= 0x186f4,
	IMSC_END_ACTIVE		= 0x186f5, /* and take back a held one */
	IMSC_END_ACTIVE_REPLY	= 0x186f6,
	IMSC_END_ALL		= 0x186f7,
	IMSC_END_ALL_REPLY	= 0x186f8,
	IMSC_ATH		= 0x186fd,
	IMSC_ATH_REPLY		= 0x186fe,
	IMSC_RTP_MISSING	= 0x18702, /* M: not the end of the call */
	IMSC_RTP_ARRIVED	= 0x18708, /* M: may come before the first IMSC_PROGRESS */
	IMSC_USSD		= 0x1870a, /* M: a service code to send over IMS */
	IMSC_USSD_REPLY		= 0x1870b, /* H */
	IMSC_FILTER_START	= 0x1870e, /* H: filter for the voice bearer, right before IMSC_MEDIA_SETUP */
	IMSC_FILTER_STOP	= 0x1870f, /* H: before IMSC_MEDIA_END */
	/*
	 * M: a call, perhaps an emergency call, goes to the circuit switched network while there is one over IMS. The modem
	 * waits for the answer without a limit and does not look at its contents; one it does not wait for is ignored.
	 */
	IMSC_CONFLICT		= 0x18724,
	IMSC_CONFLICT_REPLY	= 0x18725, /* H */
};

/* IMSC_PROGRESS: with any other step or holder the modem stops */
#define IMSC_STEP_ALERTING	2	/* network tone 1: voice path on (early media), 0: off */
#define IMSC_STEP_HELD		131
#define IMSC_STEP_ACTIVE	132	/* holder 0: voice path on */
#define IMSC_STEP_ENDED		133	/* the modem forgets the call id at once; never leave it out */

/* The modem makes the call over the circuit switched network instead. After 0, 5, 13, 15, 17 and 25 it does not. */
#define IMSC_CAUSE_OTHER_WAY	24
#define IMSC_CAUSE_NORMAL	0
#define IMSC_CAUSE_LOST		4	/* only for IMSC_INCOMING_CANCEL */
#define IMSC_CAUSE_REFUSED	6
#define IMSC_CAUSE_TIMEOUT	13
#define IMSC_CAUSE_NO_RETRY	25

#define IMSC_MODE_EMERGENCY	81	/* the first of them */

/* groups of the media block; a change applies only the groups named */
#define IMSC_GROUP_RTP		0x01
#define IMSC_GROUP_DIRECTION	0x02
#define IMSC_GROUP_VOICE	0x04	/* the others only count together with a medium */
#define IMSC_GROUP_VIDEO	0x08
#define IMSC_GROUP_DTMF		0x10
#define IMSC_GROUP_CODEC	0x20
#define IMSC_GROUP_BEARER	0x40	/* another access or bearer; sockets change, the stream goes on */
#define IMSC_GROUP_TEXT		0x80

#define IMSC_SEND	1
#define IMSC_RECEIVE	2

enum imsc_codec {		/* any other codec stops the modem */
	IMSC_AMR	= 1,
	IMSC_AMR_WB	= 2,
	IMSC_PCMA	= 6,
	IMSC_PCMU	= 7,
	IMSC_EVS	= 17,
	IMSC_TELEPHONE_EVENT = 4,	/* only in the list of codecs we receive */
};

/* radio access of a registration */
#define IMSC_ACCESS_LTE_FDD	3
#define IMSC_ACCESS_LTE_TDD	4
#define IMSC_ACCESS_WLAN	5

enum imsc_handover {
	IMSC_HANDOVER_STARTED,
	IMSC_HANDOVER_SUCCEEDED,
	IMSC_HANDOVER_FAILED,
	IMSC_HANDOVER_CANCELLED,
	IMSC_HANDOVER_UNKNOWN,
};

/*
 * Locked: a field has a value that is not confirmed, or its meaning is not. Then the value is not to be relied on, and the
 * frame must not be sent.
 */
#define IMSC_LOCK_HEADER	(1u << 0)	/* log flag, reserved words of the frame */
#define IMSC_LOCK_VERSIONS	(1u << 1)	/* modem interface version and parameter list */
#define IMSC_LOCK_CAUSE		(1u << 2)	/* cause code other than those listed at imsc_decode() */
#define IMSC_LOCK_RESPONSE	(1u << 3)	/* a SIP status although the modem accepted the offer */
#define IMSC_LOCK_CALL		(1u << 4)	/* attributes of a call: number format, service, real time text, ... */
#define IMSC_LOCK_PROGRESS	(1u << 5)	/* terminal response; all of IMSC_SIP_STATUS */
#define IMSC_LOCK_VOICE_DIR	(1u << 6)	/* direction other than the ones for this step */
#define IMSC_LOCK_RTP_WATCH	(1u << 7)	/* asks for IMSC_RTP_MISSING while held */
#define IMSC_LOCK_HANDOVER	(1u << 8)	/* list of calls to hand over */
#define IMSC_LOCK_PTIME		(1u << 9)	/* ptime or maximal ptime 0 or above 240 */
#define IMSC_LOCK_QOS		(1u << 10)	/* DSCP other than 40, priority other than 5, unless the profile says so */
#define IMSC_LOCK_AMR		(1u << 11)	/* AMR parameters that no offer of ours leads to */
#define IMSC_LOCK_EVS		(1u << 12)	/* EVS parameters, the same */
#define IMSC_LOCK_RTCP		(1u << 13)	/* RTCP feedback, extended reports; no CNAME */
#define IMSC_LOCK_NETWORK	(1u << 14)	/* network id other than 0 */
#define IMSC_LOCK_CODEC_LIST	(1u << 15)	/* entries of another codec, telephone events without DTMF, unknown parameters */
#define IMSC_LOCK_BIT_RATES	(1u << 16)	/* bit rates of the bearers other than 0 */
#define IMSC_LOCK_VIDEO		(1u << 17)
#define IMSC_LOCK_TEXT		(1u << 18)
#define IMSC_LOCK_RESERVED	(1u << 19)	/* rest of the media block */
#define IMSC_LOCK_FILTER	(1u << 20)	/* filter type other than 2 */
#define IMSC_LOCK_RTCP_INTERVAL	(1u << 21)	/* other than 0, unless the profile says so */
#define IMSC_LOCK_REGISTRATION	(1u << 22)	/* state 3, other services than voice, any further field */

/* Only assumed, for a phone whose profile was not seen. It stays locked: the value to send is that of the profile. */
#define IMSC_ASSUMED_RTCP_INTERVAL	5000

enum ims_error {
	IMS_OK,
	/* the frame */
	IMS_E_LENGTH,		/* shorter or longer than it says, or not the size of the message */
	IMS_E_HEADER,		/* slot, target or data length */
	IMS_E_OTHER,		/* a message this part does not handle; many are normal on the channel */
	IMS_E_DIRECTION,	/* a message from the wrong side */
	IMS_E_CALL_ID,		/* not 1..7 */
	IMS_E_VALUE,		/* a value that is not defined */
	IMS_E_FATAL,		/* a value that would stop the modem */
	IMS_E_UNSUPPORTED,	/* video, text, conference, access other than 3GPP */
	/* its place in the course of events */
	IMS_E_GENERATION,	/* before the last reset */
	IMS_E_FOREIGN,		/* another slot or account */
	IMS_E_NOT_READY,	/* versions not confirmed */
	IMS_E_VERSION,
	IMS_E_EMERGENCY,	/* emergency calls never go this way, and are refused only with IMSC_CAUSE_OTHER_WAY */
	IMS_E_BUSY,		/* there is a call already */
	IMS_E_UNEXPECTED,	/* an outgoing call nobody announced, or with another number */
	IMS_E_NO_CALL,		/* not the call id of the present call */
	IMS_E_REUSED,		/* id that is still in use, sequence number of the last offer */
	IMS_E_STALE,		/* answer to something that is over */
	IMS_E_DUPLICATE,
	IMS_E_ORDER,
	IMS_E_NO_MEDIA,		/* voice path without media: the modem would ignore it, the call stay silent */
	IMS_E_UNMASKED,		/* a change in a group that is not named */
	IMS_E_HANDOVER,		/* a handover is running or its result not known */
	IMS_E_LOCKED,		/* carries locked fields, not to be sent */
	IMS_ERRORS
};

/* without gaps, so that two of them can be compared as memory */
struct imsc_payload {
	uint32_t ptime;			/* ms, 20..240 */
	uint32_t max_ptime;
	uint8_t payload;
	uint8_t codec;
	uint8_t clock;			/* 0, 1, 2: 8000, 16000, 24000 Hz */
	/* AMR and AMR-WB */
	uint8_t octet_aligned;
	uint16_t modes;			/* bit n: mode n; 0 no restriction */
	uint8_t change_period;
	uint8_t change_capability;
	uint8_t channels;
	/* EVS; [0] both ways, [1] send, [2] receive; {15, 15} in [0]: only the other two count */
	uint8_t bit_rate[3][2];
	uint8_t bandwidth[3][2];
	uint8_t channel_aware;
	uint8_t none[2];
};
_Static_assert(sizeof(struct imsc_payload) == 32, "gaps");

struct imsc_media {
	uint32_t groups;
	int32_t voice_session;		/* at least 1 */
	uint8_t voice_bearer;		/* EBI 5..15, over WLAN also 0 */
	uint8_t default_bearer;
	uint8_t wlan;			/* the voice goes over WLAN */
	uint8_t direction;		/* IMSC_SEND | IMSC_RECEIVE; the modem sends no speech unless both are set */
	uint8_t ipv6;
	uint8_t local[16];
	uint8_t remote_rtp[16];
	uint8_t remote_rtcp[16];
	uint16_t local_rtp_port;
	uint16_t local_rtcp_port;
	uint16_t remote_rtp_port;
	uint16_t remote_rtcp_port;
	uint32_t bandwidth[3];		/* AS kbit/s, RS and RR bit/s */
	uint32_t rtcp_interval;		/* ms */
	uint32_t dscp;
	uint32_t priority;
	struct imsc_payload send;
	uint8_t dtmf;
	uint8_t dtmf_payload;
	uint8_t dtmf_clock;
	uint32_t receive_count;		/* 0: the modem takes the codec of the call and the telephone events */
	struct imsc_payload receive[8];
};

/* what a media block for this SIM has to use */
struct imsc_profile {
	uint32_t rtcp_interval;		/* ms */
	uint32_t dscp;
	uint32_t priority;
	uint8_t ptime;			/* ms */
	uint8_t max_ptime;
};

/* Fields a message does not have are 0. Numbers, URIs, other texts, cell and location stay in the frame. */
struct imsc_event {
	enum imsc_type type;
	enum imsc_dir dir;
	uint8_t slot;
	uint32_t locked;
	int32_t account;
	uint8_t call;			/* IMSC_NO_CALL if the message has none */
	uint32_t sequence;		/* of an offer; the host chooses it, the modem repeats it */
	uint32_t mode;			/* 0 voice, 81..205 emergency, others video or conference; the caller sets it for a number */
	uint32_t versions[2];		/* IMSC_OPEN: only the first */
	uint8_t on;			/* host state, speech */
	uint8_t registration;		/* 0 not registered */
	uint8_t access;			/* radio access of a registration, IMSC_ACCESS_* */
	uint8_t reason;			/* of IMSC_DEREGISTER */
	uint8_t item;			/* of IMSC_CARD_READ and IMSC_CARD_DATA */
	uint16_t source;		/* of IMSC_USSD, comes back in the answer */
	uint8_t toolkit;
	uint8_t unexpected;		/* never set here: IMSC_OUTGOING with a number the caller did not ask for */
	uint8_t failed;			/* result of a reply */
	uint16_t sip_status;		/* refused offer: 0 the caller chooses one */
	uint32_t cause;
	uint32_t q850;			/* 0 none, 1..127 */
	uint32_t step;			/* of IMSC_PROGRESS */
	uint8_t network_tone;
	uint8_t holder;
	uint8_t voice;			/* IMSC_SEND | IMSC_RECEIVE for the voice path; receive alone mutes the uplink, 0 does not */
	uint8_t bearer;			/* of a filter; the frame names no call, the caller sets for which one it starts */
	struct imsc_profile profile;
	enum imsc_handover handover;
	struct imsc_media media;	/* of IMSC_MEDIA_SETUP and IMSC_MEDIA_CHANGE */
};

/*
 * Checks a frame and fills in the event; on an error the event is all 0.
 *
 * Causes to the modem: 0 normal, 5 cancelled, 6 refused, 11 not reachable (SIP 480), 13 offer timed out, 15 precondition
 * failed (580), 17 no usable media (488), 25 ended by the network, do not try again; for an offer 0, 4 and 13. The modem may use
 * 0..40. 24 asks for another attempt over the circuit switched network and is for refused outgoing calls only. 26, another
 * attempt over IMS, stays locked.
 */
enum ims_error imsc_decode(enum imsc_dir dir, const void *frame, size_t len, struct imsc_event *ev);

/* What an event does not have. Texts that are not needed may be NULL. */
struct imsc_details {
	const char *number;		/* IMSC_INCOMING_OFFER: the caller, digits with an optional +; empty: withheld */
	const char *subscriber;		/* IMSC_CARD_DATA: IMSI, and the digits of the MNC in it, 2 or 3 */
	unsigned int mnc_digits;
	const uint8_t *pcscf;		/* IMSC_MEDIA_SETUP: address of the family of the media */
	const char *device;		/* the network interface */
	const char *cname;		/* also IMSC_MEDIA_CHANGE */
	uint32_t time;
};

/*
 * Writes the frame for an event, IMSC_FRAME_MAX bytes. Returns 0, or -1 if there is no such message for the modem, a detail is
 * missing, or the frame would not say exactly what the event does. Locked fields are left to imsc_decode() and to
 * ims_session_may_send() with what that has found.
 */
int imsc_encode(const struct imsc_event *ev, const struct imsc_details *d, uint8_t frame[IMSC_FRAME_MAX]);

/*
 * The number of an IMSC_OUTGOING, looked at where it is. imsc_dials(): 1 if it has these digits, a + and punctuation do not count.
 * imsc_dials_one_of(): 1 if it is in the list, separated by commas.
 */
int imsc_dials(const void *frame, size_t len, const char *number);
int imsc_dials_one_of(const void *frame, size_t len, const char *numbers);

const char *ims_error_name(enum ims_error e);

#endif

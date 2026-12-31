/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Course of events for one SIM slot and up to two calls at a time, on the normal account of the slot. Fed with the events of both
 * directions in the order in which they were read or written, it keeps what the modem knows and refuses what does not fit.
 * No clock, no device, no memory of its own.
 *
 * Several messages about a call the modem does not know stop the modem, so everything that goes there is checked first
 * with ims_session_may_send() and reported with ims_session_event() once it is written.
 *
 * What the state does not say:
 * - voice_path means that the modem was told to connect the call with the voice path. Nothing confirms it. Proof of
 *   voice is only what the modem reports by itself, for example IMSC_RTP_ARRIVED for the downlink.
 * - The sound of the phone (codec, speech enhancement, mute) belongs to another service. Whether it is on already makes
 *   no difference here: the voice path may be connected before or after it, and nothing waits for it.
 *
 * Every call ends with IMSC_STEP_ENDED or a refused IMSC_OUTGOING_REPLY; only then may the modem use the call id again,
 * and it stops if it does so earlier. ims_session_due() names what is left to send, in the right order. None of it waits for
 * the network.
 *
 * Two calls: at most one is offered or rings, as the answer of the modem names none, and at most one has the sound: the other
 * one is held first (IMSC_STEP_HELD, IMSC_SPEECH 0). They may share a bearer; its filter then ends with the last of them. A
 * handover is for both.
 *
 * Emergency calls never go over IMS. The modem may still offer one, and it waits until it is told to take the other way:
 * - IMSC_REGISTER for the emergency account is answered with "not registered",
 * - IMSC_OUTGOING with the emergency account or any mode that is not known to be something else is refused with
 *   IMSC_CAUSE_OTHER_WAY and nothing else. So is every other call that is not taken, one too many included: the
 *   number may be that of an emergency call without a mark. The caller compares it (imsc_dials()) and sets the mode or
 *   unexpected in the event.
 * - IMSC_CONFLICT is answered, and all calls end.
 * They are due before anything else, in every state of the session. A reader that stops reading holds up emergency calls:
 * the process needs a watchdog, and ims_rescue() has to run whenever it ends or hangs.
 *
 * The registration: the modem asks for it with IMSC_REGISTER once the host is ready and the SIM was read, and takes it back
 * with IMSC_DEREGISTER. The caller sends state 1; state 2 is then due at once, so that both reach the modem together. Every
 * other order can stop it. Offers wait for that.
 *
 * Another access, WLAN instead of the mobile network or back: IMSC_REGISTRATION 2 with the new one, and for a call
 * IMSC_MEDIA_CHANGE with IMSC_GROUP_BEARER. Voice over WLAN has no bearer and so no filter: one that is there ends after the
 * change, and a new one starts before the change back.
 *
 * Calls and the host state in the modem survive the end of this process. The start clears them: end of media and
 * IMSC_STEP_ENDED for every id, with ids nobody here knows about. A call the modem has set up just before that can still be on
 * its way to us, and must not be answered any more. IMSC_OPEN is therefore sent a second time: everything read after its
 * answer is newer. After a handover the modem may have given away the id of the call, so the end of such a call is followed
 * by the same start again, without a new generation, and by a new registration.
 */
#ifndef IMS_SESSION_H
#define IMS_SESSION_H

#include "imsc.h"

enum ims_link {
	IMS_CLOSED,
	IMS_OPENING,		/* IMSC_OPEN sent */
	IMS_SWEEPING,		/* versions fit; clearing old calls, then IMSC_OPEN again */
	IMS_CONFIRMED,		/* the modem holds no call but ours */
	IMS_FAILED,		/* until the next generation; only refusals and the way out may still be sent */
};

enum ims_host {
	IMS_HOST_UNKNOWN,	/* what the last process said still counts */
	IMS_HOST_OFF,
	IMS_HOST_READY,
};

enum ims_account {		/* the normal account */
	IMS_UNREGISTERED,
	IMS_ASKED,		/* the modem wants a registration */
	IMS_REGISTERING,	/* state 1 sent, 2 has to follow */
	IMS_REGISTERED,
};

enum ims_phase {
	IMS_IDLE,
	IMS_OFFERED,		/* incoming, no call id yet */
	IMS_CANCEL_DUE,		/* offer timed out: IMSC_INCOMING_CANCEL has to follow */
	IMS_CALL,		/* call id known to both sides */
};

enum ims_moving {
	IMS_NOT_MOVED,
	IMS_MOVING,		/* the call and its media stay, but nothing new is started */
	IMS_MOVED,		/* circuit switched now; still the same call, never dialled again */
	IMS_MOVE_FAILED,	/* goes on as before */
	IMS_MOVE_UNCLEAR,	/* until the modem reports a result */
};

/* From the caller, in ms; none has a default. */
struct ims_limits {
	uint32_t versions;	/* IMSC_OPEN to IMSC_VERSIONS */
	uint32_t offer;		/* IMSC_INCOMING_OFFER to IMSC_INCOMING_REPLY */
};

#define IMS_CALLS	2

struct ims_call {			/* all 0 except id while idle */
	enum ims_phase phase;
	uint8_t id;		/* IMSC_NO_CALL until IMS_CALL */
	uint8_t incoming;
	uint8_t reply_due;	/* outgoing: IMSC_OUTGOING_REPLY has to follow */
	uint8_t ringing;	/* these three only for incoming calls */
	uint8_t answer_due;	/* IMSC_ANSWER_REPLY has to follow */
	uint8_t answered;
	uint8_t ending;		/* hung up, dropped or not answered: nothing new, only the way out */
	uint8_t dropped;	/* the modem ended it itself */
	uint8_t cause;		/* for IMSC_STEP_ENDED, for the refusal of an outgoing call, or for taking back an offer */
	uint8_t speech;		/* IMSC_SPEECH 1 sent */
	uint8_t held;		/* by us */
	uint8_t voice_path;
	uint8_t rtp_arrived;
	uint8_t has_media;
	uint8_t filter;		/* bearer with a running filter, 0 none; the other call may have the same */
	uint32_t sequence;
	enum ims_moving moving;
	struct imsc_media media;	/* as last sent, groups 0 */
};

struct ims_session {
	uint64_t generation;
	uint8_t slot;
	struct ims_limits limits;
	enum ims_link link;
	enum ims_host host;
	uint8_t was_ready;		/* IMSC_HOST_STATE 1 was sent since the last start; not a second time */
	enum ims_account registration;
	uint8_t access;			/* radio access as last told to the modem, before that from IMSC_REGISTER */
	uint8_t registrations_due;	/* "not registered" has to be said: bit 0 normal, bit 1 emergency account */
	uint64_t deadline;		/* when to call ims_session_expire(), 0 none */
	struct ims_call calls[IMS_CALLS];
	uint8_t refusals_due;		/* bit per id: outgoing calls not taken, IMSC_OUTGOING_REPLY with failed has to follow */
	uint8_t refusals_odd;		/* those of them on the emergency account */
	uint8_t refusals_emergency;	/* those of them that are emergency calls */
	uint8_t conflicts_due;		/* IMSC_CONFLICT_REPLY has to follow, bit per account */
	uint8_t supplementary_due;	/* answers to IMSC_CALLS_SWITCH .. IMSC_ATH, bit per message */
	uint8_t ussd_due;
	uint16_t ussd_source;
	uint8_t ussd_toolkit;
	uint8_t card_due;		/* bits 0..3 the items, 4 IMSC_CARD */
	uint8_t hangups_due;		/* IMSC_HANGUP_REPLY has to follow */
	/* one bit per id each */
	uint8_t sweep_media;		/* IMSC_MEDIA_END has to be sent, whether the modem knows the id or not */
	uint8_t sweep;			/* the same with IMSC_STEP_ENDED */
	uint8_t strays;			/* those of them that belong to a call we have read of and cannot answer */
	uint8_t doubtful;		/* ended that way since the last IMSC_OPEN: a new call may have crossed it */
	uint8_t ended;			/* ended in the usual way and not given out again since */
	uint8_t answers;		/* to IMSC_OPEN still to come, those to an earlier process included */
	uint8_t answered;		/* at least one came since the last IMSC_OPEN */
	uint64_t left;			/* IMS_FAILED: for the note, as the call is not known any more */
	uint8_t has_profile;
	struct imsc_profile profile;
	uint8_t has_offered;
	uint32_t last_sequence;		/* 0..255, wraps around; the next offer needs another one */
	uint8_t adrift;			/* an offer of the last process may still be answered: such a call has to end */
	uint32_t adrift_sequence;
};

/*
 * What a guard or the next process has to know if this one dies. The caller keeps the latest one where it survives, as one
 * atomic word: ims_session_note() after each event, read or written, ims_session_note_before() right before a write, and
 * right before a read, when there is something to read, the present one with IMS_NOTE_CLOSED added.
 */
#define IMS_NOTE_CLEAR	0ull			/* nothing left in the modem; also after its reset */
#define IMS_NOTE_LOST	(3ull << 24 | 2ull << 35)	/* nothing known; the start then takes longer */
#define IMS_NOTE_CLOSED	(1ull << 24)		/* calls may have been read or lost that no note names */

/*
 * A new generation: at the start and whenever the modem was reset or the port closed. All calls are over here. The reader
 * gives every frame the generation in which it was read. Frames of the old modem can still wait in the port, so it has to be
 * closed before the reset ends and opened again for the new generation.
 * note is IMS_NOTE_CLEAR after a reset, otherwise what ims_rescue() has left; it has to run first, even if nothing is known.
 * Returns 0, or -1 if the generation is not larger than the last one, a limit is 0 or the note names something that
 * ims_rescue() would have ended. Set s to 0 before the first.
 */
int ims_session_begin(struct ims_session *s, uint64_t generation, unsigned int slot, uint64_t note,
		      const struct ims_limits *limits);

/* An event that was read or written; now in ms, not running backwards. On an error the state stays as it was, except: a
 * call that is not taken is noted as due; versions that do not fit and an answer to IMSC_OPEN nobody waited for set
 * IMS_FAILED; a result without a handover sets IMS_MOVE_UNCLEAR. After IMS_FAILED: ims_rescue(), then a new generation. */
enum ims_error ims_session_event(struct ims_session *s, uint64_t generation, uint64_t now, const struct imsc_event *ev);

/* IMS_OK if the event may be sent now. Changes nothing. With a profile of the SIM, DSCP, priority and RTCP interval have to
 * be the ones it names. */
enum ims_error ims_session_may_send(const struct ims_session *s, uint64_t generation, uint64_t now,
				    const struct imsc_event *ev);

/* Applies a deadline that has passed; returns 1 if there was one. */
int ims_session_expire(struct ims_session *s, uint64_t now);

/*
 * The next message that has to be sent, complete as an event; returns 0 if there is none. To be asked after every event and
 * followed before anything else. It covers answers to emergency calls, the start up to the point where IMSC_HOST_STATE 1 is
 * allowed, refusals, and the way out of a call that is over or of all after IMSC_HOST_STATE 0.
 */
int ims_session_due(const struct ims_session *s, struct imsc_event *ev);

/*
 * The caller has no more use for calls[index], a call or an offer: its way out is due from now on, with this cause. An outgoing call
 * without an answer is refused, so IMSC_CAUSE_OTHER_WAY hands it to the circuit switched network; for a call that had its
 * answer that is a normal end. Nothing happens to a call that has moved there: it goes on without us, and only its media end.
 */
void ims_session_end(struct ims_session *s, unsigned int index, uint8_t cause);

/* 1 = new calls are possible as far as the channel goes. Not a registration. */
int ims_session_ready(const struct ims_session *s);
/* 1 if one more call can be offered: not during a handover, nor beside an offer or one that rings here */
int ims_session_has_room(const struct ims_session *s);

/* The answer to a message of the modem that waits for one whatever the state is, and that says nothing about a call of ours:
 * IMSC_CONFLICT, IMSC_CALLS_SWITCH .. IMSC_ATH, IMSC_USSD, IMSC_DEREGISTER. Returns 0 if it is none of these. For a guard; a
 * session does the same by itself. */
int ims_answer(const struct imsc_event *ev, struct imsc_event *out);

uint64_t ims_session_note(const struct ims_session *s);
uint64_t ims_session_note_before(const struct ims_session *s, uint64_t generation, uint64_t now,
				 const struct imsc_event *ev);

/*
 * After the end of the process that had the session, however it came about. It must be gone for sure: two writers would
 * refuse a call twice, and that stops the modem.
 *
 * If the port is still open, first read what waits in it and give every event to ims_note_add(); whoever holds it from then
 * on goes on reading, sends ims_answer(), and calls ims_rescue() again after every IMSC_REGISTER, IMSC_OUTGOING and
 * IMSC_INCOMING_REPLY. If it was closed, add
 * IMS_NOTE_CLOSED.
 *
 * The modem stops if an offer it does not have is taken back. So that is done only if the offer was written for sure and its
 * end not begun; otherwise the call it may become is ended when the answer comes.
 *
 * ims_rescue() fills in the messages to write, in this order: emergency calls that wait go the other way, the host has no
 * call control any more, all calls end. It returns their number, at most IMS_RESCUE_MAX. *note is what remains after the
 * last of them; until then see ims_rescue_left().
 */
#define IMS_RESCUE_MAX	32
int ims_note_open(uint64_t note);	/* 1 if ims_rescue() has to run, 0 if a new session may begin with it */
uint64_t ims_note_add(uint64_t note, unsigned int slot, const struct imsc_event *ev);
int ims_rescue(uint64_t *note, unsigned int slot, struct imsc_event out[IMS_RESCUE_MAX]);

/* The note while its messages are written, before and after being those of ims_rescue(): from is the first one that has not
 * gone out for sure. Stored with i + 1 before number i is written, and with i if that could not be written. */
uint64_t ims_rescue_left(uint64_t before, uint64_t after, const struct imsc_event out[IMS_RESCUE_MAX], int count, int from);

/* 1 if the modem may hold calls the note does not name; ims_rescue() then ends every id there is */
int ims_note_unknown(uint64_t note);

#endif

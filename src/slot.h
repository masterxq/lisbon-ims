/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * One SIM slot: joins the channel to imsd with the call and media control of the modem. imsd has SIP and SDP and knows
 * nothing of the modem; the modem has RTP and the codecs and knows nothing of SIP. No device, no socket and no clock here:
 * the caller brings frames, messages and the time, and takes what has to be written.
 *
 * The messages of the channel are described in imsd, interfaces/Imsd-Media.cppm. One packet is one message:
 *	imsd-media 1 <type> <slot, 1..> <generation>\n
 *	key=value\n ...
 *
 * As long as imsd has no registration, the modem is not touched. With one, the modem is told that there is call control on
 * the host, it asks for a registration, gets it, and `ready` goes to imsd. Whenever one of these ends, everything is
 * taken back, so that the modem makes every call over the circuit switched network again.
 *
 * Outgoing: `prepare` out, `leg`; the modem reports the number that was dialled, `bound`. The modem gets its answer only when
 * the network has the call: until then a refusal hands the call to the circuit switched network.
 * Incoming: `prepare` in, the modem is asked, `leg` and `bound`; it rings once imsd says so.
 */
#ifndef SLOT_H
#define SLOT_H

#include "session.h"

#define SLOTS		2
#define MESSAGE_MAX	4096	/* bytes of a message on the channel */

/* What survives a process, one for each slot: written before the modem gets anything. */
struct ims_keep {
	uint64_t note;
	uint32_t live;		/* the modem was told something that has to be taken back */
	uint32_t frame;		/* enum ims_frame, about the frame that is being handled */
	uint64_t next;		/* the note with it */
	uint32_t writing;	/* the message that is being written, only for the log */
	uint32_t asked;		/* the modem has asked for a registration, only for the log */
};

/*
 * A frame that was read and is lost with the process could be an emergency call nobody answers. So the caller reads into
 * memory that survives, too: IMS_FRAME_READ goes into both slots before a frame is read, IMS_FRAME_NOTED once the note
 * contains it. Whoever comes afterwards calls ims_keep_resume() with that memory, before anything else.
 */
enum ims_frame { IMS_FRAME_NONE, IMS_FRAME_READ, IMS_FRAME_NOTING };

struct ims_io {
	void *ctx;
	/* 0 if a frame may be written, before each attempt, the first one being 0. Later ones may wait here. Asked before the note says
	 * what is written: a process that ends between the note and the write leaves behind that nobody knows, so nothing else may
	 * take time there. */
	int (*ready)(void *ctx, int attempt);
	/* 1 if a frame of the modem is there to be read, once it has had the time to take what was written. NULL: never. */
	int (*unread)(void *ctx);
	/* One frame to the modem. 1: it was not written, but may be with another attempt; -1: it was not, and nothing will be for now. */
	int (*write)(void *ctx, const uint8_t frame[IMSC_FRAME_MAX]);
	/* one message to imsd */
	void (*tell)(void *ctx, unsigned int slot, const char *text, size_t len);
	void (*log)(void *ctx, unsigned int slot, const char *text);
};

/* ---- without a session: the guard, and a slot that has nothing to do ---- */

/* A frame for this slot was read: answers what must not wait, and takes back what the modem may have begun. Returns 0, or what
 * ims_keep_rescue() does. */
int ims_keep_frame(struct ims_keep *k, unsigned int slot, const struct ims_io *io, const void *frame, size_t len);
/* The same without the latter: ims_keep_rescue() has to follow. */
void ims_keep_add(struct ims_keep *k, unsigned int slot, const struct ims_io *io, const void *frame, size_t len);
void ims_keep_resume(struct ims_keep *k, unsigned int slot, const struct ims_io *io, const void *frame, size_t len);

/* Takes back everything. closed: frames may have been lost. Returns 0, -1 if the modem does not take it now, or 1 if there is
 * something to be read first: a call that nobody has seen yet would be ended instead of going the other way. */
int ims_keep_rescue(struct ims_keep *k, unsigned int slot, const struct ims_io *io, int closed);

/* 1 if something has to be taken back */
int ims_keep_needed(const struct ims_keep *k);

/* ---- with one ---- */

struct ims_slot;
struct ims_slot *slot_new(unsigned int index, struct ims_keep *keep, const struct ims_io *io);
void slot_free(struct ims_slot *s);

void slot_connected(struct ims_slot *s);
/* Not 0: imsd does not keep to the channel's language, it has to be closed (and slot_gone() called). */
int slot_message(struct ims_slot *s, const char *text, size_t len, uint64_t now);
void slot_gone(struct ims_slot *s, uint64_t now);

void slot_frame(struct ims_slot *s, const void *frame, size_t len, uint64_t now);
/* The modem is there, or not (any more), so all calls are over. After its new start the caller sets keep to 0 in between. */
void slot_modem(struct ims_slot *s, int up, uint64_t now);

/* Nothing for the modem before that time, whatever imsd says; 0: no such limit, UINT64_MAX: never. For a modem that stops again
 * and again: every call has to wait for its start, emergency calls as well. */
void slot_hold(struct ims_slot *s, uint64_t until);

/* To be called when slot_deadline() has passed; 0: there is none. */
void slot_tick(struct ims_slot *s, uint64_t now);
uint64_t slot_deadline(const struct ims_slot *s);

/* An orderly end: the modem has nothing of ours left. */
void slot_stop(struct ims_slot *s, uint64_t now);

/* 1 as long as there is a call or an offer. The modem has one voice path for both slots, so the other one then takes none. */
int slot_busy(const struct ims_slot *s);
void slot_share(struct ims_slot *a, struct ims_slot *b);

/* messages that were held back because they did not fit; for tests, there should be none */
unsigned long slot_mistakes(const struct ims_slot *s);

#endif

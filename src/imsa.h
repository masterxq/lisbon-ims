/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Messages on /dev/ccci_imsa: the voice packets of the modem that go over WLAN, and where they go. The modem has the codec, the
 * jitter buffer and the RTP and RTCP packets; the host has the sockets. One read or write of the port is one message, little endian:
 *   0x00 u8 type   0x01 u8 0   0x02 u16 0   then
 *   1, 5 filter: the block F below. 1 starts one, 5 changes it
 *   4 end of a filter: u32 tid, u32 fid
 *   7 the modem has started afresh and waits for 8
 *   10, 11 report of lost packets, wish to have the P-CSCF tested: not needed
 *   0x80 packet to send: F, u32 length, RTP or RTCP without the UDP header
 *   2, 3, 6 answers of the host to 1, 4, 5: u32 tid, u32 fid
 *   8 the host is there; before that the modem throws away every packet for WLAN
 *   0x81 received packet: u32 tid, u32 length, RTP or RTCP
 *
 * F, 52 bytes: 0x00 u32 tid, 0..31  0x04 u32 flags  0x09 u8 1 IPv4, 2 IPv6  0x0a u8[16] local address  0x1a u8[16] remote address
 *   0x2a u16 local port  0x2c u16 remote port  0x2e u8 DSCP, not shifted  0x2f u8 priority  0x30 u32 network, 0
 *
 * fid is a number of the host for a filter; here it is the tid.
 */
#ifndef IMSA_H
#define IMSA_H

#include <stddef.h>
#include <stdint.h>

#define IMSA_FILTERS	32
#define IMSA_MAX	1100	/* bytes of a message, the modem has no room for more */
#define IMSA_HEAD	12	/* in front of a received packet */

enum imsa_type {
	IMSA_START = 1, IMSA_STARTED = 2, IMSA_ENDED = 3, IMSA_END = 4, IMSA_CHANGE = 5, IMSA_CHANGED = 6, IMSA_RESET = 7,
	IMSA_HERE = 8, IMSA_LOST = 10, IMSA_TEST = 11, IMSA_SEND = 0x80, IMSA_RECEIVED = 0x81,
};

struct imsa_filter {
	uint8_t ipv6;
	uint8_t local[16], remote[16];		/* IPv4 in the first four bytes, the rest 0 */
	uint16_t local_port, remote_port;
	uint8_t dscp, priority;
};

struct imsa_message {
	enum imsa_type type;
	uint32_t tid;
	struct imsa_filter filter;		/* IMSA_START, IMSA_CHANGE, IMSA_SEND */
	const uint8_t *data;			/* IMSA_SEND, in the frame */
	size_t len;
};

/* A message of the modem. 0, or -1 if it is none that can be used. */
int imsa_decode(const uint8_t *b, size_t len, struct imsa_message *m);

/* IMSA_STARTED, IMSA_ENDED, IMSA_CHANGED, IMSA_HERE; returns the length */
size_t imsa_answer(uint8_t b[IMSA_HEAD], enum imsa_type type, uint32_t tid);

/* The head of a received packet that lies right behind it. Returns the length of all, 0 if the modem must not get it. */
size_t imsa_received(uint8_t *b, uint32_t tid, size_t len);

/* 1 if it can be RTP or RTCP */
int imsa_is_rtp(const uint8_t *p, size_t len);

#endif

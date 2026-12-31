/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "imsa.h"

#include <string.h>

#define F	52	/* bytes of a filter block */

static uint32_t u32(const uint8_t *b)
{
	return b[0] | b[1] << 8 | b[2] << 16 | (uint32_t)b[3] << 24;
}

static void put32(uint8_t *b, uint32_t v)
{
	for (int i = 0; i < 4; i++, v >>= 8)
		b[i] = v;
}

static int given(const uint8_t *b, size_t n)
{
	while (n--)
		if (b[n])
			return 1;
	return 0;
}

static int filter(const uint8_t *b, struct imsa_filter *f)
{
	size_t n;

	if (b[9] != 1 && b[9] != 2)
		return -1;
	f->ipv6 = b[9] == 2;
	n = f->ipv6 ? 16 : 4;		/* what follows an IPv4 address need not be 0 */
	memcpy(f->local, b + 0x0a, n);
	memcpy(f->remote, b + 0x1a, n);
	f->local_port = b[0x2a] | b[0x2b] << 8;
	f->remote_port = b[0x2c] | b[0x2d] << 8;
	f->dscp = b[0x2e] & 63;
	f->priority = b[0x2f];
	return given(f->local, n) && given(f->remote, n) && f->local_port && f->remote_port ? 0 : -1;
}

int imsa_decode(const uint8_t *b, size_t len, struct imsa_message *m)
{
	memset(m, 0, sizeof(*m));
	if (len < 4)
		return -1;
	m->type = b[0];
	b += 4;
	len -= 4;
	switch (m->type) {
	case IMSA_RESET:
	case IMSA_LOST:
	case IMSA_TEST:
		return 0;
	case IMSA_END:
		m->tid = len >= 8 ? u32(b) : IMSA_FILTERS;
		break;
	case IMSA_SEND:
		if (len < F + 4)
			return -1;
		m->len = u32(b + F);
		m->data = b + F + 4;
		if (m->len > len - F - 4)
			return -1;
		/* fall through */
	case IMSA_START:
	case IMSA_CHANGE:
		if (len < F || filter(b, &m->filter))
			return -1;
		m->tid = u32(b);
		break;
	default:
		return -1;
	}
	return m->tid < IMSA_FILTERS ? 0 : -1;
}

size_t imsa_answer(uint8_t b[IMSA_HEAD], enum imsa_type type, uint32_t tid)
{
	memset(b, 0, IMSA_HEAD);
	b[0] = type;
	if (type == IMSA_HERE)
		return 4;
	put32(b + 4, tid);
	put32(b + 8, tid);
	return IMSA_HEAD;
}

size_t imsa_received(uint8_t *b, uint32_t tid, size_t len)
{
	if (tid >= IMSA_FILTERS || len > IMSA_MAX - IMSA_HEAD || !imsa_is_rtp(b + IMSA_HEAD, len))
		return 0;
	memset(b, 0, 4);
	b[0] = IMSA_RECEIVED;
	put32(b + 4, tid);
	put32(b + 8, len);
	return IMSA_HEAD + len;
}

int imsa_is_rtp(const uint8_t *p, size_t len)
{
	/* the types of RTCP, and there it is the length that counts words */
	if (len >= 8 && p[0] >> 6 == 2 && p[1] >= 192 && p[1] <= 223)
		return 1;
	return len >= 12 && p[0] >> 6 == 2 && len >= 12u + 4 * (p[0] & 15);
}

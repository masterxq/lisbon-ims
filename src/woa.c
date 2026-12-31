/* SPDX-License-Identifier: GPL-3.0-or-later */
#define _GNU_SOURCE
#include "woa.h"

#include <arpa/inet.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define FIELDS	12

static void __attribute__((format(printf, 2, 3))) to_modem(struct woa *w, const char *format, ...)
{
	char line[WOA_LINE];
	va_list ap;

	va_start(ap, format);
	vsnprintf(line, sizeof(line), format, ap);
	va_end(ap);
	w->io.modem(w->io.ctx, line);
}

static void to_tunnel(struct woa *w, unsigned int sim, const char *type, const char *more)
{
	char text[256];

	snprintf(text, sizeof(text), "imsd-tunnel 1 %s %u 0\n%s", type, sim + 1, more);
	w->io.tunnel(w->io.ctx, sim, text);
}

static void __attribute__((format(printf, 2, 3))) say(struct woa *w, const char *format, ...)
{
	char text[128];
	va_list ap;

	va_start(ap, format);
	vsnprintf(text, sizeof(text), format, ap);
	va_end(ap);
	w->io.log(w->io.ctx, text);
}

/* ---- what the modem says ---- */

/* fields of a line, with or without quotes; they are cut in place. Returns their number, -1 if it is none of ours. */
static int split(char *s, char *field[FIELDS])
{
	int n = 0;

	while (n < FIELDS) {
		if (*s == '"') {
			field[n++] = ++s;
			s = strchr(s, '"');
			if (!s)
				return -1;
			*s++ = 0;
			if (*s && *s != ',')
				return -1;
		} else {
			field[n++] = s;
			s += strcspn(s, ",");
		}
		if (!*s)
			return n;
		*s++ = 0;
	}
	return -1;
}

static int number_of(const char *s, uint32_t most, uint32_t *v)
{
	char *end;
	unsigned long n;

	if (*s < '0' || *s > '9')
		return -1;
	n = strtoul(s, &end, 10);
	*v = n;
	return *end || n > most ? -1 : 0;
}

/* goes into lines and messages of others */
static int plain(const char *s, const char *more, size_t most)
{
	size_t n = strspn(s, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789");

	while (s[n] && strchr(more, s[n]))
		n += 1 + strspn(s + n + 1, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789");
	return n && !s[n] && n < most;
}

static int address(int family, const char *s, char out[INET6_ADDRSTRLEN])
{
	uint8_t b[16];

	return s && inet_pton(family, s, b) == 1 && inet_ntop(family, b, out, INET6_ADDRSTRLEN) ? 0 : -1;
}

static void refuse(struct woa *w, unsigned int sim, int moves, const char *apn, uint32_t cid, long wait)
{
	to_modem(w, "+%s:%u,\"%s\",%u,1,0,%ld", moves ? "wohol" : "woattach", sim, apn, cid, wait);
}

static void no_tunnel(struct woa *w, unsigned int sim, const char *why, long wait)
{
	struct woa_order *o = &w->orders[sim];

	say(w, "sim%u: %s", sim + 1, why);
	refuse(w, sim, o->moves, o->apn, o->cid, wait);
	o->state = WOA_FREE;
}

/* the connection keeps its address */
static int fits(const struct woa_order *o, const struct woa_tunnel *t)
{
	uint8_t b[16];

	return (!o->has4 || (inet_pton(AF_INET, t->v4, b) == 1 && !memcmp(b, o->v4, 4))) &&
	       (!o->has6 || (inet_pton(AF_INET6, t->v6, b) == 1 && !memcmp(b, o->v6, 8)));
}

/* the order and what there is; both change by themselves */
static void meet(struct woa *w, unsigned int sim)
{
	struct woa_order *o = &w->orders[sim];
	const struct woa_tunnel *t = &w->tunnels[sim];

	if (o->state == WOA_ORDERED && t->up) {
		if (!fits(o, t)) {
			no_tunnel(w, sim, "the tunnel has another address, the connection stays where it is", -1);
			return;
		}
		o->state = WOA_UP;
		o->away = 0;
		say(w, "sim%u: the modem has its tunnel", sim + 1);
		to_modem(w, "+%s:%u,\"%s\",%u,0,\"%s\",\"%s\",\"\",0,%u,0", o->moves ? "wohol" : "woattach", sim, o->apn, o->cid, t->v6,
			 t->v4, t->mtu);
	}
	if (o->state == WOA_UP && (!t->up || !fits(o, t))) {
		say(w, "sim%u: the tunnel is lost", sim + 1);
		to_modem(w, "+wodisconnect:%u,\"%s\",%u,0,0", sim, o->apn, o->cid);
		o->state = WOA_FREE;
	}
	if (o->state == WOA_UP && o->away != (uint32_t)t->suspended) {
		o->away = t->suspended;
		to_modem(w, "+wooos:%u,\"%s\",%u,%u", sim, o->apn, o->cid, o->away);
	}
}

static void order(struct woa *w, int moves, char *rest, uint64_t now)
{
	char *f[FIELDS], text[INET6_ADDRSTRLEN], more[160] = "want=yes\n";
	int n = split(rest, f);
	uint32_t sim, cid, family;
	struct woa_order *o;

	if (n < (moves ? 10 : 8) || number_of(f[0], WOA_SIMS - 1, &sim) || !plain(f[1], ".-_", sizeof(o->apn)) ||
	    number_of(f[2], 255, &cid) || number_of(f[4], 3, &family) || !family) {
		say(w, "%s", "the modem orders a tunnel in a way that is not known");
		return;
	}
	say(w, "sim%u: the modem orders a tunnel%s", sim + 1, moves ? " for a connection that stands" : "");
	if (!w->tunnels[sim].there || (strcasecmp(f[1], "ims") && strncasecmp(f[1], "ims.", 4))) {
		say(w, "sim%u: refused, %s", sim + 1, w->tunnels[sim].there ? "there is only one for calls" : "nobody builds any");
		refuse(w, sim, moves, f[1], cid, -1);
		return;
	}
	/* ordered once more: the modem has forgotten the last one */
	o = &w->orders[sim];
	*o = (struct woa_order){ .state = WOA_ORDERED, .cid = cid, .moves = moves };
	strcpy(o->apn, f[1]);
	if (moves && family & 1 && !address(AF_INET, f[8], text)) {
		o->has4 = 1;
		inet_pton(AF_INET, text, o->v4);
		sprintf(more + strlen(more), "address=%s\n", text);
	}
	if (moves && family & 2 && !address(AF_INET6, f[9], text)) {
		o->has6 = 1;
		inet_pton(AF_INET6, text, o->v6);
		sprintf(more + strlen(more), "address6=%s\n", text);
	}
	w->until[sim] = now + WOA_PATIENCE;
	to_tunnel(w, sim, "request", more);
	meet(w, sim);
}

static void detach(struct woa *w, char *rest)
{
	char *f[FIELDS];
	int n = split(rest, f);
	uint32_t sim, cid;

	if (n < 3 || number_of(f[0], WOA_SIMS - 1, &sim) || !plain(f[1], ".-_", sizeof(w->orders[0].apn)) || number_of(f[2], 255, &cid))
		return;
	if (w->orders[sim].state != WOA_FREE && !strcmp(w->orders[sim].apn, f[1])) {
		say(w, "sim%u: the modem needs the tunnel no more", sim + 1);
		w->orders[sim].state = WOA_FREE;
		to_tunnel(w, sim, "request", "want=no\n");
	}
	to_modem(w, "wodetach:%u,\"%s\",%u,0", sim, f[1], cid);
}

static void check(struct woa *w, char *rest)
{
	char *f[FIELDS];
	uint32_t sim, id;

	if (split(rest, f) >= 2 && !number_of(f[0], WOA_SIMS - 1, &sim) && !number_of(f[1], UINT32_MAX, &id))
		to_modem(w, "wodpd:%u,%u,%d", sim, id, !w->tunnels[sim].up || w->tunnels[sim].suspended);
}

static int anybody(const struct woa *w)
{
	return w->tunnels[0].there || w->tunnels[1].there;
}

/* what the modem wanted is over for it, too */
static void forget(struct woa *w)
{
	for (int i = 0; i < WOA_SIMS; i++) {
		if (w->orders[i].state != WOA_FREE)
			to_tunnel(w, i, "request", "want=no\n");
		w->orders[i].state = WOA_FREE;
	}
}

static void offer(struct woa *w)
{
	if (!anybody(w) || w->asked)
		return;
	w->asked = 1;
	to_modem(w, "%s", "wostatusget=1");
}

static void line(struct woa *w, char *s, uint64_t now)
{
	char *rest = strpbrk(s, "=:");
	int asks;

	if (!rest)
		return;
	asks = *rest == '=';
	*rest++ = 0;
	if (!strcmp(s, "wostatusget") && asks) {
		/* a modem that hears nothing gives nobody a tunnel to build */
		if (*rest == '0' && anybody(w))
			to_modem(w, "%s", "wostatusget:0,0");
	} else if (!strcmp(s, "wostatusget")) {
		say(w, "%s", "the modem counts on tunnels");
	} else if (!strcmp(s, "woattach") && asks) {
		order(w, 0, rest, now);
	} else if (!strcmp(s, "wohol") && asks) {
		order(w, 1, rest, now);
	} else if (!strcmp(s, "wodetach") && asks) {
		detach(w, rest);
	} else if (!strcmp(s, "wodpd") && asks) {
		check(w, rest);
	} else if (!strcmp(s, "woreset") && asks) {
		forget(w);
		to_modem(w, "%s", "woreset:");
	}
}

void woa_read(struct woa *w, const char *b, size_t len, uint64_t now)
{
	for (size_t i = 0; i < len; i++) {
		if (b[i] && b[i] != '\n' && b[i] != '\r') {
			if (w->len < sizeof(w->line) - 1)
				w->line[w->len++] = b[i];
			else
				w->skip = 1;
			continue;
		}
		w->line[w->len] = 0;
		if (w->len && !w->skip)
			line(w, w->line, now);
		w->len = w->skip = 0;
		explicit_bzero(w->line, sizeof(w->line));
	}
}

void woa_modem(struct woa *w, int up)
{
	forget(w);
	w->len = w->skip = w->asked = 0;
	if (up)
		offer(w);
}

/* ---- what the service says ---- */

static const char *get(const char *text, const char *key, char *out, size_t size)
{
	size_t n = strlen(key);

	while ((text = strchr(text, '\n')) && *++text)
		if (!strncmp(text, key, n) && text[n] == '=') {
			size_t len = strcspn(text += n + 1, "\n");

			if (len >= size)
				return NULL;
			memcpy(out, text, len);
			out[len] = 0;
			return out;
		}
	return NULL;
}

int woa_message(struct woa *w, unsigned int sim, const char *text, size_t len)
{
	struct woa_tunnel *t = &w->tunnels[sim];
	char copy[WOA_LINE + 1], type[16], state[16], b[64];
	unsigned int slot;
	uint32_t wait;

	if (!len || len > WOA_LINE || memchr(text, 0, len))
		return -1;
	memcpy(copy, text, len);
	copy[len] = 0;
	if (copy[len - 1] != '\n' || sscanf(copy, "imsd-tunnel 1 %15s %u ", type, &slot) != 2 || slot != sim + 1)
		return -1;
	if (!strcmp(type, "hello"))
		return 0;
	if (strcmp(type, "tunnel") || !get(copy, "state", state, sizeof(state)))
		return -1;
	if (!strcmp(state, "up")) {
		t->up = 1;
		t->suspended = 0;
		if (address(AF_INET, get(copy, "address", b, sizeof(b)), t->v4))
			*t->v4 = 0;
		if (address(AF_INET6, get(copy, "address6", b, sizeof(b)), t->v6) && address(AF_INET6, get(copy, "address", b, sizeof(b)), t->v6))
			*t->v6 = 0;
		if (!get(copy, "mtu", b, sizeof(b)) || number_of(b, 9000, &t->mtu) || t->mtu < 576)
			t->mtu = 1280;
		if (!*t->v4 && !*t->v6)
			return -1;
	} else if (!strcmp(state, "suspended")) {
		t->suspended = t->up;
	} else if (!strcmp(state, "connecting") || !strcmp(state, "down")) {
		t->up = t->suspended = 0;
	} else {
		return -1;
	}
	if (!strcmp(state, "down") && w->orders[sim].state == WOA_ORDERED)
		no_tunnel(w, sim, "there is no tunnel",
			  get(copy, "retry", b, sizeof(b)) && !number_of(b, 86400, &wait) && wait ? (long)wait : -1);
	meet(w, sim);
	return 0;
}

void woa_connected(struct woa *w, unsigned int sim)
{
	w->tunnels[sim] = (struct woa_tunnel){ .there = 1 };
	to_tunnel(w, sim, "hello", "");
	offer(w);
}

void woa_gone(struct woa *w, unsigned int sim)
{
	w->tunnels[sim] = (struct woa_tunnel){ 0 };
	if (w->orders[sim].state == WOA_ORDERED)
		no_tunnel(w, sim, "nobody builds the tunnel any more", -1);
	meet(w, sim);
}

uint64_t woa_deadline(const struct woa *w)
{
	uint64_t first = 0;

	for (int i = 0; i < WOA_SIMS; i++)
		if (w->orders[i].state == WOA_ORDERED && (!first || w->until[i] < first))
			first = w->until[i];
	return first;
}

void woa_tick(struct woa *w, uint64_t now)
{
	for (int i = 0; i < WOA_SIMS; i++)
		if (w->orders[i].state == WOA_ORDERED && now >= w->until[i]) {
			no_tunnel(w, i, "the tunnel does not come", -1);
			to_tunnel(w, i, "request", "want=no\n");
		}
}

void woa_left(struct woa *w, const struct woa_order left[WOA_SIMS])
{
	for (int i = 0; i < WOA_SIMS; i++) {
		const struct woa_order *o = &left[i];

		if ((o->state != WOA_ORDERED && o->state != WOA_UP) || !memchr(o->apn, 0, sizeof(o->apn)) || !plain(o->apn, ".-_", sizeof(o->apn)))
			continue;
		say(w, "sim%u: a tunnel of the last process is over", i + 1);
		if (o->state == WOA_UP)
			to_modem(w, "+wodisconnect:%d,\"%s\",%u,0,0", i, o->apn, o->cid);
		else
			refuse(w, i, o->moves, o->apn, o->cid, -1);
	}
}

void woa_init(struct woa *w, const struct woa_io *io)
{
	memset(w, 0, sizeof(*w));
	w->io = *io;
}

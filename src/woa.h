/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * /dev/ccci_woa: on it the modem orders a tunnel through WLAN for a connection it would otherwise have over the mobile network. The
 * host builds the tunnel; the modem only decides when, and keeps the addresses when a connection moves. No device, no socket and
 * no clock here.
 *
 * Lines of text, each ends with a 0 byte: `name=` asks, `name:` answers, `+name:` tells. SIM is 0 or 1, cid the context of the modem:
 *   modem: wostatusget=0                                          the host is asked whether it is there
 *   host:  wostatusget:0,0      wostatusget=1                     it is; and the same question back. The modem wants both
 *   modem: wostatusget:1,<0|1>                                    1: it was ready before, so it may count on tunnels
 *   modem: woattach=SIM,"apn",cid,"device",family,n,n,n           a tunnel, please; family 1 IPv4, 2 IPv6, 3 both
 *          wohol=... the same,"IPv4","IPv6"                       for a connection that has these addresses
 *   host:  +woattach:SIM,"apn",cid,0,"IPv6","IPv4","gateway",0,MTU,0        or +wohol:
 *          +woattach:SIM,"apn",cid,1,0,<seconds or -1>            no
 *   modem: wodetach=SIM,"apn",cid,n       host: wodetach:SIM,"apn",cid,0    the tunnel ends
 *   host:  +wodisconnect:SIM,"apn",cid,0,0                        it ended without that
 *   host:  +wooos:SIM,"apn",cid,<0|1>                             it does not work for the moment
 *   modem: wodpd=SIM,id                   host: wodpd:SIM,id,<0|1>          does it still work; 0 yes
 * Everything else is no concern of ours. The host must never write `woreset=`: the modem takes it as an order to start anew.
 * Lines may carry identities and keys, so none is ever logged.
 *
 * The other side is the service that builds the tunnels, for the registration over WLAN and by itself: it has a socket for each SIM
 * and says there what becomes of the tunnel. It knows nothing of the modem. SOCK_SEQPACKET, one packet is one message:
 *	imsd-tunnel 1 <type> <slot, 1..> <generation>\n
 *	key=value\n ...
 *   to it:   hello
 *            request  want=yes|no [address= address6=]     the modem wants a tunnel, with the addresses its connection has, or not any more
 *   from it: tunnel   state=connecting
 *                     state=up  address= and/or address6= mtu=
 *                     state=suspended                       the WLAN is away, the addresses still count
 *                     state=down [retry=<seconds>]
 *
 * One tunnel for each SIM, for the connection named ims; every other order is refused. So is that of a connection that has other
 * addresses than the tunnel (of IPv6 the first 64 bits count): it stays where it is, as moving it would cut it off.
 */
#ifndef WOA_H
#define WOA_H

#include <netinet/in.h>
#include <stddef.h>
#include <stdint.h>

#define WOA_SIMS	2
#define WOA_LINE	4096
#define WOA_PATIENCE	30000	/* ms: so long an order may wait for the tunnel */

enum woa_state { WOA_FREE, WOA_ORDERED, WOA_UP };

/* what the modem was told, and what outlives a process */
struct woa_order {
	uint32_t state;			/* enum woa_state */
	uint32_t cid;
	uint32_t moves;			/* ordered with wohol= */
	uint32_t away;			/* it was told that the tunnel does not work for the moment */
	uint32_t has4, has6;		/* the connection has these addresses */
	uint8_t v4[4], v6[16];
	char apn[104];
};

struct woa_tunnel {
	int there;			/* the service is */
	int up, suspended;
	char v4[INET6_ADDRSTRLEN], v6[INET6_ADDRSTRLEN];
	uint32_t mtu;
};

struct woa_io {
	void *ctx;
	void (*modem)(void *ctx, const char *line);				/* without the 0 byte */
	void (*tunnel)(void *ctx, unsigned int sim, const char *text);
	void (*log)(void *ctx, const char *text);				/* never anything private */
};

struct woa {
	struct woa_io io;
	int asked;		/* the modem was asked whether it wants tunnels */
	struct woa_order orders[WOA_SIMS];
	uint64_t until[WOA_SIMS];	/* of an order that waits */
	struct woa_tunnel tunnels[WOA_SIMS];
	char line[WOA_LINE];
	size_t len;
	int skip;
};

void woa_init(struct woa *w, const struct woa_io *io);

/* The modem has started, so it knows no tunnels; up 0: it has ended. */
void woa_modem(struct woa *w, int up);
/* bytes of the port, any number of lines; now in ms */
void woa_read(struct woa *w, const char *b, size_t len, uint64_t now);

/* The connection to the service for this SIM stands. With the first one the modem hears that there are tunnels. */
void woa_connected(struct woa *w, unsigned int sim);
/* -1: that is none of its language, close it */
int woa_message(struct woa *w, unsigned int sim, const char *text, size_t len);
void woa_gone(struct woa *w, unsigned int sim);

/* when to call woa_tick(), 0: never */
uint64_t woa_deadline(const struct woa *w);
void woa_tick(struct woa *w, uint64_t now);

/* What another process has left: the modem is told that these tunnels are over. */
void woa_left(struct woa *w, const struct woa_order left[WOA_SIMS]);

#endif

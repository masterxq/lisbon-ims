/* SPDX-License-Identifier: GPL-3.0-or-later */
/* imsa.c and woa.c. Offsets are written out a second time on purpose. Addresses are those reserved for documentation. */
#define _GNU_SOURCE
#include "imsa.h"
#include "woa.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int checks, failures;

#define CHECK(c) check(!!(c), #c, __LINE__)
static void check(int ok, const char *what, int line)
{
	checks++;
	if (!ok && failures++ < 40)
		printf("FAIL line %d: %s\n", line, what);
}

/* ---- voice ---- */

static size_t block(uint8_t *b, int type, int tid, int v6)
{
	memset(b, 0, 256);
	b[0] = type;
	b[4] = tid;
	b[8] = 7;
	b[13] = 1 + v6;
	if (v6) {
		memcpy(b + 14, "\x20\x01\x0d\xb8", 4); b[29] = 1;
		memcpy(b + 30, "\x20\x01\x0d\xb8", 4); b[45] = 9;
	} else {
		memcpy(b + 14, "\xc0\x00\x02\x07", 4);
		memcpy(b + 30, "\xc6\x33\x64\x09", 4);
	}
	b[46] = 50010 & 255; b[47] = 50010 >> 8;
	b[48] = 49170 & 255; b[49] = 49170 >> 8;
	b[50] = 40; b[51] = 5;
	return 56;
}

static void test_imsa(void)
{
	uint8_t b[4096];
	struct imsa_message m;
	size_t n;

	for (int v6 = 0; v6 < 2; v6++)
		for (int type = 1; type <= 5; type += 4) {
			n = block(b, type, 31, v6);
			CHECK(!imsa_decode(b, n, &m) && m.type == (enum imsa_type)type && m.tid == 31 && m.filter.ipv6 == v6);
			CHECK(m.filter.local_port == 50010 && m.filter.remote_port == 49170 && m.filter.dscp == 40 && m.filter.priority == 5);
			CHECK(m.filter.local[v6 ? 15 : 3] == (v6 ? 1 : 7) && m.filter.remote[v6 ? 15 : 3] == 9);
			CHECK(imsa_decode(b, n - 1, &m));
			b[4] = 32;
			CHECK(imsa_decode(b, n, &m));
			b[4] = 0; b[13] = 0;
			CHECK(imsa_decode(b, n, &m));
			block(b, type, 0, v6); b[46] = b[47] = 0;
			CHECK(imsa_decode(b, n, &m));
			block(b, type, 0, v6); memset(b + 30, 0, 16);
			CHECK(imsa_decode(b, n, &m));
		}
	/* what is behind an IPv4 address does not matter */
	n = block(b, 1, 0, 0); b[20] = 0xa5;
	CHECK(!imsa_decode(b, n, &m) && !m.filter.local[6]);
	n = block(b, 0x80, 2, 0); b[56] = 20; b[60] = 0x80;
	CHECK(!imsa_decode(b, 80, &m) && m.tid == 2 && m.len == 20 && m.data == b + 60);
	CHECK(!imsa_decode(b, 83, &m) && m.len == 20);
	CHECK(imsa_decode(b, 79, &m) && imsa_decode(b, 59, &m));
	b[59] = 0xff;
	CHECK(imsa_decode(b, 80, &m));
	memset(b, 0, 16); b[0] = 4; b[4] = 3; b[8] = 3;
	CHECK(!imsa_decode(b, 12, &m) && m.type == IMSA_END && m.tid == 3 && imsa_decode(b, 11, &m));
	memset(b, 0, 16); b[0] = 7;
	CHECK(!imsa_decode(b, 4, &m) && m.type == IMSA_RESET && imsa_decode(b, 3, &m));
	b[0] = 0x81;
	CHECK(imsa_decode(b, 16, &m));

	CHECK(imsa_answer(b, IMSA_HERE, 0) == 4 && !memcmp(b, "\x08\0\0\0", 4));
	CHECK(imsa_answer(b, IMSA_STARTED, 5) == 12 && !memcmp(b, "\x02\0\0\0\x05\0\0\0\x05\0\0\0", 12));
	memset(b, 0xa5, 64); b[12] = 0x80; b[13] = 104;
	CHECK(imsa_received(b, 5, 45) == 57 && !memcmp(b, "\x81\0\0\0\x05\0\0\0\x2d\0\0\0\x80\x68", 14));
	b[12] = 0x80;
	CHECK(imsa_received(b, 5, 1088) == 1100 && !imsa_received(b, 5, 1089) && !imsa_received(b, 32, 45) && !imsa_received(b, 5, 11));
	b[12] = 0x40;
	CHECK(!imsa_received(b, 5, 45));
	b[12] = 0x81; b[13] = 201;
	CHECK(imsa_received(b, 5, 8) == 20 && !imsa_received(b, 5, 7));
	b[12] = 0x8f; b[13] = 104;	/* more sources than there is room for */
	CHECK(!imsa_received(b, 5, 45) && imsa_received(b, 5, 72));
}

/* ---- tunnels ---- */

static char modem[4096], tunnel[4096], logged[65536];

static void add(char *to, size_t size, const char *text)
{
	strncat(to, text, size - strlen(to) - 1);
	strncat(to, "|", size - strlen(to) - 1);
}
static void to_modem(void *ctx, const char *line) { (void)ctx; add(modem, sizeof(modem), line); }
static void to_tunnel(void *ctx, unsigned int sim, const char *text) { (void)ctx; (void)sim; add(tunnel, sizeof(tunnel), text); }
static void to_log(void *ctx, const char *text) { (void)ctx; add(logged, sizeof(logged), text); }
static const struct woa_io io = { .modem = to_modem, .tunnel = to_tunnel, .log = to_log };
static struct woa w;

/* 1 if this was written since the last time, and nothing else */
static int said(char *what, const char *want)
{
	int good = !strcmp(what, want);

	if (!good)
		printf("     got  %s\n     want %s\n", what, want);
	*what = 0;
	return good;
}
#define MODEM(want) CHECK(said(modem, want))
#define TUNNEL(want) CHECK(said(tunnel, want))
static uint64_t now = 1000;
static void asks(const char *line) { woa_read(&w, line, strlen(line) + 1, now); }
static int tells(unsigned int sim, const char *keys)
{
	char text[512];

	snprintf(text, sizeof(text), "imsd-tunnel 1 tunnel %u 12345\n%s", sim + 1, keys);
	return woa_message(&w, sim, text, strlen(text));
}

static void ready(void)
{
	woa_init(&w, &io);
	woa_modem(&w, 1);
	MODEM("");			/* nobody builds tunnels */
	asks("wostatusget=0");
	MODEM("");
	woa_connected(&w, 0);
	TUNNEL("imsd-tunnel 1 hello 1 0\n|");
	MODEM("wostatusget=1|");
	woa_connected(&w, 1);
	TUNNEL("imsd-tunnel 1 hello 2 0\n|");
	MODEM("");
	asks("wostatusget=0");
	MODEM("wostatusget:0,0|");
	asks("wostatusget:1,0");
	MODEM("");
}

#define ATTACH(sim) asks("woattach=" #sim ",\"ims\",1,\"ccmni3\",3,0,0,0")
#define WANT(slot) "imsd-tunnel 1 request " #slot " 0\nwant=yes\n"
#define DONE(slot) "imsd-tunnel 1 request " #slot " 0\nwant=no\n"

static void test_woa(void)
{
	ready();
	/* a tunnel that nobody has ordered says nothing to the modem */
	CHECK(!tells(1, "state=connecting\n") && !tells(1, "state=up\naddress=192.0.2.9\npcscf=192.0.2.1\ndev=x\nmtu=1280\n"));
	CHECK(!tells(1, "state=suspended\n") && !tells(1, "state=down\nreason=tunnel-lost\nretry=0\n"));
	MODEM("");
	TUNNEL("");

	/* a new connection */
	ATTACH(0);
	TUNNEL(WANT(1) "|");
	CHECK(!tells(0, "state=connecting\n"));
	MODEM("");
	CHECK(!tells(0, "state=up\naddress=192.0.2.7\naddress6=2001:db8::7\nmtu=1300\n"));
	MODEM("+woattach:0,\"ims\",1,0,\"2001:db8::7\",\"192.0.2.7\",\"\",0,1300,0|");
	CHECK(!tells(0, "state=up\naddress=192.0.2.7\naddress6=2001:db8::7\nmtu=1300\n"));
	MODEM("");
	asks("wodpd=0,17");
	CHECK(!tells(0, "state=suspended\n"));
	asks("wodpd=0,18");
	CHECK(!tells(0, "state=suspended\n") && !tells(0, "state=up\naddress=192.0.2.7\naddress6=2001:db8::7\n"));
	MODEM("wodpd:0,17,0|+wooos:0,\"ims\",1,1|wodpd:0,18,1|+wooos:0,\"ims\",1,0|");
	asks("wodetach=0,\"other\",1,0");
	MODEM("wodetach:0,\"other\",1,0|");
	TUNNEL("");
	asks("wodetach=0,\"ims\",1,0");
	TUNNEL(DONE(1) "|");
	MODEM("wodetach:0,\"ims\",1,0|");
	CHECK(!tells(0, "state=down\n"));	/* crossed */
	MODEM("");

	/* the tunnel stands already */
	CHECK(!tells(0, "state=up\naddress=2001:db8::7\n"));		/* the only one it has */
	ATTACH(0);
	TUNNEL(WANT(1) "|");
	MODEM("+woattach:0,\"ims\",1,0,\"2001:db8::7\",\"\",\"\",0,1280,0|");
	CHECK(!tells(0, "state=down\nretry=5\n"));
	MODEM("+wodisconnect:0,\"ims\",1,0,0|");

	/* one that moves, on the other SIM; the interface identifier may be another one */
	asks("wohol=1,\"ims.example\",2,\"ccmni5\",3,0,0,0,\"192.0.2.7\",\"2001:db8::7\"");
	TUNNEL("imsd-tunnel 1 request 2 0\nwant=yes\naddress=192.0.2.7\naddress6=2001:db8::7\n|");
	CHECK(!tells(0, "state=up\naddress=192.0.2.7\n"));		/* the other SIM */
	MODEM("");
	CHECK(!tells(1, "state=up\naddress=192.0.2.7\naddress6=2001:db8::1:7\nmtu=70000\n"));
	MODEM("+wohol:1,\"ims.example\",2,0,\"2001:db8::1:7\",\"192.0.2.7\",\"\",0,1280,0|");
	CHECK(!tells(1, "state=up\naddress=192.0.2.8\naddress6=2001:db8::1:7\n"));	/* another one: it is over */
	MODEM("+wodisconnect:1,\"ims.example\",2,0,0|");
	/* with another address it is not the same connection, and the tunnel goes on without it */
	*tunnel = 0;
	asks("wohol=1,\"ims\",2,\"ccmni5\",2,0,0,0,\"\",\"2001:db8:0:1::7\"");
	TUNNEL("imsd-tunnel 1 request 2 0\nwant=yes\naddress6=2001:db8:0:1::7\n|");
	MODEM("+wohol:1,\"ims\",2,1,0,-1|");
	asks("wohol=1,\"ims\",2,\"ccmni5\",1,0,0,0,\"192.0.2.9\",\"\"");
	MODEM("+wohol:1,\"ims\",2,1,0,-1|");
	CHECK(!tells(1, "state=connecting\n"));
	*tunnel = 0;
	asks("wohol=1,\"ims\",2,\"ccmni5\",1,0,0,0,\"192.0.2.9\",\"\"");
	CHECK(!tells(1, "state=down\nretry=30\n"));
	MODEM("+wohol:1,\"ims\",2,1,0,30|");
	*tunnel = 0;

	/* other connections have no tunnel */
	asks("woattach=0,\"internet\",3,\"ccmni0\",3,0,0,0");
	asks("woattach=0,\"imsnot\",3,\"ccmni0\",3,0,0,0");
	MODEM("+woattach:0,\"internet\",3,1,0,-1|+woattach:0,\"imsnot\",3,1,0,-1|");
	TUNNEL("");

	/* one that does not come */
	CHECK(!tells(0, "state=connecting\n") && !woa_deadline(&w));
	ATTACH(0);
	now += 10000;
	ATTACH(0);			/* again: one answer */
	CHECK(woa_deadline(&w) == now + WOA_PATIENCE);
	*tunnel = 0;
	woa_tick(&w, now + WOA_PATIENCE - 1);
	MODEM("");
	woa_tick(&w, now + WOA_PATIENCE);
	MODEM("+woattach:0,\"ims\",1,1,0,-1|");
	TUNNEL(DONE(1) "|");
	CHECK(!woa_deadline(&w));

	/* the service ends: one is lost, the other one will not come */
	CHECK(!tells(0, "state=up\naddress=192.0.2.7\n"));
	ATTACH(0);
	ATTACH(1);
	*tunnel = *modem = 0;
	woa_gone(&w, 0);
	woa_gone(&w, 1);
	MODEM("+wodisconnect:0,\"ims\",1,0,0|+woattach:1,\"ims\",1,1,0,-1|");
	ATTACH(0);
	MODEM("+woattach:0,\"ims\",1,1,0,-1|");
	TUNNEL("");
	woa_connected(&w, 0);
	TUNNEL("imsd-tunnel 1 hello 1 0\n|");
	MODEM("");		/* the modem knows already that there are tunnels */

	/* the modem starts anew; what it wanted before is over */
	ATTACH(0);
	*tunnel = 0;
	woa_modem(&w, 0);
	TUNNEL(DONE(1) "|");
	woa_modem(&w, 1);
	MODEM("wostatusget=1|");
	ATTACH(0);
	*tunnel = 0;
	asks("woreset=1");
	TUNNEL(DONE(1) "|");
	MODEM("woreset:|");

	/* lines in pieces and several at once; too long ones are left out */
	woa_read(&w, "wostatus", 8, now);
	woa_read(&w, "get=0\0wodpd=0,5\0", 16, now);
	MODEM("wostatusget:0,0|wodpd:0,5,1|");
	for (int i = 0; i < 1000; i++)
		woa_read(&w, "wostatusget=0", 13, now);
	woa_read(&w, "\0wodpd=0,6", 11, now);
	MODEM("wodpd:0,6,1|");
	/* what is none of ours, or wrong */
	asks("wosimimsi=0"); asks("woemset=0,\"a\",\"b\""); asks("nothing"); asks("="); asks("");
	asks("woattach=2,\"ims\",1,\"ccmni3\",1,0,0,0"); asks("woattach=0,\"i\"ms\",1,\"ccmni3\",1,0,0,0"); asks("woattach=0,\"ims");
	asks("woattach=0,\"ims\",1,\"ccmni3\",0,0,0,0"); asks("wohol=0,\"ims\",1,\"ccmni3\",1,0,0,0"); asks("woattach=0,\"ims\",1");
	asks("woattach=0,\"a b\",1,\"ccmni3\",1,0,0,0"); asks("wodetach=0"); asks("wodpd=x,1");
	MODEM("");
	TUNNEL("");
	CHECK(tells(0, "state=up") && tells(0, "state=up\n") && tells(0, "state=\n") && tells(0, "") && tells(0, "state=up\naddress=1.2.3\n"));
	CHECK(woa_message(&w, 0, "a\0b\n", 4) && woa_message(&w, 0, "", 0) && woa_message(&w, 0, "imsd-tunnel 2 tunnel 1 0\nstate=down\n", 36) &&
	      woa_message(&w, 1, "imsd-tunnel 1 tunnel 1 0\nstate=down\n", 36) && !woa_message(&w, 0, "imsd-tunnel 1 hello 1 0\n", 24));

	/* what another process has left */
	{
		struct woa_order left[WOA_SIMS] = { { .state = WOA_UP, .cid = 1, .apn = "ims" }, { .state = WOA_ORDERED, .cid = 3, .moves = 1, .apn = "ims" } };

		woa_left(&w, left);
		MODEM("+wodisconnect:0,\"ims\",1,0,0|+wohol:1,\"ims\",3,1,0,-1|");
		left[0].state = 77;
		strcpy(left[1].apn, "a\"b");
		woa_left(&w, left);
		memset(left, 1, sizeof(left));
		woa_left(&w, left);
		MODEM("");
	}
	/* nothing private is logged */
	CHECK(!strstr(logged, "192.0") && !strstr(logged, "2001") && !strstr(logged, "example"));
}

/* anything at all from both sides */
static void test_noise(void)
{
	static const char *const parts[] = { "wostatusget", "woattach", "wohol", "wodetach", "wodpd", "woreset", "=", ":", "+", ",", "\"", "0", "1", "3",
		"\"ims\"", "\"ccmni3\"", "\"192.0.2.7\"", "\"2001:db8::7\"", "4294967296", "-1", "%s%n", "woattach=0,\"ims\",1,\"ccmni3\",3,0,0,0",
		"wohol=0,\"ims\",1,\"ccmni3\",1,0,0,0,\"192.0.2.7\",\"\"", "wodetach=0,\"ims\",1,0" };
	static const char *const keys[] = { "state=up\n", "state=up\naddress=192.0.2.7\n", "state=down\n", "state=suspended\n", "state=connecting\n",
		"address=192.0.2.8\n", "address6=2001:db8::7\n", "address=\n", "mtu=5\n", "retry=9\n", "state", "=", "\n" };
	uint8_t b[256];
	struct imsa_message m;
	int answers = 0, bad = 0;

	srandom(1);
	ready();
	for (int i = 0; i < 400000; i++) {
		char s[1024] = "";
		int n = random() % 4 ? 1 : random() % 14, state = w.orders[0].state;

		if (random() % 2) {
			while (n--)
				strcat(s, parts[random() % (sizeof(parts) / sizeof(parts[0]))]);
			asks(s);
		} else {
			while (n--)
				strcat(s, keys[random() % (sizeof(keys) / sizeof(keys[0]))]);
			tells(0, s);
		}
		if (random() % 1000 == 0) {
			woa_gone(&w, 0);
			woa_connected(&w, 0);
		}
		now += random() % 3000;
		if (woa_deadline(&w) && now >= woa_deadline(&w))
			woa_tick(&w, now);
		/* an order gets its answer, and a tunnel the modem has does not go without a word */
		answers += !!strstr(modem, "+wo");
		bad += !!strstr(modem, "woreset=") || (state == WOA_UP && w.orders[0].state == WOA_FREE && !*modem);
		*modem = *tunnel = *logged = 0;

		for (size_t j = 0; j < sizeof(b); j++)
			b[j] = random() % 4 ? 0 : random();
		b[0] = random() % 3 ? (random() % 2 ? 0x80 : 1) : random();
		bad += !imsa_decode(b, random() % sizeof(b), &m) && m.type == IMSA_SEND && m.data + m.len > b + sizeof(b);
	}
	CHECK(!bad && answers > 1000);
}

int main(void)
{
	test_imsa();
	test_woa();
	test_noise();
	printf("wlan: %d checks, %d failures\n", checks, failures);
	return !!failures;
}

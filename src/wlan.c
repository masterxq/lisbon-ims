/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * lisbon-wlan: calls over WLAN with the voice in the modem. It carries the RTP packets between /dev/ccci_imsa and the network
 * (imsa.h), and passes the modem's orders for tunnels on /dev/ccci_woa to the service that builds them (woa.h).
 *
 * It is a process of its own because it needs the network, which lisbon-ims must not have, and because nothing depends on it that
 * concerns emergency calls: without it there are no calls over WLAN, and that is all.
 *
 * Packets go only where the modem says, from an address that belongs to a tunnel, and only over the device that has the address: when
 * the tunnel is lost the kernel would send those of a socket that is still open over the WLAN, in the clear. If the address is not
 * there, they go nowhere.
 * What is late is thrown away, as in every network.
 */
#define _GNU_SOURCE
#include "imsa.h"
#include "woa.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

/*
 * The modem takes about a dozen frames out of the queue at once, and leaves what is behind them until something else is written.
 * lisbon-ims writes up to 4 in 10 ms to the same queue.
 */
#define BURST		4
#define BURST_TIME	10	/* ms */
#define WAITING		32	/* packets on the way to the modem */
#define LATE		200	/* ms */
#define FULL_PAUSE	5	/* ms */
#define TRY_AGAIN	1000	/* ms: a filter whose address was not there */

static const char *imsa_device = "/dev/ccci_imsa", *woa_device = "/dev/ccci_woa", *state_device = "/dev/ccci_md1_sta",
		  *tunnel_dir = "/run/imsd-tunnel", *run_dir = "/run/lisbon-wlan", *peer = "imsd";

/* Events of the modem's state, from the kernel; see main.c */
struct state_event {
	long seconds, microseconds;
	int modem, type;
	char reason[32];
};
enum { STATE_HANDSHAKE = 9, STATE_READY = 10 };

static struct flow {
	int used, fd;			/* fd -1: the address is not there (yet) */
	uint64_t again;
	struct imsa_filter f;
	unsigned long sent, unsent, received, refused;
} flows[IMSA_FILTERS];

static struct packet {
	uint64_t when;
	size_t len;
	uint8_t b[IMSA_MAX];
} waiting[WAITING];
static unsigned int first, count;
static uint64_t written[BURST], full_until;
static unsigned int oldest;
static unsigned long late, odd;

static int imsa = -1, woa = -1, state = -1, watch = -1, tunnels[WOA_SIMS] = { -1, -1 };
static uint64_t boot;
static uid_t peer_uid;
static struct woa orders;
static volatile sig_atomic_t stopping;

/* ---- */

static void note(const char *format, ...)
{
	va_list ap;

	va_start(ap, format);
	vfprintf(stderr, format, ap);
	va_end(ap);
	fputc('\n', stderr);
}

static uint64_t now_ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

/* ---- packets ---- */

/*
 * The answers to the modem and the received packets, in this order of arrival. If there is no room, the oldest packet goes,
 * and never an answer as long as there is a packet: the modem waits for it.
 */
static uint8_t *place(size_t len)
{
	struct packet *p;

	if (count == WAITING) {
		unsigned int i = 0;

		while (i < count && waiting[(first + i) % WAITING].b[0] != IMSA_RECEIVED)
			i++;
		for (i %= count; i; i--)	/* the answers before it move up */
			waiting[(first + i) % WAITING] = waiting[(first + i - 1) % WAITING];
		first = (first + 1) % WAITING;
		count--;
		late++;
	}
	p = &waiting[(first + count++) % WAITING];
	p->when = now_ms();
	p->len = len;
	return p->b;
}

static void answer(enum imsa_type type, uint32_t tid)
{
	uint8_t b[IMSA_HEAD];
	size_t len = imsa_answer(b, type, tid);

	memcpy(place(len), b, len);
}

/* Writes what may go now. Returns the time in ms until more may, -1 if nothing waits. */
static int flush(void)
{
	while (count) {
		struct packet *p = &waiting[first];
		uint64_t now = now_ms();
		ssize_t n;

		if (now - p->when > LATE && p->b[0] == IMSA_RECEIVED) {
			late++;
		} else if (now < full_until) {
			return full_until - now;
		} else if (written[oldest] && now <= written[oldest] + BURST_TIME) {
			return written[oldest] + BURST_TIME + 1 - now;
		} else {
			n = write(imsa, p->b, p->len);
			if (n < 0 && (errno == EAGAIN || errno == EBUSY || errno == EINTR || errno == ENOMEM)) {
				full_until = now + FULL_PAUSE;
				return FULL_PAUSE;
			}
			if (n != (ssize_t)p->len)	/* the modem is down: it asks again when it is back */
				odd++;
			written[oldest] = now;
			oldest = (oldest + 1) % BURST;
		}
		first = (first + 1) % WAITING;
		count--;
	}
	return -1;
}

static socklen_t name_of(const struct imsa_filter *f, int remote, struct sockaddr_storage *a)
{
	const uint8_t *address = remote ? f->remote : f->local;
	uint16_t port = htons(remote ? f->remote_port : f->local_port);

	memset(a, 0, sizeof(*a));
	if (f->ipv6) {
		struct sockaddr_in6 *s = (struct sockaddr_in6 *)a;

		s->sin6_family = AF_INET6;
		s->sin6_port = port;
		memcpy(&s->sin6_addr, address, 16);
		return sizeof(*s);
	} else {
		struct sockaddr_in *s = (struct sockaddr_in *)a;

		s->sin_family = AF_INET;
		s->sin_port = port;
		memcpy(&s->sin_addr, address, 4);
		return sizeof(*s);
	}
}

static void mark(struct flow *w)
{
	int class = w->f.dscp << 2, priority = w->f.priority > 6 ? 6 : w->f.priority;

	setsockopt(w->fd, w->f.ipv6 ? IPPROTO_IPV6 : IPPROTO_IP, w->f.ipv6 ? IPV6_TCLASS : IP_TOS, &class, sizeof(class));
	setsockopt(w->fd, SOL_SOCKET, SO_PRIORITY, &priority, sizeof(priority));	/* after the class, which sets it as well */
}

/* Ties the socket to the device that has the address, for good: one of the same name that comes later is another one. */
static int bind_device(int fd, const struct sockaddr_storage *a)
{
	struct ifaddrs *list, *i;
	int err = -1;

	if (getifaddrs(&list))
		return -1;
	for (i = list; i; i = i->ifa_next) {
		const struct sockaddr *b = i->ifa_addr;

		if (!b || b->sa_family != a->ss_family)
			continue;
		if (b->sa_family == AF_INET6
		    ? !memcmp(&((const struct sockaddr_in6 *)b)->sin6_addr, &((const struct sockaddr_in6 *)a)->sin6_addr, 16)
		    : ((const struct sockaddr_in *)b)->sin_addr.s_addr == ((const struct sockaddr_in *)a)->sin_addr.s_addr)
			break;
	}
	if (i)
		err = setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, i->ifa_name, strlen(i->ifa_name) + 1);
	else
		errno = EADDRNOTAVAIL;
	freeifaddrs(list);
	return err;
}

static int device_gone(int fd)
{
	char name[IFNAMSIZ];
	socklen_t len = sizeof(name);

	return getsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, name, &len) < 0;
}

static void open_flow(unsigned int tid)
{
	struct flow *w = &flows[tid];
	struct sockaddr_storage a;
	socklen_t len = name_of(&w->f, 0, &a);

	w->fd = socket(a.ss_family, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	if (w->fd >= 0 && (bind_device(w->fd, &a) || bind(w->fd, (struct sockaddr *)&a, len))) {
		int e = errno;

		close(w->fd);
		w->fd = -1;
		if (!w->again)
			note("flow %u: %s", tid, strerror(e));
	}
	w->again = now_ms() + TRY_AGAIN;
	if (w->fd >= 0)
		mark(w);
}

static void close_flow(unsigned int tid)
{
	struct flow *w = &flows[tid];

	if (!w->used)
		return;
	if (w->fd >= 0)
		close(w->fd);
	note("flow %u: %lu packets sent, %lu not, %lu received, %lu from elsewhere", tid, w->sent, w->unsent, w->received, w->refused);
	*w = (struct flow){ .fd = -1 };
}

/* as the modem wants it; a socket stays if only the other side is a new one */
static void set_flow(unsigned int tid, const struct imsa_filter *f)
{
	struct flow *w = &flows[tid];

	if (w->used && !memcmp(&w->f, f, sizeof(*f)))
		return;
	if (w->used && w->fd >= 0 && (w->f.ipv6 != f->ipv6 || w->f.local_port != f->local_port || memcmp(w->f.local, f->local, 16))) {
		close(w->fd);
		w->fd = -1;
	}
	w->used = 1;
	w->f = *f;
	w->again = 0;
	if (w->fd >= 0)
		mark(w);
	else
		open_flow(tid);
}

static void send_packet(const struct imsa_message *m)
{
	struct flow *w = &flows[m->tid];
	struct sockaddr_storage a;
	socklen_t len;

	/* the block comes with every packet, so a new process goes on where the last one was */
	set_flow(m->tid, &m->filter);
	if (w->fd < 0 && now_ms() >= w->again)
		open_flow(m->tid);
	len = name_of(&w->f, 1, &a);
	if (w->fd >= 0 && imsa_is_rtp(m->data, m->len) && sendto(w->fd, m->data, m->len, MSG_NOSIGNAL, (struct sockaddr *)&a, len) == (ssize_t)m->len) {
		w->sent++;
	} else {
		w->unsent++;
		if (w->fd >= 0 && device_gone(w->fd)) {	/* a new tunnel can have the same address */
			note("flow %u: the tunnel is gone", m->tid);
			close(w->fd);
			w->fd = -1;
		}
	}
}

static void serve_imsa(void)
{
	uint8_t b[4096];
	struct imsa_message m;

	for (int i = 0; i < 32; i++) {
		ssize_t n = read(imsa, b, sizeof(b));

		if (n <= 0)
			return;
		if (imsa_decode(b, n, &m)) {
			if (!odd++)
				note("a message of the modem about voice cannot be read: type %u, %zd bytes", b[0], n);
			continue;
		}
		switch (m.type) {
		case IMSA_START:
			set_flow(m.tid, &m.filter);
			answer(IMSA_STARTED, m.tid);
			break;
		case IMSA_CHANGE:
			set_flow(m.tid, &m.filter);
			answer(IMSA_CHANGED, m.tid);
			break;
		case IMSA_END:
			close_flow(m.tid);
			answer(IMSA_ENDED, m.tid);
			break;
		case IMSA_RESET:
			for (int t = 0; t < IMSA_FILTERS; t++)
				close_flow(t);
			answer(IMSA_HERE, 0);
			break;
		case IMSA_SEND:
			send_packet(&m);
			break;
		default:
			break;
		}
	}
}

/* The other side may send from another port, but not from another address. */
static void receive(unsigned int tid)
{
	struct flow *w = &flows[tid];

	for (int i = 0; i < 8; i++) {
		uint8_t b[IMSA_HEAD + 2048];
		struct sockaddr_storage a;
		socklen_t len = sizeof(a);
		ssize_t n = recvfrom(w->fd, b + IMSA_HEAD, sizeof(b) - IMSA_HEAD, 0, (struct sockaddr *)&a, &len);
		const void *from = w->f.ipv6 ? (void *)&((struct sockaddr_in6 *)&a)->sin6_addr : (void *)&((struct sockaddr_in *)&a)->sin_addr;
		size_t all;

		if (n < 0 && errno != ECONNREFUSED && errno != EHOSTUNREACH && errno != ENETUNREACH)
			return;
		if (n < 0)
			continue;
		all = memcmp(from, w->f.remote, w->f.ipv6 ? 16 : 4) ? 0 : imsa_received(b, tid, n);
		if (!all) {
			w->refused++;
			continue;
		}
		w->received++;
		memcpy(place(all), b, all);
	}
}

/* ---- tunnels ---- */

static void keep_tunnels(void)
{
	char path[256];
	int fd;

	snprintf(path, sizeof(path), "%s/tunnels", run_dir);
	fd = open(path, O_WRONLY | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
	if (fd < 0)
		return;
	if (pwrite(fd, &boot, sizeof(boot), 0) != sizeof(boot) ||
	    pwrite(fd, orders.orders, sizeof(orders.orders), sizeof(boot)) != sizeof(orders.orders))
		note("%s: %s", path, strerror(errno));
	close(fd);
}

static void left_tunnels(void)
{
	struct woa_order left[WOA_SIMS];
	uint64_t its;
	char path[256];
	int fd;

	snprintf(path, sizeof(path), "%s/tunnels", run_dir);
	fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
	if (fd < 0)
		return;
	if (read(fd, &its, sizeof(its)) == sizeof(its) && its == boot && boot && read(fd, left, sizeof(left)) == sizeof(left))
		woa_left(&orders, left);
	close(fd);
}

static void order_line(void *ctx, const char *text)
{
	size_t len = strlen(text) + 1;

	(void)ctx;
	for (int i = 0; woa >= 0 && i < 20; i++) {
		if (write(woa, text, len) == (ssize_t)len)
			return;
		if (errno != EAGAIN && errno != EBUSY && errno != EINTR && errno != ENOMEM)
			break;
		usleep(FULL_PAUSE * 1000);
	}
	note("the modem takes no answer about tunnels");
}

static void order_tunnel(void *ctx, unsigned int sim, const char *text)
{
	size_t len = strlen(text);

	(void)ctx;
	if (tunnels[sim] >= 0 && send(tunnels[sim], text, len, MSG_NOSIGNAL | MSG_DONTWAIT) != (ssize_t)len)
		note("sim%u: the tunnel service does not listen", sim + 1);
}

static void order_log(void *ctx, const char *text)
{
	(void)ctx;
	note("%s", text);
}

/* The service has a socket there as long as it runs, so there is nothing to ask for again and again. */
static void find_tunnel(unsigned int sim)
{
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	struct ucred who;
	socklen_t len = sizeof(who);
	int fd;

	if (tunnels[sim] >= 0 || snprintf(a.sun_path, sizeof(a.sun_path), "%s/sim%u", tunnel_dir, sim + 1) >= (int)sizeof(a.sun_path))
		return;
	fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	if (fd < 0)
		return;
	if (connect(fd, (struct sockaddr *)&a, sizeof(a)) || getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &who, &len) || who.uid != peer_uid) {
		close(fd);
		return;
	}
	tunnels[sim] = fd;
	note("sim%u: the tunnel service is there", sim + 1);
	woa_connected(&orders, sim);
}

static void hear_tunnel(unsigned int sim)
{
	char b[WOA_LINE + 1];
	ssize_t n;

	for (int i = 0; i < 32 && tunnels[sim] >= 0; i++) {
		n = recv(tunnels[sim], b, sizeof(b), MSG_DONTWAIT);
		if (n < 0 && (errno == EAGAIN || errno == EINTR))
			return;
		if (n > 0 && !woa_message(&orders, sim, b, n))
			continue;
		note("sim%u: the tunnel service %s", sim + 1, n > 0 ? "said something that cannot be read: closed" : "is gone");
		close(tunnels[sim]);
		tunnels[sim] = -1;
		woa_gone(&orders, sim);
		if (n <= 0)
			find_tunnel(sim);		/* a new one may be there already */
	}
}

static void serve_woa(void)
{
	char b[4096];
	ssize_t n;

	for (int i = 0; i < 32 && (n = read(woa, b, sizeof(b))) > 0; i++) {
		woa_read(&orders, b, n, now_ms());
		explicit_bzero(b, sizeof(b));	/* identities and keys may be among it */
	}
}

/* ---- */

static int modem_state(uint64_t *start)
{
	struct state_event ev;
	int any = 0;

	while (read(state, &ev, sizeof(ev)) == sizeof(ev)) {
		if (ev.type < STATE_HANDSHAKE)
			continue;
		any = 1;
		*start = ev.type == STATE_READY ? (uint64_t)ev.seconds * 1000000 + ev.microseconds : 0;
	}
	return any;
}

static void begin(void)
{
	first = count = 0;
	for (int t = 0; t < IMSA_FILTERS; t++)
		close_flow(t);
	if (boot)
		answer(IMSA_HERE, 0);
}

static int open_port(const char *path, int flags)
{
	int fd = -1;

	/* the last user may be on its way out */
	for (int i = 0; i < 50 && (fd = open(path, flags | O_NONBLOCK | O_CLOEXEC)) < 0 && errno == EBUSY; i++)
		usleep(100000);
	if (fd < 0)
		note("%s: %s", path, strerror(errno));
	return fd;
}

static void on_signal(int number)
{
	(void)number;
	stopping = 1;
}

static int serve(const sigset_t *mask)
{
	struct woa_order kept[WOA_SIMS];

	memcpy(kept, orders.orders, sizeof(kept));
	while (!stopping) {
		struct pollfd p[4 + WOA_SIMS + IMSA_FILTERS] = { { .fd = state, .events = POLLIN }, { .fd = imsa, .events = POLLIN },
			{ .fd = woa, .events = POLLIN }, { .fd = watch, .events = POLLIN } };
		struct pollfd *pt = p + 4, *pf = pt + WOA_SIMS;
		int wait = flush();
		uint64_t start = boot, by = woa_deadline(&orders), now = now_ms();
		struct timespec t;
		char event[4096];

		if (by && (wait < 0 || by < now + wait))
			wait = by > now ? by - now : 0;
		t = (struct timespec){ .tv_sec = wait / 1000, .tv_nsec = wait % 1000 * 1000000l };
		for (int i = 0; i < WOA_SIMS; i++)
			pt[i] = (struct pollfd){ .fd = tunnels[i], .events = POLLIN };
		for (int i = 0; i < IMSA_FILTERS; i++)
			pf[i] = (struct pollfd){ .fd = flows[i].used ? flows[i].fd : -1, .events = POLLIN };
		if (ppoll(p, 4 + WOA_SIMS + IMSA_FILTERS, wait < 0 ? NULL : &t, mask) < 0)
			continue;
		if ((p[1].revents | p[2].revents) & (POLLERR | POLLHUP | POLLNVAL)) {
			note("the ports are of no use any more");
			return 1;
		}
		if (p[0].revents && modem_state(&start) && start != boot) {
			boot = start;
			note(boot ? "the modem has started" : "the modem has stopped");
			begin();
			woa_modem(&orders, !!boot);
		}
		if (p[1].revents)
			serve_imsa();
		for (int i = 0; i < IMSA_FILTERS; i++)
			if (pf[i].revents && flows[i].used && flows[i].fd == pf[i].fd)
				receive(i);
		if (p[2].revents)
			serve_woa();
		for (int i = 0; i < WOA_SIMS; i++)
			if (pt[i].revents)
				hear_tunnel(i);
		woa_tick(&orders, now_ms());
		if (p[3].revents) {
			while (read(watch, event, sizeof(event)) > 0)
				;
			for (int i = 0; i < WOA_SIMS; i++)
				find_tunnel(i);
		}
		if (memcmp(kept, orders.orders, sizeof(kept))) {
			memcpy(kept, orders.orders, sizeof(kept));
			keep_tunnels();
		}
	}
	return 0;
}

int main(int argc, char **argv)
{
	static const struct { const char *name; const char **value; } options[] = {
		{ "--imsa", &imsa_device }, { "--woa", &woa_device }, { "--state", &state_device }, { "--tunnels", &tunnel_dir },
		{ "--run", &run_dir }, { "--peer", &peer },
	};
	static const struct woa_io io = { .modem = order_line, .tunnel = order_tunnel, .log = order_log };
	struct sigaction act = { .sa_handler = on_signal };
	struct passwd *pw;
	sigset_t blocked, open_;
	int status;

	for (int i = 1; i < argc; i++) {
		size_t o = 0;

		while (o < sizeof(options) / sizeof(options[0]) && strcmp(argv[i], options[o].name))
			o++;
		if (o == sizeof(options) / sizeof(options[0]) || ++i == argc) {
			fprintf(stderr, "usage: lisbon-wlan [--imsa FILE] [--woa FILE] [--state FILE] [--tunnels DIRECTORY] [--run DIRECTORY] [--peer ACCOUNT]\n");
			return 2;
		}
		*options[o].value = argv[i];
	}
	setvbuf(stderr, NULL, _IOLBF, 0);
	umask(0077);
	pw = getpwnam(peer);
	if (!pw) {
		note("there is no account %s", peer);
		return 1;
	}
	peer_uid = pw->pw_uid;
	sigemptyset(&blocked);
	sigaddset(&blocked, SIGTERM);
	sigaddset(&blocked, SIGINT);
	sigprocmask(SIG_BLOCK, &blocked, &open_);
	sigaction(SIGTERM, &act, NULL);
	sigaction(SIGINT, &act, NULL);

	for (int i = 0; i < IMSA_FILTERS; i++)
		flows[i].fd = -1;
	woa_init(&orders, &io);
	state = open_port(state_device, O_RDONLY);
	woa = open_port(woa_device, O_RDWR);
	imsa = open_port(imsa_device, O_RDWR);
	if (state < 0 || imsa < 0 || woa < 0)
		return 1;
	modem_state(&boot);
	if (boot) {
		begin();
		left_tunnels();
	}
	keep_tunnels();
	watch = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
	if (watch < 0 || inotify_add_watch(watch, tunnel_dir, IN_CREATE | IN_MOVED_TO | IN_ATTRIB) < 0)
		note("%s: %s", tunnel_dir, strerror(errno));
	for (int i = 0; i < WOA_SIMS; i++)
		find_tunnel(i);

	status = serve(&open_);
	/* the modem must not count on tunnels nobody looks after */
	if (boot && !status)
		for (int i = 0; i < WOA_SIMS; i++)
			woa_gone(&orders, i);
	keep_tunnels();
	for (int i = 0; i < IMSA_FILTERS; i++)
		close_flow(i);
	if (late || odd)
		note("%lu packets too late for the modem, %lu messages of no use", late, odd);
	return status;
}

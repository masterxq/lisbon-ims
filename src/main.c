/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * lisbon-ims: the only user of /dev/ccci_imsc, between imsd and the modem.
 *
 * Two processes. The worker reads the port, has the sockets for imsd and the state of both slots. The guard has the port
 * open as well and does nothing with it as long as the worker lives. If that ends or hangs, the guard makes sure that it is
 * gone, takes everything back from the modem (ims_rescue()), goes on answering what the modem asks, and starts a new
 * worker. If both are gone, the service manager runs `lisbon-ims --rescue`, which does the same once with a new port. What
 * the modem was told is noted in a file in /run, before it is told.
 *
 * As long as imsd has no registration to offer, the port is only open and the modem hears nothing.
 *
 * Timers run on CLOCK_MONOTONIC and wake nobody: the modem and the network wake the phone by themselves.
 */
#define _GNU_SOURCE
#include "slot.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define HANG_LIMIT	3	/* s: the worker handles what has come far faster */
#define UNREAD_LIMIT	1500	/* ms: so long may a frame wait in the port */
#define WRITE_LIMIT	500	/* ms: so long the modem's queue may be full */
#define WRITE_PAUSE	5	/* ms */
/*
 * The modem takes about a dozen frames out of the port at once. What is behind them stays there, with no error on either side,
 * until something else is written. So it gets a few at a time: at most BURST within BURST_TIME.
 */
#define BURST		4
#define BURST_TIME	10	/* ms */
#define ANSWER_TIME	10	/* ms: it takes 1 to 5 */
#define STOP_LIMIT	2000	/* ms: the worker's orderly end */
#define RESTART_LAST	60000	/* ms */
#define STOPS_FORGOTTEN	3600000	/* ms */

#define KEEP_MAGIC	0x6c696d73u
#define KEEP_VERSION	1u

/* shared by both processes, and kept until the phone is switched off */
struct keep {
	uint32_t magic, version;
	uint64_t boot;			/* the modem's start this is about, 0 none */
	uint32_t reads;
	uint32_t stops;			/* of the modem while it knew something of us */
	uint64_t stopped;		/* the last one, ms */
	struct ims_keep slot[SLOTS];
	uint8_t frame[4096];		/* the last one that was read, until it is handled */
};

/* Events of the modem's state, from the kernel. The last one comes first when the device is opened. */
struct state_event {
	long seconds, microseconds;
	int modem, type;
	char reason[32];
};
enum { STATE_HANDSHAKE = 9, STATE_READY = 10 };	/* smaller ones are requests, larger ones: stopped, crashed */

static const char *device = "/dev/ccci_imsc", *state_device = "/dev/ccci_md1_sta", *socket_dir = "/run/imsd-media",
		  *run_dir = "/run/lisbon-ims", *peer = "imsd";

static struct keep *keep;
static int port = -1, state = -1;
static volatile sig_atomic_t stopping, child_ended;

/* ---- */

static void note(const char *format, ...)
{
	va_list ap;

	va_start(ap, format);
	vfprintf(stderr, format, ap);
	va_end(ap);
	fputc('\n', stderr);
}

static void log_slot(void *ctx, unsigned int slot, const char *text)
{
	(void)ctx;
	note("sim%u: %s", slot + 1, text);
}

static uint64_t now_ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

/* with these signals let in, which are blocked otherwise; -1: without a limit */
static void wait_ms(struct pollfd *p, int n, int ms, const sigset_t *mask)
{
	struct timespec t = { .tv_sec = ms / 1000, .tv_nsec = ms % 1000 * 1000000l };

	if (ppoll(p, n, ms < 0 ? NULL : &t, mask) < 0)
		for (int i = 0; i < n; i++)
			p[i].revents = 0;
}

static int readable(int fd, int ms)
{
	struct pollfd p = { .fd = fd, .events = POLLIN };

	return fd >= 0 && poll(&p, 1, ms) == 1 && p.revents & POLLIN;
}

/* ---- the modem ---- */

/* Reads what has happened to it. Returns 1 if there was something; *boot tells its start from every other one, 0: down. */
static int modem_state(uint64_t *boot)
{
	struct state_event ev;
	int any = 0;

	while (state >= 0 && read(state, &ev, sizeof(ev)) == sizeof(ev)) {
		if (ev.type < STATE_HANDSHAKE)
			continue;
		any = 1;
		*boot = ev.type == STATE_READY ? (uint64_t)ev.seconds * 1000000 + ev.microseconds : 0;
	}
	return any;
}

/* -1: there is none, 0: it does not say, 1: *boot is known */
static int open_state(uint64_t *boot)
{
	*boot = 0;
	if (state >= 0)
		close(state);
	state = open(state_device, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	if (state < 0) {
		note("%s: %s", state_device, strerror(errno));
		return -1;
	}
	return modem_state(boot);
}

static uint64_t written[BURST];		/* ms, the last ones; [oldest] is the first of them */
static unsigned int oldest;

/*
 * The device takes whole frames. A modem that has just started anew must not get what was meant for the last one. The port does not
 * tell poll() whether there is room, so all that helps is to try again.
 */
static int port_ready(void *ctx, int attempt)
{
	uint64_t now = now_ms(), next = written[oldest] + BURST_TIME + 1;

	(void)ctx;
	if (attempt * WRITE_PAUSE >= WRITE_LIMIT) {
		note("the port takes no message: full");
		return -1;
	}
	if (attempt)
		usleep(WRITE_PAUSE * 1000);
	else if (now >= written[oldest] && now < next)
		usleep((next - now) * 1000);
	return readable(state, 0) ? -1 : 0;
}

static int port_unread(void *ctx)
{
	(void)ctx;
	return readable(port, ANSWER_TIME);
}

static int write_port(void *ctx, const uint8_t frame[IMSC_FRAME_MAX])
{
	ssize_t n = write(port, frame, IMSC_FRAME_MAX);

	(void)ctx;
	if (n == IMSC_FRAME_MAX) {
		written[oldest] = now_ms();
		oldest = (oldest + 1) % BURST;
		return 0;
	}
	if (n < 0 && (errno == EAGAIN || errno == EBUSY || errno == EINTR || errno == ENOMEM))
		return 1;
	note("the port takes no message: %s", n >= 0 ? "too short" : strerror(errno));
	return -1;
}

static void frame_state(enum ims_frame state)
{
	for (int i = 0; i < SLOTS; i++)
		__atomic_store_n(&keep->slot[i].frame, state, __ATOMIC_SEQ_CST);
}

/* The next frame into keep->frame, see slot.h; frame_done() has to follow. *slot is SLOTS if it is for none. */
static ssize_t read_port(unsigned int *slot)
{
	const uint8_t *f = keep->frame;
	ssize_t n;

	memset(keep->frame, 0, IMSC_FRAME_MIN);
	frame_state(IMS_FRAME_READ);
	n = read(port, keep->frame, sizeof(keep->frame));
	__atomic_add_fetch(&keep->reads, 1, __ATOMIC_SEQ_CST);
	*slot = n >= IMSC_FRAME_MIN && !f[9] && !f[10] && !f[11] && f[8] < SLOTS ? f[8] : SLOTS;
	return n;
}

static void frame_done(void)
{
	frame_state(IMS_FRAME_NONE);
	explicit_bzero(keep->frame, sizeof(keep->frame));	/* numbers */
}

static const struct ims_io guard_io;

/* the frame another one has read and perhaps not handled */
static void resume_frame(void)
{
	const uint8_t *f = keep->frame;
	size_t len = IMSC_FRAME_MIN + (f[16] | (size_t)f[17] << 8);
	unsigned int slot = f[8];

	for (int i = 0; i < SLOTS; i++)
		if (keep->slot[i].frame == IMS_FRAME_NOTING || (unsigned int)i == slot)
			ims_keep_resume(&keep->slot[i], i, &guard_io, f, len < sizeof(keep->frame) ? len : sizeof(keep->frame));
	frame_done();
}

static const struct ims_io guard_io = { .ready = port_ready, .unread = port_unread, .write = write_port, .log = log_slot };

/* What was in the port when the modem started anew says nothing about the new one. Unless it is from that already: the answer
 * to a conflict does no harm to one that has not asked, without it an emergency call would wait. */
static void discard(void)
{
	struct imsc_event ev;
	unsigned int slot;
	ssize_t len;
	int n = 0;

	for (; n < 1000 && (len = read_port(&slot)) > 0; n++)
		if (slot < SLOTS && !imsc_decode(IMSC_FROM_MODEM, keep->frame, len, &ev) && ev.type == IMSC_CONFLICT)
			ims_keep_add(&keep->slot[slot], slot, &guard_io, keep->frame, len);
	frame_done();
	if (n)
		note("%d old messages of the modem thrown away", n);
}

/*
 * A modem that stops may do so because of what it is told here, and while it starts there are no calls at all. The first time it
 * is told the same again at once, then later and later, and at last not before the phone is started anew: calls stay with the
 * modem alone.
 */
static uint64_t hold_until(void)
{
	return keep->stops < 2 ? 0 : keep->stops == 2 ? keep->stopped + 60000 : keep->stops == 3 ? keep->stopped + 600000 : UINT64_MAX;
}

static void forget(uint64_t boot)
{
	if (keep->boot && boot != keep->boot && (keep->slot[0].live || keep->slot[1].live)) {
		uint64_t now = now_ms();

		if (now - keep->stopped > STOPS_FORGOTTEN)
			keep->stops = 0;
		keep->stops++;
		keep->stopped = now;
		note("the modem stopped while it had calls or a registration of ours, time %u; %s", keep->stops,
		     keep->stops < 2 ? "once more" : keep->stops == 2 ? "again in a minute" : keep->stops == 3 ? "again in 10 minutes" :
		     "not again before the phone is started anew");
	}
	for (int i = 0; i < SLOTS; i++) {
		__atomic_store_n(&keep->slot[i].note, IMS_NOTE_CLEAR, __ATOMIC_SEQ_CST);
		__atomic_store_n(&keep->slot[i].live, 0, __ATOMIC_SEQ_CST);
		__atomic_store_n(&keep->slot[i].writing, 0, __ATOMIC_SEQ_CST);
	}
	frame_done();
	__atomic_store_n(&keep->boot, boot, __ATOMIC_SEQ_CST);
}

/* Takes back what is left, for as long as nobody else does. Returns 0 if there is nothing left. */
static int take_back(int closed)
{
	int left = 0;

	for (int i = 0; i < 20; i++) {
		for (int j = 0; j < 100 && readable(port, 0); j++) {
			unsigned int slot;
			ssize_t n = read_port(&slot);

			if (slot < SLOTS)
				ims_keep_add(&keep->slot[slot], slot, &guard_io, keep->frame, n);
			frame_done();
			if (n <= 0)
				break;
		}
		left = 0;
		for (int j = 0; j < SLOTS; j++)
			if (ims_keep_needed(&keep->slot[j]))
				left |= ims_keep_rescue(&keep->slot[j], j, &guard_io, closed);
		if (left <= 0)
			break;
	}
	return left;
}

/* ---- the worker ---- */

static struct ims_slot *slots[SLOTS];
static int listening[SLOTS] = { -1, -1 }, connected[SLOTS] = { -1, -1 }, broken[SLOTS];
static uid_t peer_uid;

/* Whatever hangs ends here: the default action of the signal is the end of the process, and the guard takes over. */
static void busy(int on)
{
	struct itimerval t = { .it_value.tv_sec = on ? HANG_LIMIT : 0 };

	setitimer(ITIMER_REAL, &t, NULL);
}

static void tell_imsd(void *ctx, unsigned int slot, const char *text, size_t len)
{
	(void)ctx;
	if (connected[slot] >= 0 && send(connected[slot], text, len, MSG_NOSIGNAL | MSG_DONTWAIT) != (ssize_t)len)
		broken[slot] = 1;
}

/* imsd waits for a socket to appear there and tries it once: so it has to listen before it does */
static int offer(unsigned int slot)
{
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	char path[sizeof(a.sun_path)];
	int fd;

	if (snprintf(path, sizeof(path), "%s/sim%u", socket_dir, slot + 1) >= (int)sizeof(path) ||
	    snprintf(a.sun_path, sizeof(a.sun_path), "%s/.new%u", socket_dir, slot + 1) >= (int)sizeof(a.sun_path))
		return -1;
	fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	if (fd < 0)
		return -1;
	unlink(a.sun_path);
	if (bind(fd, (struct sockaddr *)&a, sizeof(a)) || chmod(a.sun_path, 0660) || listen(fd, 4) || rename(a.sun_path, path)) {
		note("%s: %s", path, strerror(errno));
		close(fd);
		return -1;
	}
	return fd;
}

static void take_connection(unsigned int slot)
{
	int fd = accept4(listening[slot], NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);
	struct ucred who;
	socklen_t len = sizeof(who);
	char refuse[64];

	if (fd < 0)
		return;
	if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &who, &len) || who.uid != peer_uid) {
		note("sim%u: a connection of uid %d was refused", slot + 1, (int)who.uid);
		close(fd);
		return;
	}
	if (connected[slot] >= 0) {
		len = snprintf(refuse, sizeof(refuse), "imsd-media 1 refuse %u 0\nreason=busy\n", slot + 1);
		send(fd, refuse, len, MSG_NOSIGNAL | MSG_DONTWAIT);
		while (recv(fd, refuse, sizeof(refuse), MSG_DONTWAIT) > 0)
			;	/* something unread would make an error of it on the other side */
		close(fd);
		return;
	}
	connected[slot] = fd;
	broken[slot] = 0;
	log_slot(NULL, slot, "imsd is there");
	slot_connected(slots[slot]);
}

static void drop_connection(unsigned int slot, const char *why)
{
	if (connected[slot] < 0)
		return;
	log_slot(NULL, slot, why);
	close(connected[slot]);
	connected[slot] = -1;
	slot_gone(slots[slot], now_ms());
}

static void hear(unsigned int slot)
{
	char text[MESSAGE_MAX + 1];
	ssize_t n;

	for (int i = 0; i < 32 && connected[slot] >= 0; i++) {
		n = recv(connected[slot], text, sizeof(text), MSG_DONTWAIT);
		if (n < 0 && (errno == EAGAIN || errno == EINTR))
			return;
		if (n <= 0)
			drop_connection(slot, "imsd is gone");
		else if (slot_message(slots[slot], text, n, now_ms()))
			drop_connection(slot, "imsd said something that cannot be read: closed");
		explicit_bzero(text, sizeof(text));	/* numbers and identities */
	}
}

static void serve_modem(void)
{
	unsigned int slot;
	ssize_t n;

	/* not all at once: between them the modem may start anew */
	for (int i = 0; i < 16 && !readable(state, 0) && readable(port, 0); i++) {
		n = read_port(&slot);
		if (slot < SLOTS)
			slot_frame(slots[slot], keep->frame, n, now_ms());
		frame_done();
		if (n <= 0)
			break;
	}
}

static int worker(void)
{
	struct ims_io io = { .ready = port_ready, .unread = port_unread, .write = write_port, .tell = tell_imsd, .log = log_slot };
	struct passwd *pw = getpwnam(peer);
	uint64_t boot;
	sigset_t none;

	if (!pw) {
		note("there is no account %s", peer);
		return 1;
	}
	peer_uid = pw->pw_uid;
	/* one of its own: the events are handed out once for each time it was opened */
	state = -1;
	if (open_state(&boot) < 0)
		return 1;
	for (int i = 0; i < SLOTS; i++) {
		slots[i] = slot_new(i, &keep->slot[i], &io);
		listening[i] = offer(i);
		if (!slots[i] || listening[i] < 0)
			return 1;
	}
	slot_share(slots[0], slots[1]);
	if (boot != keep->boot) {
		discard();
		forget(boot);
	}
	for (int i = 0; i < SLOTS; i++) {
		slot_hold(slots[i], hold_until());
		if (boot)
			slot_modem(slots[i], 1, now_ms());
	}
	sigemptyset(&none);

	while (!stopping) {
		struct pollfd p[2 + 2 * SLOTS] = { { .fd = state, .events = POLLIN }, { .fd = port, .events = POLLIN } };
		uint64_t first = 0, now = now_ms();

		for (int i = 0; i < SLOTS; i++) {
			uint64_t d = slot_deadline(slots[i]);

			p[2 + i] = (struct pollfd){ .fd = connected[i], .events = POLLIN };
			p[2 + SLOTS + i] = (struct pollfd){ .fd = listening[i], .events = POLLIN };
			if (d && (!first || d < first))
				first = d;
		}
		busy(0);
		wait_ms(p, 2 + 2 * SLOTS, !first ? -1 : first > now ? (int)(first - now) : 0, &none);
		busy(1);
		if (p[1].revents & (POLLERR | POLLHUP | POLLNVAL)) {
			note("the port is of no use any more");
			return 1;
		}
		if (modem_state(&boot)) {
			for (int i = 0; i < SLOTS; i++)
				slot_modem(slots[i], 0, now_ms());
			discard();
			forget(boot);
			for (int i = 0; i < SLOTS; i++) {
				slot_hold(slots[i], hold_until());
				if (boot)
					slot_modem(slots[i], 1, now_ms());
			}
		}
		serve_modem();
		for (int i = 0; i < SLOTS; i++)
			hear(i);
		for (int i = 0; i < SLOTS; i++)
			if (p[2 + SLOTS + i].revents)
				take_connection(i);
		now = now_ms();
		for (int i = 0; i < SLOTS; i++)
			if (slot_deadline(slots[i]) && now >= slot_deadline(slots[i]))
				slot_tick(slots[i], now);
		for (int i = 0; i < SLOTS; i++)
			if (broken[i])
				drop_connection(i, "imsd does not listen: closed");
	}
	for (int i = 0; i < SLOTS; i++)
		slot_stop(slots[i], now_ms());
	busy(0);
	return 0;
}

/* ---- the guard ---- */

static void on_signal(int number)
{
	if (number == SIGCHLD)
		child_ended = 1;
	else
		stopping = 1;
}

/* 1 if the worker has ended. One that was stopped serves nobody. */
static int reap(pid_t *pid)
{
	int status;

	if (*pid <= 0 || waitpid(*pid, &status, WNOHANG | WUNTRACED) != *pid)
		return 0;
	if (WIFSTOPPED(status)) {
		kill(*pid, SIGKILL);
		waitpid(*pid, &status, 0);
	}
	*pid = 0;
	if (WIFSIGNALED(status))
		note("the worker was ended by signal %d", WTERMSIG(status));
	else if (WEXITSTATUS(status))
		note("the worker ended with status %d", WEXITSTATUS(status));
	return 1;
}

/* Whether the modem is still the one the notes are about; if not there is nothing to take back. */
static int same_modem(void)
{
	uint64_t boot;
	int known = open_state(&boot);

	if (known < 0)
		return -1;
	if (keep->boot && (!known || boot == keep->boot))
		return 1;
	if (keep->boot)
		note("the modem has started anew meanwhile");
	discard();
	forget(boot);
	return 0;
}

/* without a worker: what the modem asks has to be answered all the same */
static void stand_in(int ms, const sigset_t *mask)
{
	uint64_t until = now_ms() + ms, now;

	while (!stopping && (now = now_ms()) < until) {
		struct pollfd p[2] = { { .fd = port, .events = POLLIN }, { .fd = state, .events = POLLIN } };
		unsigned int slot;
		int again = 0;
		ssize_t n;

		wait_ms(p, 2, until - now, mask);
		if (p[1].revents) {
			same_modem();
		} else if (p[0].revents) {
			n = read_port(&slot);
			if (slot < SLOTS)
				again = ims_keep_frame(&keep->slot[slot], slot, &guard_io, keep->frame, n) > 0;
			frame_done();
			if (again)
				take_back(0);
			if (n <= 0)		/* there is something with the port, and it will not go away at once */
				wait_ms(NULL, 0, 100, mask);
		}
	}
}

/* the worker is gone for sure: two writers would answer a call twice */
static int take_over(const sigset_t *mask)
{
	int left;

	if (same_modem() != 1)
		return 0;
	resume_frame();
	left = take_back(0);
	for (int i = 0; left && i < 10 && !stopping; i++) {
		stand_in(1000, mask);
		left = same_modem() == 1 ? take_back(0) : 0;
	}
	return left;
}

static int guard(void)
{
	struct sigaction act = { .sa_handler = on_signal };
	uint64_t started = 0, delay = 0, until;
	sigset_t blocked, open;
	uint32_t reads;
	pid_t pid = 0, self = getpid();

	sigemptyset(&blocked);
	sigaddset(&blocked, SIGCHLD);
	sigaddset(&blocked, SIGTERM);
	sigaddset(&blocked, SIGINT);
	sigprocmask(SIG_BLOCK, &blocked, &open);
	sigaction(SIGCHLD, &act, NULL);
	sigaction(SIGTERM, &act, NULL);
	sigaction(SIGINT, &act, NULL);

	while (!stopping) {
		struct pollfd p = { .fd = port, .events = POLLIN };

		if (!pid) {
			started = now_ms();
			fflush(NULL);
			pid = fork();
			if (pid < 0) {
				pid = 0;
				stand_in(1000, &open);
				continue;
			}
			if (!pid) {
				prctl(PR_SET_PDEATHSIG, SIGTERM);
				if (getppid() != self)
					_exit(0);
				busy(1);
				_exit(worker());
			}
		}
		reads = __atomic_load_n(&keep->reads, __ATOMIC_SEQ_CST);
		wait_ms(&p, 1, -1, &open);
		if (!child_ended && !stopping && p.revents) {
			/* the worker has a moment for it */
			wait_ms(NULL, 0, UNREAD_LIMIT, &open);
			if (!child_ended && !stopping && reads == __atomic_load_n(&keep->reads, __ATOMIC_SEQ_CST) && readable(port, 0)) {
				note("the worker does not read");
				kill(pid, SIGKILL);
				waitpid(pid, NULL, 0);
				pid = 0;
			}
		}
		if (child_ended) {
			child_ended = 0;
			reap(&pid);
		}
		if (pid)
			continue;
		if (stopping)
			break;
		if (take_over(&open)) {
			note("the modem does not take back what it was told");
			return 1;
		}
		delay = now_ms() - started > 60000 ? 0 : !delay ? 100 : delay * 4 > RESTART_LAST ? RESTART_LAST : delay * 4;
		stand_in(delay, &open);
	}
	/* the service manager has told the worker as well */
	if (pid)
		kill(pid, SIGTERM);
	for (until = now_ms() + STOP_LIMIT; pid && now_ms() < until && !reap(&pid);)
		wait_ms(NULL, 0, 50, &open);
	if (pid) {
		note("the worker does not end");
		kill(pid, SIGKILL);
		waitpid(pid, NULL, 0);
	}
	stopping = 0;
	return take_over(&open) ? 1 : 0;
}

/* ---- */

static int open_keep(int create)
{
	char path[256];
	struct stat st;
	int fd, fresh;

	snprintf(path, sizeof(path), "%s/note", run_dir);
	fd = open(path, O_RDWR | O_CLOEXEC | O_NOFOLLOW | (create ? O_CREAT : 0), 0600);
	if (fd < 0) {
		if (create)
			note("%s: %s", path, strerror(errno));
		return -1;
	}
	/* the last one may be on its way out */
	for (int i = 0; flock(fd, LOCK_EX | LOCK_NB); i++) {
		if (i == 30) {
			note("another one is running");
			exit(1);
		}
		usleep(100000);
	}
	if (fstat(fd, &st) || (st.st_size < (off_t)sizeof(*keep) && ftruncate(fd, sizeof(*keep))))
		return -1;
	keep = mmap(NULL, sizeof(*keep), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (keep == MAP_FAILED)
		return -1;
	/* the lock lives as long as both processes do */
	fresh = !st.st_size;
	if (keep->magic != KEEP_MAGIC || keep->version != KEEP_VERSION) {
		uint64_t boot = 0;

		memset(keep, 0, sizeof(*keep));
		if (!fresh && open_state(&boot) >= 0)
			for (int i = 0; i < SLOTS; i++)		/* another version of this program: anything is possible */
				keep->slot[i] = (struct ims_keep){ .note = IMS_NOTE_LOST, .live = 1 };
		keep->boot = boot;
		keep->version = KEEP_VERSION;
		keep->magic = KEEP_MAGIC;
	}
	return 0;
}

static int open_port(void)
{
	/* the last user may be on its way out */
	for (int i = 0; i < 50; i++) {
		port = open(device, O_RDWR | O_NONBLOCK | O_CLOEXEC);
		if (port >= 0 || errno != EBUSY)
			break;
		usleep(100000);
	}
	if (port < 0)
		note("%s: %s", device, strerror(errno));
	return port < 0 ? -1 : 0;
}

static int usage(void)
{
	fprintf(stderr, "usage: lisbon-ims [--rescue] [--device FILE] [--state FILE] [--sockets DIRECTORY] [--run DIRECTORY] [--peer ACCOUNT]\n");
	return 2;
}

int main(int argc, char **argv)
{
	static const struct { const char *name; const char **value; } options[] = {
		{ "--device", &device }, { "--state", &state_device }, { "--sockets", &socket_dir }, { "--run", &run_dir }, { "--peer", &peer },
	};
	int rescue_only = 0, left = 0;

	for (int i = 1; i < argc; i++) {
		size_t o = 0;

		if (!strcmp(argv[i], "--rescue")) {
			rescue_only = 1;
			continue;
		}
		while (o < sizeof(options) / sizeof(options[0]) && strcmp(argv[i], options[o].name))
			o++;
		if (o == sizeof(options) / sizeof(options[0]) || ++i == argc)
			return usage();
		*options[o].value = argv[i];
	}
	setvbuf(stderr, NULL, _IOLBF, 0);
	signal(SIGPIPE, SIG_IGN);
	umask(0077);

	if (open_keep(!rescue_only))
		return rescue_only && errno == ENOENT ? 0 : 1;	/* nothing was ever said */
	if (rescue_only && keep->slot[0].frame == IMS_FRAME_NONE && !ims_keep_needed(&keep->slot[0]) && !ims_keep_needed(&keep->slot[1]))
		return 0;
	if (open_port())
		return 1;
	/* the port was closed: frames may be lost, and calls with them */
	if (same_modem() == 1) {
		resume_frame();
		left = take_back(1);
	}
	if (rescue_only) {
		if (!left)
			note("taken back from the modem");
		return left ? 1 : 0;
	}
	return guard();
}

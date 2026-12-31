/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * For the tests: opens the two devices of the modem as connections to the simulated one (modem.py). A packet socket behaves
 * like the port: one read or write is one frame, it can be polled, and two processes can share it.
 *
 * A file die-read, die-before-write or die-after-write beside them ends the process that next does this with a frame about an
 * outgoing call, at exactly that place. As long as there is a file full, the port takes nothing.
 *
 * The real modem overlooks what is more than a dozen frames at once until the next one. A process that writes that fast leaves a
 * file crowded.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

/* a process that hangs, for SIGUSR2 */
static void hang(int number)
{
	(void)number;
	for (;;)
		pause();
}

static void __attribute__((constructor)) set_up(void)
{
	signal(SIGUSR2, hang);
}

/* a clock that can be put forward, by the seconds in the file MODEM_SKEW names */
int clock_gettime(clockid_t id, struct timespec *t)
{
	static int (*real)(clockid_t, struct timespec *);
	const char *path = getenv("MODEM_SKEW");
	FILE *f = path && id == CLOCK_MONOTONIC ? fopen(path, "r") : NULL;
	long more = 0;

	if (f && fscanf(f, "%ld", &more) != 1)
		more = 0;
	if (f)
		fclose(f);
	if (!real)
		real = (int (*)(clockid_t, struct timespec *))dlsym(RTLD_NEXT, "clock_gettime");
	if (real(id, t))
		return -1;
	t->tv_sec += more;
	return 0;
}

static int port = -1;

static int connect_to(const char *path, int flags)
{
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	int fd = socket(AF_UNIX, SOCK_SEQPACKET | (flags & O_CLOEXEC ? SOCK_CLOEXEC : 0), 0);
	char ok = 0;

	strncpy(a.sun_path, path, sizeof(a.sun_path) - 1);
	if (fd < 0 || connect(fd, (struct sockaddr *)&a, sizeof(a))) {
		close(fd);
		errno = ENODEV;
		return -1;
	}
	if (recv(fd, &ok, 1, 0) != 1 || ok != 'y') {	/* another one has it */
		close(fd);
		errno = EBUSY;
		return -1;
	}
	/* the kernel has the last state of the modem ready as soon as the device is open */
	if ((flags & O_ACCMODE) == O_RDONLY) {
		struct pollfd p = { .fd = fd, .events = POLLIN };

		poll(&p, 1, 1000);
	}
	if (flags & O_NONBLOCK)
		fcntl(fd, F_SETFL, O_NONBLOCK);
	if ((flags & O_ACCMODE) == O_RDWR)
		port = fd;
	return fd;
}

static void die(const char *where, const void *frame, uint32_t type)
{
	const char *dir = getenv("MODEM_DIR");
	char path[128];

	if (!dir || *(const uint32_t *)frame != type)
		return;
	snprintf(path, sizeof(path), "%s/die-%s", dir, where);
	if (!unlink(path))
		raise(SIGKILL);
}

/* like the port, which never says that there is room */
int poll(struct pollfd *p, nfds_t n, int timeout)
{
	static int (*real)(struct pollfd *, nfds_t, int);

	if (!real)
		real = (int (*)(struct pollfd *, nfds_t, int))dlsym(RTLD_NEXT, "poll");
	for (nfds_t i = 0; i < n; i++)
		if (p[i].fd == port)
			p[i].events &= ~POLLOUT;
	return real(p, n, timeout);
}

ssize_t read(int fd, void *buf, size_t size)
{
	static ssize_t (*real)(int, void *, size_t);
	ssize_t n;

	if (!real)
		real = (ssize_t (*)(int, void *, size_t))dlsym(RTLD_NEXT, "read");
	n = real(fd, buf, size);
	if (fd == port && n >= 64)
		die("read", buf, 0x186d6);
	return n;
}

static int full(void)
{
	const char *dir = getenv("MODEM_DIR");
	char path[128];

	return dir && snprintf(path, sizeof(path), "%s/full", dir) > 0 && !access(path, F_OK);
}

static void crowded(void)
{
	static struct timespec last[8];
	static unsigned int at;
	const char *dir = getenv("MODEM_DIR");
	struct timespec t;
	char path[128];
	FILE *f;

	syscall(SYS_clock_gettime, CLOCK_MONOTONIC, &t);
	if (dir && last[at].tv_sec && (t.tv_sec - last[at].tv_sec) * 1000000000l + t.tv_nsec - last[at].tv_nsec < 10000000l) {
		snprintf(path, sizeof(path), "%s/crowded", dir);
		f = fopen(path, "a");
		for (int i = 0; f && i < 8; i++)	/* when they were, oldest first, ms */
			fprintf(f, "%.3f ", (last[(at + i) % 8].tv_sec % 1000) * 1e3 + last[(at + i) % 8].tv_nsec / 1e6);
		if (f)
			fprintf(f, "%.3f of process %d\n", (t.tv_sec % 1000) * 1e3 + t.tv_nsec / 1e6, getpid());
		if (f)
			fclose(f);
	}
	last[at] = t;
	at = (at + 1) % 8;
}

ssize_t write(int fd, const void *buf, size_t size)
{
	static ssize_t (*real)(int, const void *, size_t);
	ssize_t n;

	if (!real)
		real = (ssize_t (*)(int, const void *, size_t))dlsym(RTLD_NEXT, "write");
	if (fd == port && size >= 64)
		die("before-write", buf, 0x186d7);
	if (fd == port && size >= 64 && full()) {
		errno = EAGAIN;
		return -1;
	}
	n = real(fd, buf, size);
	if (fd == port && size >= 64 && n > 0)
		crowded();
	if (fd == port && size >= 64)
		die("after-write", buf, 0x186d7);
	return n;
}

int open(const char *path, int flags, ...)
{
	static int (*real)(const char *, int, ...);
	const char *dir = getenv("MODEM_DIR");
	mode_t mode = 0;
	va_list ap;

	if (dir && !strncmp(path, dir, strlen(dir)))
		return connect_to(path, flags);
	va_start(ap, flags);
	if (flags & (O_CREAT | O_TMPFILE))
		mode = va_arg(ap, mode_t);
	va_end(ap);
	if (!real)
		real = (int (*)(const char *, int, ...))dlsym(RTLD_NEXT, "open");
	return real(path, flags, mode);
}

int open64(const char *path, int flags, ...) __attribute__((alias("open")));

/*
 * ispshim.so: gives Ingenic's library an image driver that is already set up.
 *
 * init-fast (isp_prestart= on the kernel command line) opens the image
 * driver and makes the set-up calls while the video daemon's files are
 * still being read from flash. It then starts the daemon with this library
 * loaded in front of the C library, the driver left open (ISP_PRESTART_FD)
 * and a pipe that tells how far the set-up got (ISP_PRESTART_WAIT_FD):
 *   1 sensor registered, 2 input selected, 3 work buffer set,
 *   4 image processor started.
 *
 * The driver refuses a second registration, so the library must not repeat
 * what is done. When it opens /dev/tx-isp it gets the prepared driver, and
 * the calls up to the stage reached are answered with success, once each,
 * without being passed on. Everything else goes through untouched, also a
 * later stop and restart of the sensor.
 *
 * Without those variables in the environment nothing is changed.
 *
 * SPDX-License-Identifier: GPL-2.0
 */

#define _GNU_SOURCE
#include <dlfcn.h>
#include <fcntl.h>
#include <poll.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define ISP_REGISTER_SENSOR	0x805056c1UL
#define ISP_S_INPUT		0xc0045627UL
#define ISP_SET_BUF_INFO	0x800856d4UL
#define ISP_STREAMON		0x80045612UL

static int pre_fd = -1, wait_fd = -1, stage, handed;
static uint32_t pre_buf;
static int skipped[5];

/* A line in the kernel log, next to init-fast's marks. */
static void mark(const char *fmt, ...)
{
	char buf[120];
	va_list ap;
	int fd, n;

	n = snprintf(buf, sizeof(buf), "ispshim: ");
	va_start(ap, fmt);
	n += vsnprintf(buf + n, sizeof(buf) - n, fmt, ap);
	va_end(ap);
	if (n >= (int)sizeof(buf))
		n = sizeof(buf) - 1;
	buf[n++] = '\n';
	fd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
	if (fd < 0)
		return;
	if (write(fd, buf, n) < 0) {
		/* nothing to be done about it */
	}
	close(fd);
}

static void __attribute__((constructor)) shim_init(void)
{
	const char *fd = getenv("ISP_PRESTART_FD");
	const char *wfd = getenv("ISP_PRESTART_WAIT_FD");
	const char *buf = getenv("ISP_PRESTART_BUF");

	if (fd && wfd) {
		pre_fd = atoi(fd);
		wait_fd = atoi(wfd);
		pre_buf = buf ? strtoul(buf, NULL, 0) : 0;
	}
	/* for this program only, not for what it starts */
	unsetenv("LD_PRELOAD");
	unsetenv("ISP_PRESTART_FD");
	unsetenv("ISP_PRESTART_WAIT_FD");
	unsetenv("ISP_PRESTART_BUF");
}

/* How far did init-fast's child get? Waits for it, 3 s at most. */
static void wait_prepared(void)
{
	struct pollfd p = { .fd = wait_fd, .events = POLLIN };
	char c = 0;

	if (poll(&p, 1, 3000) > 0 && read(wait_fd, &c, 1) == 1 && c >= 0 && c <= 4)
		stage = c;
	close(wait_fd);
	wait_fd = -1;
}

static int shim_open(const char *sym, const char *path, int flags, mode_t mode)
{
	int (*real)(const char *, int, ...) = dlsym(RTLD_NEXT, sym);

	if (pre_fd >= 0 && !handed && path && !strcmp(path, "/dev/tx-isp")) {
		handed = 1;
		wait_prepared();
		if (stage > 0) {
			mark("prepared image driver handed over, stage %d", stage);
			return pre_fd;
		}
		/* nothing was done: an ordinary start */
		mark("image driver not prepared");
		close(pre_fd);
		pre_fd = -1;
	}
	return real(path, flags, mode);
}

/* "open" may be renamed by the headers, hence the labels */
int shim_open32(const char *path, int flags, ...) __asm__("open");
int shim_open32(const char *path, int flags, ...)
{
	mode_t mode = 0;
	va_list ap;

	if (flags & O_CREAT) {
		va_start(ap, flags);
		mode = va_arg(ap, int);
		va_end(ap);
	}
	return shim_open("open", path, flags, mode);
}

int shim_open64(const char *path, int flags, ...) __asm__("open64");
int shim_open64(const char *path, int flags, ...)
{
	mode_t mode = 0;
	va_list ap;

	if (flags & O_CREAT) {
		va_start(ap, flags);
		mode = va_arg(ap, int);
		va_end(ap);
	}
	return shim_open("open64", path, flags, mode);
}

static int skip(int n)
{
	if (stage < n || skipped[n])
		return 0;
	skipped[n] = 1;
	return 1;
}

int ioctl(int fd, unsigned long req, ...)
{
	static int (*real)(int, unsigned long, ...);
	va_list ap;
	void *arg;

	if (!real)
		real = dlsym(RTLD_NEXT, "ioctl");
	va_start(ap, req);
	arg = va_arg(ap, void *);
	va_end(ap);
	if (stage > 0 && fd == pre_fd) {
		switch (req & 0xffffffffUL) {
		case ISP_REGISTER_SENSOR:
			if (skip(1))
				return 0;
			break;
		case ISP_S_INPUT:
			if (skip(2))
				return 0;
			break;
		case ISP_SET_BUF_INFO:
			if (stage < 3 || skipped[3])
				break;
			skipped[3] = 1;
			if (arg && *(uint32_t *)arg == pre_buf)
				return 0;
			mark("work buffer at 0x%08x, prepared with 0x%08x",
			     arg ? *(uint32_t *)arg : 0, pre_buf);
			break;
		case ISP_STREAMON:
			if (skip(4))
				return 0;
			break;
		}
	}
	return real(fd, req, arg);
}

/*
 * init-fast: first program of a camera that cold-starts on every event.
 *
 * It does what the /init script does in the ordinary case (mount the data
 * partition, mount the overlay over the read-only root, switch the root),
 * then mounts the temporary file systems, starts the video daemon and hands
 * over to /sbin/init. The script needs the shell, and loading the shell from
 * flash takes 0.12 s before its first line runs; this program is small and
 * needs nothing else, so the video daemon starts that much sooner.
 *
 * Selected with init=/init-fast on the kernel command line; init=/init gives
 * the script back.
 *
 * With isp_prestart=<sensor>,<i2c address> on the command line (for example
 * isp_prestart=gc2063,0x37) the image driver is set up here as well, while
 * the video daemon's files are still being read from flash: see
 * isp_prestart() below and ispshim.c.
 *
 * Anything out of the ordinary is left to the script: before the data
 * partition is mounted, and after undoing the mounts later on, this program
 * simply runs /init, which then does everything itself. The script erases
 * the data partition when it cannot mount it, so /init is never run while
 * that partition is still mounted here.
 *
 * SPDX-License-Identifier: GPL-2.0
 */

#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <sched.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/utsname.h>
#include <sys/wait.h>

#define RVD		"/usr/bin/rvd"
#define RVD_CONF	"/etc/raptor.conf"
#define SCRIPT		"/init"
#define ISPSHIM		"/usr/lib/ispshim.so"
#define SELF		"/init-fast"
#define MODPROBE_SYSCTL	"/proc/sys/kernel/modprobe"

/* the image driver's set-up calls, as Ingenic's library makes them */
#define ISP_REGISTER_SENSOR	0x805056c1
#define ISP_ENUMINPUT		0xc050561a
#define ISP_S_INPUT		0xc0045627
#define ISP_GET_BUF_INFO	0x800856d5
#define ISP_SET_BUF_INFO	0x800856d4
#define ISP_STREAMON		0x80045612

static int kmsg = -1;
static char **init_argv;

static char isp_name[20];	/* sensor to prepare; empty: none */
static unsigned int isp_addr;	/* its I2C address */
static unsigned int isp_buf;	/* start of the video memory; 0: unknown */
static int isp_fd = -1;		/* the prepared driver, for the video daemon */
static int isp_first;		/* run the set-up ahead of everything else */
static int isp_wait = -1;
static pid_t rvd_pid;		/* the video daemon, while it has priority */
static char modprobe_saved[64];	/* the kernel's module loader, while replaced */
static int modprobe_fd = -1;	/* reads the stage reached once it is ready */

/* A line in the kernel log, with the kernel's time stamp. */
static void mark(const char *fmt, ...)
{
	char buf[160];
	int n;
	va_list ap;

	if (kmsg < 0)
		return;
	n = snprintf(buf, sizeof(buf), "init-fast: ");
	va_start(ap, fmt);
	n += vsnprintf(buf + n, sizeof(buf) - n, fmt, ap);
	va_end(ap);
	if (n >= (int)sizeof(buf))
		n = sizeof(buf) - 1;
	buf[n++] = '\n';
	if (write(kmsg, buf, n) < 0) {
		/* nothing to be done about it */
	}
}

/* Whole (small) text file into buf; length, or -1. */
static int slurp(const char *path, char *buf, int size)
{
	int fd, n, len = 0;

	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	while (len < size - 1 && (n = read(fd, buf + len, size - 1 - len)) > 0)
		len += n;
	close(fd);
	buf[len] = '\0';
	return len;
}

/*
 * Where the processor's time went since power-on, from the first line of
 * /proc/stat, in hundredths of a second: user, nice, system, idle, waiting
 * for flash, interrupts, soft interrupts. Tells whether there was time to
 * spare up to this point.
 */
static void mark_cpu(const char *when)
{
	char buf[256], *end;

	if (slurp("/proc/stat", buf, sizeof(buf)) <= 0)
		return;
	end = strchr(buf, '\n');
	if (end)
		*end = '\0';
	mark("%s, %s", when, buf);
}

/*
 * When a sensor is registered, the image driver asks the kernel to load a
 * module called like the sensor ("modprobe -q -- gc2063"), and waits for the
 * answer. There is no such module, the sensor's driver is loaded already,
 * and the answer does not matter to it. But /sbin/modprobe is BusyBox, not
 * yet in memory on a cold start, and reading it queues behind the video
 * daemon's files: the registration then takes 0.2 s where it needs 15 ms.
 *
 * During the early set-up the kernel's module loader is therefore this
 * program, which is in memory and, when it is not the first process, leaves
 * at once with "not found". The real one is put back before /sbin/init or
 * the script is started.
 */
static void modprobe_fast(void)
{
	int fd, n;

	if (access(SELF, X_OK))
		return;
	n = slurp(MODPROBE_SYSCTL, modprobe_saved, sizeof(modprobe_saved));
	while (n > 0 && (modprobe_saved[n - 1] == '\n' || modprobe_saved[n - 1] == ' '))
		modprobe_saved[--n] = '\0';
	if (n <= 0) {
		modprobe_saved[0] = '\0';
		return;
	}
	/* opened now: /proc is somewhere else for a moment later on */
	modprobe_fd = open(MODPROBE_SYSCTL, O_WRONLY | O_CLOEXEC);
	fd = open(MODPROBE_SYSCTL, O_WRONLY | O_CLOEXEC);
	if (modprobe_fd < 0 || fd < 0 || write(fd, SELF "\n", sizeof(SELF)) < 0) {
		if (modprobe_fd >= 0)
			close(modprobe_fd);
		modprobe_fd = -1;
		modprobe_saved[0] = '\0';
	}
	if (fd >= 0)
		close(fd);
}

static void modprobe_restore(void)
{
	if (modprobe_fd < 0)
		return;
	if (write(modprobe_fd, modprobe_saved, strlen(modprobe_saved)) < 0)
		mark("module loader not restored (%s)", strerror(errno));
	close(modprobe_fd);
	modprobe_fd = -1;
}

/* Leave everything to the script. Nothing of ours may be mounted. */
static void run_script(const char *why)
{
	modprobe_restore();
	mark("%s, running %s", why, SCRIPT);
	if (kmsg >= 0)
		close(kmsg);
	init_argv[0] = (char *)SCRIPT;
	execv(SCRIPT, init_argv);
	/* no script either: the kernel's own fallbacks */
	execl("/sbin/init", "/sbin/init", (char *)NULL);
	_exit(1);
}

static void run_init(void)
{
	modprobe_restore();
	if (kmsg >= 0)
		close(kmsg);
	init_argv[0] = (char *)"/sbin/init";
	execv("/sbin/init", init_argv);
	_exit(1);
}

/* In children that are not the video daemon: let go of the image driver. */
static void isp_drop(void)
{
	if (isp_fd >= 0)
		close(isp_fd);
	if (isp_wait >= 0)
		close(isp_wait);
	isp_fd = isp_wait = -1;
}

/* isp_prestart=<sensor>,<address> and the address in rmem=<size>@<address> */
static void isp_options(const char *cmdline)
{
	const char *p = strstr(cmdline, "isp_prestart=");
	const char *q;
	size_t n;

	if (!p || (p != cmdline && p[-1] != ' '))
		return;
	p += strlen("isp_prestart=");
	n = strcspn(p, ", \n");
	if (!n || n >= sizeof(isp_name) || p[n] != ',')
		return;
	isp_addr = strtoul(p + n + 1, NULL, 0);
	if (!isp_addr)
		return;
	memcpy(isp_name, p, n);
	isp_name[n] = '\0';

	/*
	 * With the driver's long wait turned into a sleep (see the ingenic-sdk
	 * package, tx-isp-sleeptrace.c) the set-up needs the processor for
	 * about 30 ms in all, in short pieces between waits on the sensor.
	 * It then runs ahead of the other work, so that each piece starts as
	 * soon as the sensor is ready. With the original busy wait that would
	 * stop everything else for 0.16 s, so only then.
	 */
	isp_first = strstr(cmdline, "tx_isp_t31.vic_wait_sleep=1") != NULL;

	p = strstr(cmdline, "rmem=");
	if (p && (p == cmdline || p[-1] == ' ')) {
		n = strcspn(p, " \n");
		q = memchr(p, '@', n);
		if (q)
			isp_buf = strtoul(q + 1, NULL, 16);
	}
}

/*
 * Setting up the image driver takes a quarter of a second, nearly all of it
 * computing: registering the sensor, selecting it, handing over the work
 * buffer and starting the image processor. Ingenic's library does this when
 * the video daemon starts, and the daemon only starts once its files have
 * come from flash, a wait during which the processor has little to do.
 *
 * So a child makes the same calls right away. The driver stays open here
 * and is passed on to the daemon, where ispshim.so gives it to the library
 * and answers the calls already made. The child reports how far it got
 * (0 to 4) through a pipe; the shim waits for that before going on.
 *
 * The work buffer is the first thing the library takes from the video
 * memory, so its address is the start of that memory. Without that address
 * the buffer and the start of the image processor are left to the library.
 */
static void isp_prestart(void)
{
	unsigned char info[80], input[80];
	unsigned int buf[2] = { 0, 0 };
	int p[2], index = 0;
	char stage = 0;

	if (!isp_name[0] || access(ISPSHIM, R_OK))
		return;
	isp_fd = open("/dev/tx-isp", O_RDWR | O_CLOEXEC);
	if (isp_fd < 0)
		return;
	if (pipe2(p, O_CLOEXEC)) {
		close(isp_fd);
		isp_fd = -1;
		return;
	}
	modprobe_fast();
	if (fork() != 0) {
		close(p[1]);
		isp_wait = p[0];
		return;
	}

	if (isp_first) {
		struct sched_param sp = { .sched_priority = 1 };

		if (sched_setscheduler(0, SCHED_FIFO, &sp))
			mark("image driver: no priority (%s)", strerror(errno));
	}
	memset(info, 0, sizeof(info));
	strcpy((char *)info, isp_name);
	info[32] = 1;				/* on an I2C bus */
	strcpy((char *)info + 36, isp_name);
	memcpy(info + 56, &isp_addr, 4);	/* bus 0 follows */
	memset(info + 72, 0xff, 4);		/* no pins given */
	if (ioctl(isp_fd, ISP_REGISTER_SENSOR, info) < 0)
		goto out;
	stage = 1;
	mark("image driver: sensor registered");
	memset(input, 0, sizeof(input));
	ioctl(isp_fd, ISP_ENUMINPUT, input);
	if (ioctl(isp_fd, ISP_S_INPUT, &index) < 0)
		goto out;
	stage = 2;
	mark("image driver: input selected");
	if (!isp_buf || ioctl(isp_fd, ISP_GET_BUF_INFO, buf) < 0)
		goto out;
	buf[0] = isp_buf;
	if (ioctl(isp_fd, ISP_SET_BUF_INFO, buf) < 0)
		goto out;
	stage = 3;
	if (ioctl(isp_fd, ISP_STREAMON, NULL) < 0)
		goto out;
	stage = 4;
out:
	mark("image driver prepared, stage %d", stage);
	mark_cpu("prepared");
	if (write(p[1], &stage, 1) < 0) {
		/* the shim then reads "nothing done" */
	}
	_exit(0);
}

/* Read the files a pattern matches, to have them in memory. */
static void read_ahead(const char *pattern)
{
	static char buf[65536];
	glob_t g;
	size_t i;
	int fd;

	if (glob(pattern, 0, NULL, &g))
		return;
	for (i = 0; i < g.gl_pathc; i++) {
		fd = open(g.gl_pathv[i], O_RDONLY);
		if (fd < 0)
			continue;
		while (read(fd, buf, sizeof(buf)) > 0)
			;
		close(fd);
	}
	globfree(&g);
}

/*
 * The video daemon, its libraries and the sensor's tuning file, read in the
 * background while the data partition is mounted (as /etc/init.early does).
 * Returns the pid of the reader.
 */
static pid_t read_ahead_daemon(void)
{
	static const char *const files[] = {
		/*
		 * The tuning file first: the image driver reads it when the
		 * sensor is selected, the second step of the early set-up,
		 * about 20 ms from now. Behind the daemon's files that step
		 * took 96 ms where it needs 47.
		 */
		"/etc/sensor/*.bin",
		RVD, "/usr/lib/libimp.so", "/usr/lib/librss_common.so",
		"/usr/lib/librss_ipc.so", "/usr/lib/libalog.so",
		"/usr/lib/libatomic.so.*", ISPSHIM, NULL
	};
	pid_t pid;
	int i;

	pid = fork();
	if (pid != 0)
		return pid;
	isp_drop();
	for (i = 0; files[i]; i++)
		read_ahead(files[i]);
	_exit(0);
}

/*
 * Everything is read from one flash chip, one request after the other. Once
 * /sbin/init runs, the shell and the start-up scripts queue up there too, in
 * front of what the video daemon still needs. So /sbin/init is held back
 * until the daemon's files are in memory: at most a second, normally about a
 * tenth.
 */
static void wait_read_ahead(pid_t pid)
{
	int i;

	if (pid <= 0)
		return;
	for (i = 0; i < 200; i++) {
		if (waitpid(pid, NULL, WNOHANG) != 0)
			break;
		usleep(5000);
	}
	mark_cpu("daemon files in memory");
}

/* insmod: 0 if the module is loaded (now or already). */
static int load_module(const char *name, const char *args)
{
	struct utsname u;
	struct stat st;
	char path[256];
	void *image;
	int fd, ret = -1;

	if (uname(&u))
		return -1;
	if (snprintf(path, sizeof(path), "/lib/modules/%s/ingenic/%s.ko", u.release, name) >=
	    (int)sizeof(path))
		return -1;
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	if (fstat(fd, &st) == 0 && st.st_size > 0 && (image = malloc(st.st_size))) {
		if (read(fd, image, st.st_size) == st.st_size) {
			ret = syscall(SYS_init_module, image, (unsigned long)st.st_size, args);
			if (ret && errno == EEXIST)
				ret = 0;
		}
		free(image);
	}
	close(fd);
	return ret;
}

/*
 * The sensor drivers listed in /etc/modules.d ("name options..." per line).
 * The encoder and the image processor are built into the kernel on the
 * boards this program is for. 0 if every sensor driver listed is loaded.
 */
static int load_sensor_modules(void)
{
	char buf[1024], *line, *next, *args;
	glob_t g;
	size_t i;
	int bad = 0, found = 0;

	if (glob("/etc/modules.d/*", 0, NULL, &g))
		return -1;
	for (i = 0; i < g.gl_pathc; i++) {
		if (slurp(g.gl_pathv[i], buf, sizeof(buf)) <= 0)
			continue;
		for (line = buf; line && *line; line = next) {
			next = strchr(line, '\n');
			if (next)
				*next++ = '\0';
			if (strncmp(line, "sensor_", 7))
				continue;
			args = strchr(line, ' ');
			if (args) {
				*args++ = '\0';
				while (*args == ' ')
					args++;
			}
			found = 1;
			if (load_module(line, args ? args : "")) {
				mark("%s: not loaded (%s)", line, strerror(errno));
				bad = 1;
			}
		}
	}
	globfree(&g);
	return (found && !bad) ? 0 : -1;
}

/* /dev/mtdblockN of the partition called "data"; 0 if found. */
static int data_device(char *dev, int size)
{
	char buf[2048], *p, *line;
	int n;

	if (slurp("/proc/mtd", buf, sizeof(buf)) <= 0)
		return -1;
	p = strstr(buf, "\"data\"");
	if (!p)
		return -1;
	for (line = p; line > buf && line[-1] != '\n'; line--)
		;
	if (sscanf(line, "mtd%d:", &n) != 1)
		return -1;
	snprintf(dev, size, "/dev/mtdblock%d", n);
	return 0;
}

/* Remove what is inside a directory (not the directory). */
static void empty_dir(const char *path)
{
	char sub[512];
	struct dirent *e;
	struct stat st;
	DIR *d = opendir(path);

	if (!d)
		return;
	while ((e = readdir(d))) {
		if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
			continue;
		snprintf(sub, sizeof(sub), "%s/%s", path, e->d_name);
		if (lstat(sub, &st) == 0 && S_ISDIR(st.st_mode)) {
			empty_dir(sub);
			rmdir(sub);
		} else {
			unlink(sub);
		}
	}
	closedir(d);
}

static int is_empty_dir(const char *path)
{
	struct dirent *e;
	DIR *d = opendir(path);
	int empty = 1;

	if (!d)
		return 0;
	while ((e = readdir(d)))
		if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) {
			empty = 0;
			break;
		}
	closedir(d);
	return empty;
}

static int exists(const char *path)
{
	struct stat st;

	return lstat(path, &st) == 0;
}

static int is_tmpfs(const char *dir)
{
	char buf[4096], want[64];

	if (slurp("/proc/mounts", buf, sizeof(buf)) <= 0)
		return 0;
	snprintf(want, sizeof(want), " %s tmpfs ", dir);
	return strstr(buf, want) != NULL;
}

/*
 * /dev/shm, /tmp and /run as /etc/fstab has them. "mount -a" from inittab
 * leaves directories alone that already have something mounted on them.
 */
static int mount_tmp_filesystems(void)
{
	mkdir("/dev/pts", 0755);
	mkdir("/dev/shm", 0755);
	if (!is_tmpfs("/dev/shm"))
		mount("tmpfs", "/dev/shm", "tmpfs", 0, "mode=1777");
	if (!is_tmpfs("/tmp"))
		mount("tmpfs", "/tmp", "tmpfs", 0, "mode=1777");
	if (!is_tmpfs("/run"))
		mount("tmpfs", "/run", "tmpfs", MS_NOSUID | MS_NODEV, "mode=0755");
	return (is_tmpfs("/dev/shm") && is_tmpfs("/tmp") && is_tmpfs("/run")) ? 0 : -1;
}

static void start_rvd(void)
{
	static char *const argv[] = { (char *)RVD, (char *)"-c", (char *)RVD_CONF, NULL };
	static char env_fd[32], env_wait[40], env_buf[40];
	static char *envp[8] = {
		(char *)"PATH=/sbin:/usr/sbin:/bin:/usr/bin",
		(char *)"HOME=/", (char *)"TERM=linux", NULL
	};
	int fd;

	if (isp_fd >= 0) {
		snprintf(env_fd, sizeof(env_fd), "ISP_PRESTART_FD=%d", isp_fd);
		snprintf(env_wait, sizeof(env_wait), "ISP_PRESTART_WAIT_FD=%d", isp_wait);
		snprintf(env_buf, sizeof(env_buf), "ISP_PRESTART_BUF=0x%x", isp_buf);
		envp[3] = env_fd;
		envp[4] = env_wait;
		envp[5] = env_buf;
		envp[6] = (char *)"LD_PRELOAD=" ISPSHIM;
	}

	mkdir("/run/rss", 0755);
	mkdir("/var/run/rss", 0755);
	mark_cpu("starting rvd");
	rvd_pid = fork();
	if (rvd_pid == 0) {
		setsid();
		/*
		 * Ahead of the start-up scripts until its first frame: they
		 * begin while the daemon still sets up the encoder, and took
		 * a third of the processor from it. watch_first_frame() puts
		 * the priority back; without the kernel log it does not run.
		 */
		if (kmsg >= 0 && setpriority(PRIO_PROCESS, 0, -20)) {
			/* stays as it is */
		}
		fd = open("/dev/null", O_RDWR);
		if (fd >= 0) {
			dup2(fd, 0);
			dup2(fd, 1);
			dup2(fd, 2);
			if (fd > 2)
				close(fd);
		}
		if (isp_fd >= 0) {
			/* these two stay open in the daemon */
			fcntl(isp_fd, F_SETFD, 0);
			fcntl(isp_wait, F_SETFD, 0);
		}
		execve(RVD, argv, envp);
		_exit(127);
	}
	/* tells S06camera-first that the daemon was started here */
	fd = open("/run/rvd-started-early", O_WRONLY | O_CREAT | O_CLOEXEC, 0644);
	if (fd >= 0)
		close(fd);
}

/*
 * A mark in the kernel log when the first encoded frame of the main stream is
 * there. rvd publishes its frames in the shared ring /dev/shm/rss_ring_main,
 * whose header starts with the 64-bit count of frames written. A child looks
 * at it every 2 ms, for at most 10 s, and leaves once it has written the mark.
 */
static void watch_first_frame(void)
{
	unsigned long long count;
	int fd = -1, i;

	if (kmsg < 0 || fork() != 0)
		return;
	isp_drop();
	for (i = 0; i < 5000; i++) {
		if (fd < 0)
			fd = open("/dev/shm/rss_ring_main", O_RDONLY);
		if (fd >= 0) {
			count = 0;
			if (pread(fd, &count, sizeof(count), 0) == (ssize_t)sizeof(count) && count) {
				mark("first encoded frame");
				mark_cpu("first frame");
				break;
			}
		}
		usleep(2000);
	}
	/* the daemon is its own process group: all its threads at once */
	if (rvd_pid > 0)
		setpriority(PRIO_PGRP, rvd_pid, 0);
	_exit(0);
}

int main(int argc, char **argv)
{
	char buf[2048], dev[32];
	pid_t reader;
	int sensors;

	(void)argc;
	/* started by the kernel as its module loader: see modprobe_fast() */
	if (getpid() != 1)
		return 1;
	init_argv = argv;
	kmsg = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
	mark("start");

	if (mount("proc", "/proc", "proc", 0, NULL))
		run_script("no /proc");

	/* the cases the script treats differently are the script's */
	if (slurp("/proc/cmdline", buf, sizeof(buf)) <= 0 ||
	    strstr(buf, "nfs") || strstr(buf, "mmcblk") || strstr(buf, "ram") ||
	    strstr(buf, "ubi.mtd="))
		run_script("not a plain MTD root");
	isp_options(buf);
	if (slurp("/proc/filesystems", buf, sizeof(buf)) <= 0 || !strstr(buf, "overlayfs"))
		run_script("no legacy overlayfs");
	if (data_device(dev, sizeof(dev)))
		run_script("no data partition");

	/*
	 * The small driver file first: behind the daemon's files it waited
	 * 0.1 s for the flash, with the data partition waiting behind it.
	 */
	sensors = load_sensor_modules();
	mark("sensor driver %s", sensors ? "left to /etc/init.early" : "loaded");
	if (!sensors)
		isp_prestart();
	reader = read_ahead_daemon();

	if (mount(dev, "/overlay", "jffs2", MS_NOATIME, NULL))
		run_script("data partition not mountable");
	mark("data partition mounted");

	/* a layout the script still has to migrate: not ours to touch */
	if (!exists("/overlay/.overlay-migrated")) {
		if (umount("/overlay"))
			run_init();
		run_script("overlay not migrated yet");
	}
	mkdir("/overlay/root", 0755);
	/*
	 * The script empties and recreates the work directory at every start,
	 * two writes to flash. The legacy overlay driver does not use it, so
	 * an empty one is left as it is.
	 */
	if (!is_empty_dir("/overlay/work")) {
		empty_dir("/overlay/work");
		mkdir("/overlay/work", 0755);
	}

	if (mount("overlay", "/mnt", "overlayfs", MS_NOATIME,
		  "lowerdir=/,upperdir=/overlay/root")) {
		if (umount("/overlay"))
			run_init();
		run_script("overlay not mountable");
	}
	if (syscall(SYS_pivot_root, "/mnt", "/mnt/rom")) {
		if (umount("/mnt") || umount("/overlay"))
			run_init();
		run_script("pivot_root failed");
	}
	if (chdir("/")) {
		/* stays where it was */
	}

	/* from here on the root is switched: go on to /sbin/init whatever happens */
	if (mount("/rom/proc", "/proc", NULL, MS_MOVE, NULL) ||
	    mount("/rom/dev", "/dev", NULL, MS_MOVE, NULL) ||
	    mount("/rom/overlay", "/overlay", NULL, MS_MOVE, NULL) ||
	    mount("/overlay/root", "/overlay", NULL, MS_BIND, NULL)) {
		mark("moving the mounts failed (%s)", strerror(errno));
		run_init();
	}
	mark("root switched");

	if (access(RVD, X_OK) == 0 && mount_tmp_filesystems() == 0) {
		if (sensors) {
			/* the hook's first part loads the image drivers */
			if (fork() == 0) {
				execl("/etc/init.early", "/etc/init.early", (char *)NULL);
				_exit(127);
			}
			mark("rvd left to S06camera-first");
		} else {
			start_rvd();
			isp_drop();
			watch_first_frame();
			wait_read_ahead(reader);
		}
	} else {
		mark("temporary file systems missing, rvd left to S06camera-first");
	}

	run_init();
	return 1;
}

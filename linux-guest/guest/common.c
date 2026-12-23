#define _GNU_SOURCE
#include "common.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/klog.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysinfo.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

const struct bug_case cases[RB_NUM_CASES] = {
	[COUNTERS] = { "null deref", RB_NULL_DEREF },
	[LOCK] = { "mutex held", RB_MUTEX_HELD },
	[LIST] = { "half list", RB_HALF_LIST },
	[LEAK] = { "unpublished", RB_UNPUBLISHED },
	[NEIGHBOUR] = { "corruption", RB_CORRUPT },
};

int dev;

_Noreturn void finish(bool ok)
{
	fflush(stdout);
	tcdrain(1);
	reboot(ok ? RB_POWER_OFF : RB_AUTOBOOT);
	_exit(1);
}

void need(bool ok, const char *what)
{
	if (!ok) {
		printf("init: %s: %s\n", what, strerror(errno));
		finish(false);
	}
}

long option(const char *name, long fallback)
{
	const char *value = getenv(name); /* the kernel passes on what it does not know */

	return value ? atol(value) : fallback;
}

void setup(const char *module_params)
{
	int fd;

	setvbuf(stdout, NULL, _IOLBF, 0);
	mkdir("/proc", 0755);
	need(!mount("proc", "/proc", "proc", 0, NULL), "mount /proc");
	need(!mount("dev", "/dev", "devtmpfs", 0, NULL), "mount /dev");
	fd = open("/proc/sys/kernel/panic_on_oops", O_WRONLY);
	need(fd >= 0 && write(fd, "0", 1) == 1, "panic_on_oops");
	close(fd);

	fd = open("/rbtoy.ko", O_RDONLY);
	need(fd >= 0, "/rbtoy.ko");
	need(!syscall(SYS_finit_module, fd, module_params, 0), "insmod");
	close(fd);
	dev = open("/dev/rbtoy", O_RDWR);
	need(dev >= 0, "/dev/rbtoy");
}

int fire(unsigned long cmd, int bug)
{
	int status;
	pid_t pid = fork();

	need(pid >= 0, "fork");
	if (pid == 0)
		_exit(ioctl(dev, cmd, bug) ? errno : 0);
	need(waitpid(pid, &status, 0) == pid, "waitpid");
	return WIFSIGNALED(status) ? KILLED : WEXITSTATUS(status);
}

int probe(unsigned long cmd)
{
	return ioctl(dev, cmd) ? errno : 0;
}

static long read_long(const char *path)
{
	char buf[64] = "";
	int fd = open(path, O_RDONLY);

	need(fd >= 0 && read(fd, buf, sizeof(buf) - 1) > 0, path);
	close(fd);
	return atol(buf);
}

static int count_complaints(void)
{
	static const char *const signs[] = { "BUG: ", "kernel BUG", "WARNING: ",
					     "Internal error", "corruption" };
	static char log[1 << 20];
	int n = klogctl(3 /* SYSLOG_ACTION_READ_ALL */, log, sizeof(log) - 1);
	int count = 0;

	need(n >= 0, "klogctl");
	log[n] = 0;
	for (char *line = strtok(log, "\n"); line; line = strtok(NULL, "\n"))
		for (size_t i = 0; i < sizeof(signs) / sizeof(signs[0]); i++)
			if (strstr(line, signs[i])) {
				count++;
				break;
			}
	return count;
}

struct state look(void)
{
	struct state s = { 0 };
	struct sysinfo info;

	usleep(100 * 1000); /* let a dead child's memory be freed */
	s.probe[COUNTERS] = probe(RB_PROBE_COUNTERS);
	s.probe[LOCK] = probe(RB_PROBE_LOCK);
	s.probe[LIST] = probe(RB_PROBE_LIST);
	s.probe[NEIGHBOUR] = probe(RB_PROBE_NEIGHBOUR);
	need(!sysinfo(&info), "sysinfo");
	s.free_ram = (long long)info.freeram * info.mem_unit;
	s.taint = read_long("/proc/sys/kernel/tainted");
	s.complaints = count_complaints();
	return s;
}

bool leaked(const struct state *before, const struct state *after)
{
	return before->free_ram - after->free_ram > RB_LEAK_BYTES * 3ll / 4;
}

bool kernel_complained(const struct state *before, const struct state *after)
{
	return after->taint != before->taint || after->complaints != before->complaints;
}

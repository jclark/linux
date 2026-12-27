// SPDX-License-Identifier: GPL-2.0
/*
 * Run as root with exclusive use of a PHC and a PPS input on EXTTS 0.
 *   vclock_extts /dev/ptpN shared|cycles|unsupported
 * The second argument describes the parent driver. "unsupported" is a
 * PHC with separate cycles and no cycle capture operation.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/ptp_clock.h>
#include <poll.h>
#include <stdio.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/timex.h>
#include <time.h>
#include <unistd.h>

#include "../kselftest.h"

#define EDGES (PTP_ENABLE_FEATURE | PTP_EXTTS_EDGES)
#define NS 1000000000LL

static int parent = -1, sysdir = -1;
static bool created, capturing;

static int request(int fd, unsigned int flags)
{
	struct ptp_extts_request req = { .flags = flags };

	return ioctl(fd, PTP_EXTTS_REQUEST2, &req);
}

static int store(const char *attr, const char *value)
{
	int fd = openat(sysdir, attr, O_WRONLY);
	size_t len = strlen(value);
	ssize_t n;

	if (fd < 0)
		return -1;
	n = write(fd, value, len);
	close(fd);
	return n == (ssize_t)len ? 0 : -1;
}

static void cleanup(void)
{
	if (capturing && request(parent, 0))
		ksft_print_msg("Failed to disable PHC capture: %m\n");
	if (created && store("n_vclocks", "0"))
		ksft_print_msg("Failed to remove virtual clocks: %m\n");
}

#define check(expr) do {						\
	if (!(expr))							\
		ksft_exit_fail_msg("line %d: %s (errno %d)\n",		\
				   __LINE__, #expr, errno);		\
} while (0)

static int find_child(int exclude)
{
	struct dirent *entry;
	DIR *dir;
	int index;
	char c;

	dir = fdopendir(openat(sysdir, ".", O_RDONLY | O_DIRECTORY));
	check(dir);
	while ((entry = readdir(dir))) {
		if (sscanf(entry->d_name, "ptp%d%c", &index, &c) == 1 &&
		    index != exclude) {
			closedir(dir);
			return index;
		}
	}
	closedir(dir);
	ksft_exit_fail_msg("Missing virtual clock\n");
}

static int open_clock(int index, int mode)
{
	char name[64];
	int fd;

	snprintf(name, sizeof(name), "/dev/ptp%d", index);
	for (int i = 0; i < 100; i++) {
		fd = open(name, mode);
		if (fd >= 0)
			return fd;
		usleep(10000);
	}
	ksft_exit_fail_msg("open %s: %m\n", name);
}

static clockid_t clock_id(int fd)
{
	return ((~(unsigned int)fd) << 3) | 3;
}

static bool ready(int fd, int timeout)
{
	struct pollfd p = { .fd = fd, .events = POLLIN };
	int n;

	n = poll(&p, 1, timeout);
	check(n >= 0 && !(p.revents & (POLLERR | POLLHUP | POLLNVAL)));
	return n == 1;
}

static long long event(int fd)
{
	struct ptp_extts_event ev;

	check(ready(fd, 2500));
	check(read(fd, &ev, sizeof(ev)) == sizeof(ev));
	check(!ev.index && ev.flags == PTP_EXTTS_EVENT_VALID);
	check(ev.t.nsec < NS);
	return ev.t.sec * NS + ev.t.nsec;
}

static void test_capture(int a, int b, int index)
{
	struct timex tx = { .modes = ADJ_FREQUENCY, .freq = 10000 << 16 };
	struct ptp_extts_request legacy = { .flags = EDGES };
	struct timespec ts = { .tv_sec = 10000 };
	int reader = open_clock(index, O_RDONLY);
	unsigned int channel = 0;
	long long old, t, u;

	check(request(reader, EDGES) < 0 && errno == EACCES);
	check(!ioctl(reader, PTP_MASK_CLEAR_ALL));
	check(!clock_settime(clock_id(a), &ts));
	ts.tv_sec = 20000;
	check(!clock_settime(clock_id(b), &ts));

	check(!request(a, EDGES));
	check(!request(a, EDGES));
	check(!request(b, 0));
	check(!request(b, EDGES));
	check(request(b, EDGES & ~PTP_FALLING_EDGE) < 0 && errno == EBUSY);
	check(ioctl(b, PTP_EXTTS_REQUEST, &legacy) < 0 && errno == EBUSY);
	check(store("extts_enable", "0 1") < 0 && errno == EBUSY);

	t = event(a);
	u = event(b);
	check(t >= 10000 * NS && t < 10100 * NS);
	check(u >= 20000 * NS && u < 20100 * NS);
	check(!ready(parent, 0) && !ready(reader, 0));

	check(!ioctl(reader, PTP_MASK_EN_SINGLE, &channel));
	check(!request(parent, EDGES));
	capturing = true;
	event(parent);
	while (ready(b, 0))
		event(b);
	event(b);
	check(!request(parent, 0));
	capturing = false;
	while (ready(parent, 0))
		event(parent);

	/* Leave a copy on a across a step, rate change and disable. */
	old = event(reader);
	check(ready(a, 2500));
	ts.tv_sec = 30000;
	check(!clock_settime(clock_id(a), &ts));
	check(!clock_adjtime(clock_id(a), &tx));
	check(!request(a, 0));
	do {
		t = event(a);
	} while (t < old);
	check(t == old);
	close(reader);

	while (ready(a, 0))
		event(a);
	while (ready(b, 0))
		event(b);
	event(b);
	check(!ready(a, 0) && !ready(parent, 0));
	check(!request(a, EDGES));

	/* Discard any edge that raced enabling A. Wait for a gap
	 * between pulses before comparing the two clock rates.
	 */
	do {
		while (ready(a, 0))
			event(a);
		while (ready(b, 0))
			event(b);
	} while (ready(a, 10) || ready(b, 0));

	/* Measure a full period across both edges. */
	t = event(a);
	u = event(b);
	check(t >= 30000 * NS && u < 20100 * NS);
	event(a);
	event(b);
	t = event(a) - t;
	u = event(b) - u;
	check(u > 1000000 && llabs(t - u - u / 100) <= 2);
	tx.modes = 0;
	check(!clock_adjtime(clock_id(b), &tx) && !tx.freq);
	check(!clock_adjtime(clock_id(a), &tx) && tx.freq == 10000 << 16);

	/* Remove B while both clocks are subscribed, keeping its fd open. */
	check(!store("n_vclocks", "1"));
	check(request(b, EDGES) < 0 && errno == ENODEV);
	while (ready(a, 0))
		event(a);
	check(event(a) >= 30000 * NS);
	check(!store("n_vclocks", "0"));
	created = false;
	check(!ready(parent, 0));
}

int main(int argc, char **argv)
{
	struct ptp_sys_offset_extended sample = { .n_samples = 1 };
	struct ptp_clock_caps caps, child;
	int fd, index, a, b, ret;
	char name[80], c;
	bool unsupported;

	ksft_print_header();
	if (argc != 3 || geteuid() ||
	    sscanf(argv[1], "/dev/ptp%d%c", &index, &c) != 1)
		ksft_exit_skip("Need root and an idle PPS fixture\n");
	unsupported = !strcmp(argv[2], "unsupported");
	if (!unsupported && strcmp(argv[2], "shared") &&
	    strcmp(argv[2], "cycles"))
		ksft_exit_fail_msg("Expected shared, cycles or unsupported\n");

	parent = open(argv[1], O_RDWR);
	snprintf(name, sizeof(name), "/sys/class/ptp/ptp%d", index);
	sysdir = open(name, O_RDONLY | O_DIRECTORY);
	if (parent < 0 || sysdir < 0 ||
	    ioctl(parent, PTP_CLOCK_GETCAPS, &caps) ||
	    !caps.n_ext_ts)
		ksft_exit_skip("PHC inputs unavailable\n");
	fd = openat(sysdir, "n_vclocks", O_RDONLY);
	if (fd < 0 || read(fd, name, sizeof(name)) != 2 || name[0] != '0')
		ksft_exit_skip("Need a PHC with no virtual clocks\n");
	close(fd);
	atexit(cleanup);
	ret = ioctl(parent, PTP_SYS_OFFSET_EXTENDED_CYCLES, &sample);
	if (!strcmp(argv[2], "shared"))
		check(ret < 0 && errno == EOPNOTSUPP);
	else
		check(!ret);

	if (!unsupported) {
		/* Exercise a parent request that predates the first child. */
		if (request(parent, EDGES))
			ksft_exit_skip("Need both edges on channel 0\n");
		capturing = true;
		if (!ready(parent, 2500))
			ksft_exit_skip("No PPS signal\n");
	}
	ksft_set_plan(1);
	check(!store("n_vclocks", "1"));
	created = true;
	index = find_child(-1);
	a = open_clock(index, O_RDWR);
	check(!ioctl(a, PTP_CLOCK_GETCAPS, &child));
	check(!child.n_pins);
	if (unsupported) {
		check(!child.n_ext_ts);
		check(request(a, EDGES) < 0 && errno == EINVAL);
		check(!store("n_vclocks", "0"));
		created = false;
	} else {
		check(child.n_ext_ts == caps.n_ext_ts);
		check(request(a, EDGES & ~PTP_FALLING_EDGE) < 0 &&
		      errno == EBUSY);
		check(!request(parent, 0));
		capturing = false;
		while (ready(parent, 0))
			event(parent);
		check(!store("n_vclocks", "2"));
		b = open_clock(find_child(index), O_RDWR);
		test_capture(a, b, index);
		close(b);
	}
	close(a);
	ksft_test_result_pass("Virtual EXTTS (%s)\n", argv[2]);
	ksft_finished();
}

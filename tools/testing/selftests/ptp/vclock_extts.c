// SPDX-License-Identifier: GPL-2.0
/*
 * Test external timestamps on PTP virtual clocks
 *
 * Usage: vclock_extts N
 *
 * Needs root, exclusive use of /dev/ptpN and a PPS signal on its channel 0.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/ptp_clock.h>
#include <poll.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#include "kselftest.h"

#define BOTH_EDGES	(PTP_ENABLE_FEATURE | PTP_EXTTS_EDGES)
#define RISING_EDGE	(PTP_ENABLE_FEATURE | PTP_RISING_EDGE)

/* Later tests depend on earlier ones, so give up on the first failure. */
#define check(expr) do {						\
	if (!(expr))							\
		ksft_exit_fail_msg("line %d: %s (errno %d)\n",		\
				   __LINE__, #expr, errno);		\
} while (0)

static char sysfs_dir[64];
static int phc, vclock_a, vclock_b;

static int extts_request(int fd, unsigned int flags)
{
	struct ptp_extts_request req = { .flags = flags };

	return ioctl(fd, PTP_EXTTS_REQUEST2, &req);
}

static int set_n_vclocks(int n)
{
	char path[96];
	FILE *f;

	snprintf(path, sizeof(path), "%s/n_vclocks", sysfs_dir);
	f = fopen(path, "w");
	if (!f)
		return -1;
	fprintf(f, "%d", n);
	return fclose(f);
}

static int get_n_vclocks(void)
{
	char path[96];
	int n = -1;
	FILE *f;

	snprintf(path, sizeof(path), "%s/n_vclocks", sysfs_dir);
	f = fopen(path, "r");
	if (!f)
		return -1;
	if (fscanf(f, "%d", &n) != 1)
		n = -1;
	fclose(f);
	return n;
}

static void cleanup(void)
{
	extts_request(phc, 0);
	set_n_vclocks(0);
}

static int open_clock(int index)
{
	char path[32];

	snprintf(path, sizeof(path), "/dev/ptp%d", index);
	return open(path, O_RDWR);
}

/* Open the PHC's two virtual clocks */
static void open_vclocks(void)
{
	int index, n = 0, fds[2];
	struct dirent *entry;
	DIR *dir;

	check(!set_n_vclocks(2));
	sleep(1);	/* for udev */

	dir = opendir(sysfs_dir);
	check(dir);
	while (n < 2 && (entry = readdir(dir))) {
		if (sscanf(entry->d_name, "ptp%d", &index) != 1)
			continue;
		fds[n] = open_clock(index);
		check(fds[n] >= 0);
		n++;
	}
	closedir(dir);
	check(n == 2);
	vclock_a = fds[0];
	vclock_b = fds[1];
}

static void set_time(int fd, time_t sec)
{
	struct timespec ts = { .tv_sec = sec };

	check(!clock_settime(((~(clockid_t)fd) << 3) | 3, &ts));
}

static bool event_ready(int fd, int timeout)
{
	struct pollfd p = { .fd = fd, .events = POLLIN };

	return poll(&p, 1, timeout) == 1;
}

static void drain(int fd)
{
	struct ptp_extts_event event;

	while (event_ready(fd, 0))
		check(read(fd, &event, sizeof(event)) == sizeof(event));
}

/* Discard queued events and return the seconds of the next one */
static long long next_event(int fd)
{
	struct ptp_extts_event event;

	drain(fd);
	check(event_ready(fd, 2500));
	check(read(fd, &event, sizeof(event)) == sizeof(event));
	check(event.index == 0);
	return event.t.sec;
}

static void test_flags(void)
{
	check(!extts_request(vclock_a, BOTH_EDGES));
	check(extts_request(vclock_b, RISING_EDGE) < 0 && errno == EBUSY);
	check(!extts_request(vclock_b, BOTH_EDGES));
	ksft_test_result_pass("flags\n");
}

static void test_time(void)
{
	long long a, b;

	set_time(vclock_a, 10000);
	set_time(vclock_b, 20000);
	a = next_event(vclock_a);
	b = next_event(vclock_b);
	check(a >= 10000 && a < 10100);
	check(b >= 20000 && b < 20100);
	check(!event_ready(phc, 0));
	ksft_test_result_pass("time\n");
}

static void test_phc(void)
{
	check(!extts_request(phc, BOTH_EDGES));
	next_event(phc);
	next_event(vclock_a);
	check(!extts_request(phc, 0));
	drain(phc);
	next_event(vclock_a);
	check(!event_ready(phc, 0));
	ksft_test_result_pass("PHC enable and disable\n");
}

static void test_disable(void)
{
	check(!extts_request(vclock_a, 0));
	drain(vclock_a);
	next_event(vclock_b);
	check(!event_ready(vclock_a, 0));
	ksft_test_result_pass("virtual clock disable\n");
}

/* Remove a virtual clock that still has the channel enabled */
static void test_remove(void)
{
	check(!set_n_vclocks(0));
	drain(phc);	/* an edge during removal can go to the PHC */
	check(extts_request(vclock_b, BOTH_EDGES) < 0 && errno == ENODEV);
	check(!event_ready(phc, 2500));
	ksft_test_result_pass("removal\n");
}

int main(int argc, char **argv)
{
	struct ptp_clock_caps caps;

	ksft_print_header();
	if (argc != 2 || geteuid())
		ksft_exit_skip("Need root and the number of a PHC with PPS\n");

	snprintf(sysfs_dir, sizeof(sysfs_dir), "/sys/class/ptp/ptp%s", argv[1]);
	if (get_n_vclocks())
		ksft_exit_skip("Need a PHC without virtual clocks\n");
	phc = open_clock(atoi(argv[1]));
	if (phc < 0 || extts_request(phc, BOTH_EDGES))
		ksft_exit_skip("No external timestamps on channel 0\n");
	atexit(cleanup);
	if (!event_ready(phc, 2500))
		ksft_exit_skip("No PPS signal\n");
	next_event(phc);
	check(!extts_request(phc, 0));
	drain(phc);

	open_vclocks();
	check(!ioctl(vclock_a, PTP_CLOCK_GETCAPS, &caps));
	if (!caps.n_ext_ts)
		ksft_exit_skip("Not supported by the driver\n");

	ksft_set_plan(5);
	test_flags();
	test_time();
	test_phc();
	test_disable();
	test_remove();
	ksft_finished();
}

// SPDX-License-Identifier: GPL-2.0
/*
 * Test external timestamps on PTP virtual clocks
 *
 * Usage: vclock_extts /dev/ptpN shared|cycles|unsupported
 *
 * Needs root, exclusive use of the PHC and a PPS signal on its channel 0.
 * The second argument says what to expect from the PHC's driver:
 *   shared       virtual clocks use the ordinary PHC timestamps
 *   cycles       the driver captures a separate cycle counter
 *   unsupported  there is a separate cycle counter that can't be captured
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/ptp_clock.h>
#include <poll.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/timex.h>
#include <time.h>
#include <unistd.h>

#include "../kselftest.h"

#define NSEC_PER_SEC	1000000000LL
#define BOTH_EDGES	(PTP_ENABLE_FEATURE | PTP_EXTTS_EDGES)
#define RISING_EDGE	(PTP_ENABLE_FEATURE | PTP_RISING_EDGE)
/* Longer than the PPS period */
#define EVENT_TIMEOUT	2500
/* 1% in units of 2^-16 ppm */
#define FREQ_1_PERCENT	(10000 << 16)

/* Later tests depend on the state left by earlier ones, so give up on the
 * first failure.
 */
#define check(expr) do {						\
	if (!(expr))							\
		ksft_exit_fail_msg("line %d: %s (errno %d)\n",		\
				   __LINE__, #expr, errno);		\
} while (0)

static int sysfs_dir = -1;
static int phc = -1;
static int vclock_a = -1;
static int vclock_b = -1;
static int index_a;
static bool vclocks_created;
static bool phc_enabled;

static int extts_request(int fd, unsigned int flags)
{
	struct ptp_extts_request req = { .flags = flags };

	return ioctl(fd, PTP_EXTTS_REQUEST2, &req);
}

static void phc_request(unsigned int flags)
{
	check(!extts_request(phc, flags));
	phc_enabled = flags & PTP_ENABLE_FEATURE;
}

static int sysfs_write(const char *attr, const char *value)
{
	int fd = openat(sysfs_dir, attr, O_WRONLY);
	size_t len = strlen(value);
	ssize_t n;

	if (fd < 0)
		return -1;
	n = write(fd, value, len);
	close(fd);
	return n == (ssize_t)len ? 0 : -1;
}

static void set_n_vclocks(const char *n)
{
	check(!sysfs_write("n_vclocks", n));
	vclocks_created = strcmp(n, "0");
}

static void cleanup(void)
{
	if (phc_enabled && extts_request(phc, 0))
		ksft_print_msg("Failed to disable PHC timestamps: %m\n");
	if (vclocks_created && sysfs_write("n_vclocks", "0"))
		ksft_print_msg("Failed to remove virtual clocks: %m\n");
}

/* Find a virtual clock of the PHC other than the excluded one */
static int find_vclock(int exclude)
{
	struct dirent *entry;
	int index;
	DIR *dir;
	char c;

	dir = fdopendir(openat(sysfs_dir, ".", O_RDONLY | O_DIRECTORY));
	check(dir);
	while ((entry = readdir(dir))) {
		if (sscanf(entry->d_name, "ptp%d%c", &index, &c) == 1 &&
		    index != exclude) {
			closedir(dir);
			return index;
		}
	}
	ksft_exit_fail_msg("Missing virtual clock\n");
}

/* Open a clock, giving udev time to create the device node */
static int open_clock(int index, int mode)
{
	char name[64];
	int i, fd;

	snprintf(name, sizeof(name), "/dev/ptp%d", index);
	for (i = 0; i < 100; i++) {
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

static void set_time(int fd, time_t sec)
{
	struct timespec ts = { .tv_sec = sec };

	check(!clock_settime(clock_id(fd), &ts));
}

static long get_freq(int fd)
{
	struct timex tx = {};

	check(!clock_adjtime(clock_id(fd), &tx));
	return tx.freq;
}

static void set_freq(int fd, long freq)
{
	struct timex tx = { .modes = ADJ_FREQUENCY, .freq = freq };

	check(!clock_adjtime(clock_id(fd), &tx));
}

static bool event_ready(int fd, int timeout)
{
	struct pollfd p = { .fd = fd, .events = POLLIN };
	int n;

	n = poll(&p, 1, timeout);
	check(n >= 0 && !(p.revents & (POLLERR | POLLHUP | POLLNVAL)));
	return n == 1;
}

static long long read_event(int fd)
{
	struct ptp_extts_event event;

	check(event_ready(fd, EVENT_TIMEOUT));
	check(read(fd, &event, sizeof(event)) == sizeof(event));
	check(event.index == 0 && event.flags == PTP_EXTTS_EVENT_VALID);
	check(event.t.nsec < NSEC_PER_SEC);
	return event.t.sec * NSEC_PER_SEC + event.t.nsec;
}

static void drain(int fd)
{
	while (event_ready(fd, 0))
		read_event(fd);
}

/* Is the timestamp shortly after the time that the clock was set to? */
static bool is_near(long long ns, time_t sec)
{
	return ns >= sec * NSEC_PER_SEC && ns < (sec + 100) * NSEC_PER_SEC;
}

static void test_unsupported(void)
{
	struct ptp_clock_caps caps;

	set_n_vclocks("1");
	vclock_a = open_clock(find_vclock(-1), O_RDWR);
	check(!ioctl(vclock_a, PTP_CLOCK_GETCAPS, &caps));
	check(!caps.n_ext_ts);
	check(extts_request(vclock_a, BOTH_EDGES) < 0 && errno == EINVAL);
	set_n_vclocks("0");
}

static void test_capabilities(void)
{
	struct ptp_clock_caps phc_caps, caps;

	set_n_vclocks("1");
	index_a = find_vclock(-1);
	vclock_a = open_clock(index_a, O_RDWR);
	check(!ioctl(phc, PTP_CLOCK_GETCAPS, &phc_caps));
	check(!ioctl(vclock_a, PTP_CLOCK_GETCAPS, &caps));
	check(caps.n_ext_ts == phc_caps.n_ext_ts);
	check(!caps.n_pins);
}

/* The PHC's request is older than the virtual clock, but still counts. */
static void test_earlier_phc_request(void)
{
	check(extts_request(vclock_a, RISING_EDGE) < 0 && errno == EBUSY);
	phc_request(0);
	drain(phc);
}

static void test_requests(void)
{
	struct ptp_extts_request v1_req = { .flags = BOTH_EDGES };
	int fd = open_clock(index_a, O_RDONLY);

	set_n_vclocks("2");
	vclock_b = open_clock(find_vclock(index_a), O_RDWR);
	set_time(vclock_a, 10000);
	set_time(vclock_b, 20000);

	check(extts_request(fd, BOTH_EDGES) < 0 && errno == EACCES);
	close(fd);

	/* Repeated enables and disables are harmless. */
	check(!extts_request(vclock_a, BOTH_EDGES));
	check(!extts_request(vclock_a, BOTH_EDGES));
	check(!extts_request(vclock_b, 0));
	check(!extts_request(vclock_b, BOTH_EDGES));

	/* All users of the channel must ask for the same flags. */
	check(extts_request(vclock_b, RISING_EDGE) < 0 && errno == EBUSY);
	check(ioctl(vclock_b, PTP_EXTTS_REQUEST, &v1_req) < 0 && errno == EBUSY);
	check(sysfs_write("extts_enable", "0 1") < 0 && errno == EBUSY);
}

static void test_time_domains(void)
{
	check(is_near(read_event(vclock_a), 10000));
	check(is_near(read_event(vclock_b), 20000));
	check(!event_ready(phc, 0));
}

static void test_phc_joins_and_leaves(void)
{
	phc_request(BOTH_EDGES);
	read_event(phc);
	drain(vclock_b);
	read_event(vclock_b);

	phc_request(0);
	drain(phc);
	drain(vclock_b);
	read_event(vclock_b);
	check(!event_ready(phc, 0));
}

static void test_masks(void)
{
	int fd = open_clock(index_a, O_RDONLY);
	unsigned int channel = 0;

	check(!ioctl(fd, PTP_MASK_CLEAR_ALL));
	drain(fd);
	drain(vclock_a);
	read_event(vclock_a);
	check(!event_ready(fd, 0));

	check(!ioctl(fd, PTP_MASK_EN_SINGLE, &channel));
	read_event(fd);
	close(fd);
}

/* Changing or disabling a clock does not alter timestamps already queued. */
static void test_queued_timestamps(void)
{
	int fd = open_clock(index_a, O_RDONLY);
	long long expected, ns;

	/* Both queues get this event. Leave it in the one of vclock_a. */
	expected = read_event(fd);
	check(event_ready(vclock_a, EVENT_TIMEOUT));
	set_time(vclock_a, 30000);
	set_freq(vclock_a, FREQ_1_PERCENT);
	check(!extts_request(vclock_a, 0));

	do {
		ns = read_event(vclock_a);
	} while (ns < expected);
	check(ns == expected);
	close(fd);
}

static void test_disable_one(void)
{
	drain(vclock_a);
	drain(vclock_b);
	read_event(vclock_b);
	check(!event_ready(vclock_a, 0));
	check(!event_ready(phc, 0));
}

/* vclock_a runs 1% faster than vclock_b. */
static void test_rates(void)
{
	long long a, b;

	check(!extts_request(vclock_a, BOTH_EDGES));

	/* Start in a gap between edges, so that both see the same ones. */
	do {
		drain(vclock_a);
		drain(vclock_b);
	} while (event_ready(vclock_a, 10) || event_ready(vclock_b, 0));

	/* Skip one edge to measure a whole period. */
	a = read_event(vclock_a);
	b = read_event(vclock_b);
	check(is_near(a, 30000) && is_near(b, 20000));
	read_event(vclock_a);
	read_event(vclock_b);
	a = read_event(vclock_a) - a;
	b = read_event(vclock_b) - b;
	check(b > 1000000 && llabs(a - b - b / 100) <= 2);

	check(get_freq(vclock_a) == FREQ_1_PERCENT);
	check(get_freq(vclock_b) == 0);
}

/* Remove vclock_b while both are enabled, keeping it open. */
static void test_removal(void)
{
	set_n_vclocks("1");
	check(extts_request(vclock_b, BOTH_EDGES) < 0 && errno == ENODEV);
	drain(vclock_a);
	check(is_near(read_event(vclock_a), 30000));

	set_n_vclocks("0");
	check(!event_ready(phc, 0));
}

static const struct {
	const char *name;
	void (*run)(void);
} tests[] = {
	{ "capabilities", test_capabilities },
	{ "earlier PHC request", test_earlier_phc_request },
	{ "requests", test_requests },
	{ "time domains", test_time_domains },
	{ "PHC joins and leaves", test_phc_joins_and_leaves },
	{ "per-open masks", test_masks },
	{ "queued timestamps", test_queued_timestamps },
	{ "disable one clock", test_disable_one },
	{ "rates", test_rates },
	{ "removal", test_removal },
};

static void open_phc(const char *path)
{
	struct ptp_clock_caps caps;
	char buf[64], c;
	int index, fd;

	if (sscanf(path, "/dev/ptp%d%c", &index, &c) != 1)
		ksft_exit_fail_msg("Expected /dev/ptpN\n");

	phc = open(path, O_RDWR);
	snprintf(buf, sizeof(buf), "/sys/class/ptp/ptp%d", index);
	sysfs_dir = open(buf, O_RDONLY | O_DIRECTORY);
	if (phc < 0 || sysfs_dir < 0 ||
	    ioctl(phc, PTP_CLOCK_GETCAPS, &caps) || !caps.n_ext_ts)
		ksft_exit_skip("No PHC with external timestamps\n");

	fd = openat(sysfs_dir, "n_vclocks", O_RDONLY);
	if (fd < 0 || read(fd, buf, sizeof(buf)) != 2 || buf[0] != '0')
		ksft_exit_skip("Need a PHC with no virtual clocks\n");
	close(fd);
}

static void check_cycles(bool expected)
{
	struct ptp_sys_offset_extended offset = { .n_samples = 1 };
	int ret = ioctl(phc, PTP_SYS_OFFSET_EXTENDED_CYCLES, &offset);

	if (expected)
		check(!ret);
	else
		check(ret < 0 && errno == EOPNOTSUPP);
}

int main(int argc, char **argv)
{
	unsigned int i;

	ksft_print_header();
	if (argc != 3 || geteuid())
		ksft_exit_skip("Need root, a PHC with PPS and its type\n");
	if (strcmp(argv[2], "shared") && strcmp(argv[2], "cycles") &&
	    strcmp(argv[2], "unsupported"))
		ksft_exit_fail_msg("Expected shared, cycles or unsupported\n");

	open_phc(argv[1]);
	atexit(cleanup);
	check_cycles(strcmp(argv[2], "shared"));

	if (!strcmp(argv[2], "unsupported")) {
		ksft_set_plan(1);
		test_unsupported();
		ksft_test_result_pass("unsupported\n");
		ksft_finished();
	}

	/* Leave this enabled for test_earlier_phc_request(). */
	if (extts_request(phc, BOTH_EDGES))
		ksft_exit_skip("Need both edges on channel 0\n");
	phc_enabled = true;
	if (!event_ready(phc, EVENT_TIMEOUT))
		ksft_exit_skip("No PPS signal\n");

	ksft_set_plan(ARRAY_SIZE(tests));
	for (i = 0; i < ARRAY_SIZE(tests); i++) {
		tests[i].run();
		ksft_test_result_pass("%s\n", tests[i].name);
	}
	ksft_finished();
}

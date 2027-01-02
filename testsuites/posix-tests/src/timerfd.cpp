// needed to avoid redefinitions in linux/timerfd.h
#ifdef _GNU_SOURCE
#undef _GNU_SOURCE
#endif

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <sys/ioctl.h>
#include <sys/time.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>

// avoid flock redefinition
#define HAVE_ARCH_STRUCT_FLOCK
#include <linux/timerfd.h>

#include "testsuite.hpp"

DEFINE_TEST(timerfd, ([] {
	int t = timerfd_create(CLOCK_MONOTONIC, 0);
	assert(t > 0);

	struct itimerspec its;
	int ret = timerfd_gettime(t, &its);
	assert(ret == 0);
	assert(!its.it_value.tv_sec);
	assert(!its.it_value.tv_nsec);
	assert(!its.it_interval.tv_sec);
	assert(!its.it_interval.tv_nsec);

	struct itimerspec new_its {
		.it_interval = {0, 0},
		.it_value = {0, 100'000'000},
	};
	ret = timerfd_settime(t, 0, &new_its, &its);
	assert(ret == 0);
	assert(!its.it_value.tv_sec);
	assert(!its.it_value.tv_nsec);
	assert(!its.it_interval.tv_sec);
	assert(!its.it_interval.tv_nsec);

	ret = timerfd_gettime(t, &its);
	assert(ret == 0);
	assert(!its.it_value.tv_sec);
	assert(its.it_value.tv_nsec);
	assert(!its.it_interval.tv_sec);
	assert(!its.it_interval.tv_nsec);

	struct timeval before;
	gettimeofday(&before, nullptr);
	assert(ret == 0);
	uint64_t ev = 0;
	ret = read(t, &ev, sizeof(ev));
	struct timeval after;
	gettimeofday(&after, nullptr);

	assert(ret == sizeof(ev));
	assert(ev == 1);

	struct timeval diff = {};
	timersub(&after, &before, &diff);
	assert(diff.tv_sec || diff.tv_usec);

	fcntl(t, F_SETFL, fcntl(t, F_GETFL, 0) | O_NONBLOCK);

	ret = timerfd_settime(t, 0, &new_its, &its);
	assert(ret == 0);

	ret = read(t, &ev, sizeof(ev));
	assert(ret == -1);
	assert(errno == EAGAIN);

	uint64_t ticks = 0x1337'0069'0420'DEAD;
	ret = ioctl(t, TFD_IOC_SET_TICKS, &ticks);
	assert(ret == 0);
	ret = read(t, &ev, sizeof(ev));
	assert(ret == sizeof(ev));
	assert(ev == 0x1337'0069'0420'DEAD);
}));

DEFINE_TEST(timerfd_disarm_clears_expirations, ([] {
	int t = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK);
	assert(t > 0);

	struct itimerspec arm {
		.it_interval = {0, 0},
		.it_value = {0, 1'000'000},
	};
	int ret = timerfd_settime(t, 0, &arm, nullptr);
	assert(ret == 0);

	struct pollfd pfd{.fd = t, .events = POLLIN, .revents = 0};
	ret = poll(&pfd, 1, 1000);
	assert(ret == 1);
	assert(pfd.revents & POLLIN);

	// Disarm without reading the pending expiration.
	struct itimerspec disarm {};
	ret = timerfd_settime(t, 0, &disarm, nullptr);
	assert(ret == 0);

	pfd.revents = 0;
	ret = poll(&pfd, 1, 0);
	assert(ret == 0);

	uint64_t ev = 0;
	ret = read(t, &ev, sizeof(ev));
	assert(ret == -1);
	assert(errno == EAGAIN);

	close(t);
}));

// Programs that display clocks use this to get woken up at each full minute.
DEFINE_TEST(timerfd_realtime_interval_since_epoch, ([] {
	int t = timerfd_create(CLOCK_REALTIME, 0);
	assert(t > 0);

	struct timespec before;
	int ret = clock_gettime(CLOCK_REALTIME, &before);
	assert(ret == 0);

	struct itimerspec its {
		.it_interval = {1, 0},
		.it_value = {1, 0},
	};
	ret = timerfd_settime(t, TFD_TIMER_ABSTIME, &its, nullptr);
	assert(ret == 0);

	// Expirations since the epoch are reported at once.
	uint64_t ev = 0;
	ssize_t n = read(t, &ev, sizeof(ev));
	assert(n == sizeof(ev));
	assert(ev >= static_cast<uint64_t>(before.tv_sec));
	assert(ev <= static_cast<uint64_t>(before.tv_sec) + 5);

	// Afterwards, the timer expires at full seconds.
	n = read(t, &ev, sizeof(ev));
	assert(n == sizeof(ev));
	assert(ev == 1);
	struct timespec after;
	ret = clock_gettime(CLOCK_REALTIME, &after);
	assert(ret == 0);
	assert(after.tv_nsec < 500'000'000);

	close(t);
}));

// Each read can report a large number of expirations; the timer must not starve the rest of the system.
DEFINE_TEST(timerfd_realtime_tiny_interval, ([] {
	int t = timerfd_create(CLOCK_REALTIME, 0);
	assert(t > 0);

	struct itimerspec its {
		.it_interval = {0, 1},
		.it_value = {1, 0},
	};
	int ret = timerfd_settime(t, TFD_TIMER_ABSTIME, &its, nullptr);
	assert(ret == 0);

	for(int i = 0; i < 10; ++i) {
		uint64_t ev = 0;
		ssize_t n = read(t, &ev, sizeof(ev));
		assert(n == sizeof(ev));
		assert(ev);
	}

	its = {};
	ret = timerfd_settime(t, 0, &its, nullptr);
	assert(ret == 0);

	struct pollfd pfd{.fd = t, .events = POLLIN, .revents = 0};
	ret = poll(&pfd, 1, 50);
	assert(ret == 0);

	close(t);
}));

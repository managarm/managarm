#include <assert.h>
#include <errno.h>
#include <poll.h>
#include <stdint.h>
#include <stdlib.h>
#include <sys/time.h>
#include <sys/timerfd.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "testsuite.hpp"

namespace {

int64_t get_nanos(clockid_t clock) {
	struct timespec ts;
	int ret = clock_gettime(clock, &ts);
	assert(!ret);
	return ts.tv_sec * 1'000'000'000 + ts.tv_nsec;
}

void set_realtime(int64_t nanos) {
	struct timespec ts{.tv_sec = nanos / 1'000'000'000, .tv_nsec = nanos % 1'000'000'000};
	int ret = clock_settime(CLOCK_REALTIME, &ts);
	assert(!ret);
}

int try_set_realtime(time_t sec, long nsec) {
	struct timespec ts{.tv_sec = sec, .tv_nsec = nsec};
	return clock_settime(CLOCK_REALTIME, &ts);
}

// Undoes changes of CLOCK_REALTIME.
struct realtime_guard {
	realtime_guard()
	: offset{get_nanos(CLOCK_REALTIME) - get_nanos(CLOCK_MONOTONIC)} { }

	~realtime_guard() {
		set_realtime(get_nanos(CLOCK_MONOTONIC) + offset);
	}

	int64_t offset;
};

template<typename F>
void run_unprivileged(F f) {
	pid_t pid = fork();
	assert(pid >= 0);
	if(!pid) {
		int ret = setuid(1000);
		assert(!ret);
		f();
		_exit(0);
	}
	int status;
	pid_t waited = waitpid(pid, &status, 0);
	assert(waited == pid);
	assert(WIFEXITED(status) && !WEXITSTATUS(status));
}

bool is_readable(int fd, int timeout) {
	struct pollfd pfd{.fd = fd, .events = POLLIN, .revents = 0};
	int ret = poll(&pfd, 1, timeout);
	assert(ret >= 0);
	return pfd.revents & POLLIN;
}

int create_timer(int64_t realtime, int flags) {
	int fd = timerfd_create(CLOCK_REALTIME, TFD_NONBLOCK);
	assert(fd >= 0);
	struct itimerspec its{
		.it_interval = {},
		.it_value = {.tv_sec = realtime / 1'000'000'000, .tv_nsec = realtime % 1'000'000'000}
	};
	int ret = timerfd_settime(fd, TFD_TIMER_ABSTIME | flags, &its, nullptr);
	assert(!ret);
	return fd;
}

constexpr int64_t second = 1'000'000'000;
constexpr int64_t hour = 3600 * second;

} // anonymous namespace

DEFINE_TEST(clock_settime, ([] {
	if(geteuid())
		skip_test("requires root");
	realtime_guard guard;

	set_realtime(get_nanos(CLOCK_REALTIME) + hour);
	auto offset = get_nanos(CLOCK_REALTIME) - get_nanos(CLOCK_MONOTONIC);
	assert(offset > guard.offset + hour - second);
	assert(offset < guard.offset + hour + second);

	struct timeval tv;
	int ret = gettimeofday(&tv, nullptr);
	assert(!ret);
	tv.tv_sec -= 2 * 3600;
	ret = settimeofday(&tv, nullptr);
	assert(!ret);
	offset = get_nanos(CLOCK_REALTIME) - get_nanos(CLOCK_MONOTONIC);
	assert(offset > guard.offset - hour - second);
	assert(offset < guard.offset - hour + second);
}));

DEFINE_TEST(clock_settime_errors, ([] {
	if(geteuid())
		skip_test("requires root");
	realtime_guard guard;
	auto now = time(nullptr);

	assert(try_set_realtime(now, -1) == -1 && errno == EINVAL);
	assert(try_set_realtime(now, 1'000'000'000) == -1 && errno == EINVAL);
	assert(try_set_realtime(-1, 0) == -1 && errno == EINVAL);
	assert(try_set_realtime(INT64_MAX, 0) == -1 && errno == EINVAL);
	assert(try_set_realtime(INT64_MAX / second, 0) == -1 && errno == EINVAL);
	// The system cannot have booted before the epoch.
	assert(try_set_realtime(0, 0) == -1 && errno == EINVAL);

	struct timespec ts{.tv_sec = now, .tv_nsec = 0};
	assert(clock_settime(CLOCK_MONOTONIC, &ts) == -1 && errno == EINVAL);

	run_unprivileged([&] {
		assert(try_set_realtime(now, 0) == -1 && errno == EPERM);
	});
}));

DEFINE_TEST(clock_settime_concurrent_reads, ([] {
	if(geteuid())
		skip_test("requires root");
	realtime_guard guard;
	auto deadline = get_nanos(CLOCK_MONOTONIC) + second;

	pid_t pids[3];
	for(auto &pid : pids) {
		pid = fork();
		assert(pid >= 0);
		if(!pid) {
			while(get_nanos(CLOCK_MONOTONIC) < deadline) {
				// The clock is always set to one of two offsets; torn reads yield different ones.
				auto before = get_nanos(CLOCK_MONOTONIC);
				auto realtime = get_nanos(CLOCK_REALTIME);
				auto after = get_nanos(CLOCK_MONOTONIC);
				auto slack = after - before + second / 2;
				auto delta = realtime - before - guard.offset;
				assert(llabs(delta) < slack || llabs(delta - hour) < slack);
			}
			_exit(0);
		}
	}

	for(int i = 0; get_nanos(CLOCK_MONOTONIC) < deadline; ++i)
		set_realtime(get_nanos(CLOCK_MONOTONIC) + guard.offset + (i % 2 ? 0 : hour));

	for(auto pid : pids) {
		int status;
		pid_t waited = waitpid(pid, &status, 0);
		assert(waited == pid);
		assert(WIFEXITED(status) && !WEXITSTATUS(status));
	}
}));

DEFINE_TEST(realtime_timers_follow_clock, ([] {
	if(geteuid())
		skip_test("requires root");
	realtime_guard guard;
	auto start = get_nanos(CLOCK_REALTIME);

	int early = create_timer(start + hour, 0);
	assert(!is_readable(early, 100));
	set_realtime(start + 2 * hour);
	assert(is_readable(early, 1000));
	uint64_t expirations;
	ssize_t n = read(early, &expirations, sizeof(expirations));
	assert(n == sizeof(expirations));
	assert(expirations == 1);
	close(early);

	int late = create_timer(start + 2 * hour + second, 0);
	set_realtime(start);
	assert(!is_readable(late, 1500));
	struct itimerspec its;
	int ret = timerfd_gettime(late, &its);
	assert(!ret);
	assert(its.it_value.tv_sec > 7000);
	close(late);
}));

DEFINE_TEST(timerfd_cancel_on_set, ([] {
	if(geteuid())
		skip_test("requires root");
	realtime_guard guard;
	auto start = get_nanos(CLOCK_REALTIME);

	int cancelable = create_timer(start + 10 * hour, TFD_TIMER_CANCEL_ON_SET);
	int other = create_timer(start + 10 * hour, 0);
	assert(!is_readable(cancelable, 0));

	uint64_t expirations;
	for(int i = 1; i < 3; ++i) {
		set_realtime(start + i * hour);
		assert(is_readable(cancelable, 1000));
		ssize_t n = read(cancelable, &expirations, sizeof(expirations));
		assert(n == -1 && errno == ECANCELED);
		assert(!is_readable(cancelable, 0));
		n = read(cancelable, &expirations, sizeof(expirations));
		assert(n == -1 && errno == EAGAIN);
		assert(!is_readable(other, 0));
	}

	// The timer stays armed.
	set_realtime(start + 11 * hour);
	assert(is_readable(other, 1000));
	assert(is_readable(cancelable, 1000));

	close(cancelable);
	close(other);
}));

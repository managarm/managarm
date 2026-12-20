#include <cassert>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <initializer_list>
#include <poll.h>
#include <unistd.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <string>
#include <vector>

#include "testsuite.hpp"

DEFINE_TEST(inotify_unlink_child, ([] {
	int e;

	char dirPath[32];
	strcpy(dirPath, "/tmp/posix-tests.XXXXXX");
	if(!mkdtemp(dirPath))
		assert(!"mkdtemp() failed");

	char filePath[64];
	sprintf(filePath, "%s/foobar", dirPath);
	int ffd = creat(filePath, 0644);
	assert(ffd > 0);
	close(ffd);

	int ifd = inotify_init();
	assert(ifd > 0);
	int wd = inotify_add_watch(ifd, dirPath, IN_DELETE);
	assert(wd >= 0);

	// Trigger inotify.
	e = unlink(filePath);
	assert(!e);

	char buffer[(sizeof(inotify_event) + NAME_MAX + 1) * 3];
	auto chunk = read(ifd, buffer, sizeof(inotify_event) + NAME_MAX + 1);
	assert(chunk > 0);

	inotify_event evtHeader;
	memcpy(&evtHeader, buffer, sizeof(inotify_event));
	assert(evtHeader.wd == wd);
	assert(evtHeader.mask & IN_DELETE);

	std::string evtName{buffer + sizeof(inotify_event), strnlen(buffer + sizeof(inotify_event), evtHeader.len)};
	assert(evtName == "foobar");

	close(ifd);
	//e = rmdir(dirPath);
	//assert(!e);

	ifd = inotify_init1(IN_NONBLOCK);
	assert(ifd > 0);
	char testfile[27] = "/tmp/posix-test-fileXXXXXX";
	int fd = mkstemp(testfile);
	assert(fd >= 0);

	int ifd2 = inotify_init1(IN_NONBLOCK);
	assert(ifd2 > 0);

	wd = inotify_add_watch(ifd, testfile, IN_MODIFY | IN_ACCESS | IN_DELETE_SELF | IN_CLOSE_WRITE);
	assert(wd >= 0);

	write(fd, &fd, sizeof(fd));
	lseek(fd, 0, SEEK_SET);
	int discard;
	read(fd, &discard, sizeof(discard));
	write(fd, &fd, sizeof(fd));

	memset(buffer, 0, sizeof(buffer));
	chunk = read(ifd, buffer, sizeof(buffer));
	assert(chunk > 0 && size_t(chunk) >= sizeof(inotify_event));

	size_t offset = 0;
	for(uint32_t mask : {IN_MODIFY, IN_ACCESS, IN_MODIFY}) {
		assert(offset + sizeof(evtHeader) <= size_t(chunk));
		memcpy(&evtHeader, buffer + offset, sizeof(evtHeader));
		assert(evtHeader.wd == wd);
		assert(evtHeader.mask == mask);
		offset += sizeof(evtHeader) + evtHeader.len;
	}
	assert(offset == size_t(chunk));

	memset(buffer, 0, sizeof(buffer));
	chunk = read(ifd, buffer, sizeof(inotify_event) + NAME_MAX + 1);
	assert(chunk == -1);

	int wd2 = inotify_add_watch(ifd2, testfile, IN_MODIFY | IN_ACCESS | IN_DELETE_SELF | IN_CLOSE_WRITE);
	assert(wd2 >= 0);
	inotify_rm_watch(ifd2, wd2);

	memset(buffer, 0, sizeof(buffer));
	chunk = read(ifd2, buffer, sizeof(inotify_event) + NAME_MAX + 1);
	assert(chunk > 0);

	memcpy(&evtHeader, buffer, sizeof(inotify_event));
	assert(evtHeader.wd == wd);
	assert((evtHeader.mask & IN_IGNORED) == IN_IGNORED);

	close(fd);

	memset(buffer, 0, sizeof(buffer));
	chunk = read(ifd, buffer, sizeof(inotify_event) + NAME_MAX + 1);
	assert(chunk > 0);

	memcpy(&evtHeader, buffer, sizeof(inotify_event));
	assert(evtHeader.wd == wd);
	assert((evtHeader.mask & IN_CLOSE_WRITE) == IN_CLOSE_WRITE);

	e = unlink(testfile);
	assert(!e);

	memset(buffer, 0, sizeof(buffer));
	chunk = read(ifd, buffer, sizeof(inotify_event) + NAME_MAX + 1);
	assert(chunk > 0);

	memcpy(&evtHeader, buffer, sizeof(inotify_event));
	assert(evtHeader.wd == wd);
	assert((evtHeader.mask & IN_DELETE_SELF) == IN_DELETE_SELF);
}))

DEFINE_TEST(inotify_coalescing_across_watches, ([] {
	char dirPath[] = "/tmp/posix-tests-inotify.XXXXXX";
	auto dir = mkdtemp(dirPath);
	assert(dir);

	int ifd = inotify_init1(IN_NONBLOCK);
	assert(ifd >= 0);

	int watches[2];
	int watchIndex = 0;
	for(const char *subdir : {"/a", "/b"}) {
		std::string parent = std::string{dirPath} + subdir;
		int ret = mkdir(parent.c_str(), 0700);
		assert(!ret);
		std::string path = parent + "/state";
		int fd = creat(path.c_str(), 0600);
		assert(fd >= 0);
		int wd = inotify_add_watch(ifd, path.c_str(), IN_MODIFY);
		assert(wd >= 0);
		watches[watchIndex++] = wd;

		for(int i = 0; i < 2; ++i) {
			auto written = write(fd, "x", 1);
			assert(written == 1);
		}
		ret = close(fd);
		assert(!ret);
	}
	assert(watches[0] != watches[1]);

	char buffer[(sizeof(inotify_event) + NAME_MAX + 1) * 2];
	auto chunk = read(ifd, buffer, sizeof(buffer));
	assert(chunk > 0);
	size_t offset = 0;
	for(int wd : watches) {
		inotify_event event;
		assert(offset + sizeof(event) <= size_t(chunk));
		memcpy(&event, buffer + offset, sizeof(event));
		assert(event.wd == wd);
		assert(event.mask == IN_MODIFY);
		offset += sizeof(event) + event.len;
	}
	assert(offset == size_t(chunk));

	int ret = close(ifd);
	assert(!ret);
	for(const char *subdir : {"/a", "/b"}) {
		std::string parent = std::string{dirPath} + subdir;
		ret = unlink((parent + "/state").c_str());
		assert(!ret);
		ret = rmdir(parent.c_str());
		assert(!ret);
	}
	ret = rmdir(dirPath);
	assert(!ret);
}))

DEFINE_TEST(inotify_coalescing_create_delete, ([] {
	char dirPath[] = "/tmp/posix-tests-inotify.XXXXXX";
	auto dir = mkdtemp(dirPath);
	assert(dir);
	std::string path = std::string{dirPath} + "/state";

	int ifd = inotify_init1(IN_NONBLOCK);
	assert(ifd >= 0);
	int wd = inotify_add_watch(ifd, dirPath, IN_CREATE | IN_DELETE);
	assert(wd >= 0);

	auto createFile = [&] {
		int fd = creat(path.c_str(), 0600);
		assert(fd >= 0);
		int ret = close(fd);
		assert(!ret);
	};
	auto checkEvents = [&](std::initializer_list<uint32_t> masks) {
		char buffer[(sizeof(inotify_event) + NAME_MAX + 1) * 3];
		auto chunk = read(ifd, buffer, sizeof(buffer));
		assert(chunk > 0);
		size_t offset = 0;
		for(auto mask : masks) {
			inotify_event event;
			assert(offset + sizeof(event) <= size_t(chunk));
			memcpy(&event, buffer + offset, sizeof(event));
			assert(event.wd == wd);
			assert(event.mask == mask);
			assert(event.cookie == 0);
			offset += sizeof(event);
			assert(event.len && offset + event.len <= size_t(chunk));
			assert(std::string(buffer + offset, strnlen(buffer + offset, event.len)) == "state");
			offset += event.len;
		}
		assert(offset == size_t(chunk));
	};

	createFile();
	int ret = unlink(path.c_str());
	assert(!ret);
	createFile();
	checkEvents({IN_CREATE, IN_DELETE, IN_CREATE});
	ret = unlink(path.c_str());
	assert(!ret);
	checkEvents({IN_DELETE});

	ret = mkdir(path.c_str(), 0700);
	assert(!ret);
	ret = rmdir(path.c_str());
	assert(!ret);
	createFile();
	checkEvents({IN_CREATE | IN_ISDIR, IN_DELETE | IN_ISDIR, IN_CREATE});

	int updatedWd = inotify_add_watch(ifd, dirPath, IN_CREATE);
	assert(updatedWd == wd);
	ret = unlink(path.c_str());
	assert(!ret);
	ret = mkdir(path.c_str(), 0700);
	assert(!ret);
	ret = rmdir(path.c_str());
	assert(!ret);
	createFile();
	checkEvents({IN_CREATE | IN_ISDIR, IN_CREATE});

	ret = close(ifd);
	assert(!ret);
	ret = unlink(path.c_str());
	assert(!ret);
	ret = rmdir(dirPath);
	assert(!ret);
}))

DEFINE_TEST(inotify_watch_retirement, ([] {
	int ifd = inotify_init1(IN_NONBLOCK);
	assert(ifd >= 0);

	struct Scenario {
		int mask;
		bool removeFirst;
		int wd;
	};
	Scenario scenarios[] = {
		{IN_DELETE_SELF, false, -1},
		{IN_DELETE_SELF, false, -1},
		{IN_MODIFY, false, -1},
		{IN_DELETE_SELF, true, -1},
	};

	// Leave the events queued across deletions so descriptor reuse is exercised on Managarm.
	int expectedBytes = 0;
	for(auto &scenario : scenarios) {
		char path[] = "/tmp/posix-tests-inotify.XXXXXX";
		int fd = mkstemp(path);
		assert(fd >= 0);
		int ret = close(fd);
		assert(!ret);

		scenario.wd = inotify_add_watch(ifd, path, scenario.mask);
		assert(scenario.wd >= 0);
		if(scenario.removeFirst) {
			ret = inotify_rm_watch(ifd, scenario.wd);
			assert(!ret);
		}
		ret = unlink(path);
		assert(!ret);

		expectedBytes += sizeof(inotify_event);
		if(!scenario.removeFirst && (scenario.mask & IN_DELETE_SELF))
			expectedBytes += sizeof(inotify_event);
		// The unlink request can still hold the tmpfs node when it sends its reply.
		auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{1};
		int pending;
		while(true) {
			ret = ioctl(ifd, FIONREAD, &pending);
			assert(!ret);
			if(pending >= expectedBytes || std::chrono::steady_clock::now() >= deadline)
				break;
			usleep(1000);
		}
		assert(pending == expectedBytes);

		ret = inotify_rm_watch(ifd, scenario.wd);
		assert(ret == -1 && errno == EINVAL);
	}

	char buffer[sizeof(inotify_event) * 6];
	auto chunk = read(ifd, buffer, sizeof(buffer));
	assert(chunk == static_cast<ssize_t>(sizeof(buffer)));
	size_t offset = 0;
	auto checkEvent = [&](int wd, uint32_t mask) {
		inotify_event event;
		memcpy(&event, buffer + offset, sizeof(event));
		assert(event.wd == wd);
		assert(event.mask == mask);
		assert(event.len == 0);
		offset += sizeof(event);
	};
	for(const auto &scenario : scenarios) {
		if(!scenario.removeFirst && (scenario.mask & IN_DELETE_SELF))
			checkEvent(scenario.wd, IN_DELETE_SELF);
		checkEvent(scenario.wd, IN_IGNORED);
	}

	chunk = read(ifd, buffer, sizeof(buffer));
	assert(chunk == -1 && errno == EAGAIN);
	int ret = close(ifd);
	assert(!ret);
}))

DEFINE_TEST(inotify_fionread, ([] {
	int ret = 0;
	char dirPath[] = "/tmp/posix-tests-inotify.XXXXXX";
	auto mkdtempResult = mkdtemp(dirPath);
	assert(mkdtempResult);

	int ifd = inotify_init();
	assert(ifd >= 0);
	int wd = inotify_add_watch(ifd, dirPath, IN_CREATE);
	assert(wd >= 0);

	const char *names[] = {"a", "a-longer-name"};
	for(const char *name : names) {
		std::string path = std::string{dirPath} + "/" + name;
		int fd = creat(path.c_str(), 0644);
		assert(fd >= 0);
		ret = close(fd);
		assert(!ret);
	}

	pollfd pfd{ifd, POLLIN, 0};
	ret = poll(&pfd, 1, 1000);
	assert(ret == 1);
	assert(pfd.revents & POLLIN);

	int pending = -1;
	ret = ioctl(ifd, FIONREAD, &pending);
	assert(!ret);
	assert(pending >= 2 * static_cast<int>(sizeof(inotify_event)));

	std::vector<char> buffer(pending);
	ssize_t chunk = read(ifd, buffer.data(), buffer.size());
	assert(chunk == pending);

	int remaining = -1;
	ret = ioctl(ifd, FIONREAD, &remaining);
	assert(!ret);
	assert(!remaining);

	bool sawShortName = false;
	bool sawLongName = false;
	size_t offset = 0;
	while(offset < buffer.size()) {
		assert(buffer.size() - offset >= sizeof(inotify_event));
		inotify_event event;
		memcpy(&event, buffer.data() + offset, sizeof(event));
		assert(event.wd == wd);
		assert(event.mask & IN_CREATE);

		size_t eventSize = sizeof(inotify_event) + event.len;
		assert(eventSize <= buffer.size() - offset);
		const char *eventName = buffer.data() + offset + sizeof(inotify_event);
		std::string name{eventName, strnlen(eventName, event.len)};
		sawShortName |= name == names[0];
		sawLongName |= name == names[1];
		offset += eventSize;
	}
	assert(offset == buffer.size());
	assert(sawShortName && sawLongName);

	ret = close(ifd);
	assert(!ret);
	for(const char *name : names) {
		std::string path = std::string{dirPath} + "/" + name;
		ret = unlink(path.c_str());
		assert(!ret);
	}
	ret = rmdir(dirPath);
	assert(!ret);
}))

DEFINE_TEST(inotify_watch_descriptor_reuse, ([] {
	char path[] = "/tmp/posix-tests-inotify.XXXXXX";
	int fd = mkstemp(path);
	assert(fd >= 0);
	int ifd = inotify_init1(IN_NONBLOCK);
	assert(ifd >= 0);

	int first = inotify_add_watch(ifd, path, IN_MODIFY);
	assert(first > 0);
	assert(inotify_rm_watch(ifd, first) == 0);
	int second = inotify_add_watch(ifd, path, IN_MODIFY);
	assert(second > 0 && second != first);
	assert(inotify_rm_watch(ifd, second) == 0);
	int third = inotify_add_watch(ifd, path, IN_MODIFY);
	assert(third > 0 && third != first && third != second);

	// Both removal events must still identify their original watches.
	inotify_event events[2];
	assert(read(ifd, events, sizeof(events)) == sizeof(events));
	assert(events[0].wd == first && events[0].mask == IN_IGNORED);
	assert(events[1].wd == second && events[1].mask == IN_IGNORED);

	assert(close(ifd) == 0);
	assert(close(fd) == 0);
	assert(unlink(path) == 0);
}))

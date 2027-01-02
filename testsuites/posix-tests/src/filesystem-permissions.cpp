#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <cassert>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <grp.h>
#include <linux/magic.h>
#include <source_location>
#include <string>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

#include <frg/scope_exit.hpp>

#include "testsuite.hpp"

namespace {

void expect_success(int result, std::source_location caller = std::source_location::current()) {
	if(result == 0)
		return;
	int error = errno;
	std::fprintf(stderr, "%s:%u: expected success, got %d (errno %d: %s)\n",
			caller.file_name(), static_cast<unsigned>(caller.line()), result, error, std::strerror(error));
	std::abort();
}

void expect_error(int result, int expected, std::source_location caller = std::source_location::current()) {
	int error = errno;
	if(result == -1 && error == expected)
		return;
	std::fprintf(stderr, "%s:%u: expected errno %d, got result %d (errno %d: %s)\n",
			caller.file_name(), static_cast<unsigned>(caller.line()), expected, result, error, std::strerror(error));
	std::abort();
}

void create_file(const std::string &path, mode_t mode) {
	int fd = open(path.c_str(), O_CREAT | O_EXCL | O_RDWR, mode);
	assert(fd >= 0);
	expect_success(close(fd));
}

void wait_success(pid_t pid) {
	int status;
	assert(waitpid(pid, &status, 0) == pid);
	assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

template<typename Operation>
void run_concurrently(size_t count, Operation operation) {
	int gate[2];
	expect_success(pipe(gate));
	std::vector<pid_t> children;
	for(size_t i = 0; i < count; ++i) {
		auto pid = fork();
		assert(pid >= 0);
		if(!pid) {
			expect_success(close(gate[1]));
			char byte;
			assert(read(gate[0], &byte, 1) == 0);
			expect_success(close(gate[0]));
			operation(i);
			_exit(0);
		}
		children.push_back(pid);
	}
	expect_success(close(gate[0]));
	expect_success(close(gate[1]));
	for(auto pid : children)
		wait_success(pid);
}

void test_namespace_races(const std::string &base) {
	auto shared = base + "/shared";
	run_concurrently(8, [&](size_t) {
		int fd = open(shared.c_str(), O_CREAT | O_RDWR, 0600);
		assert(fd >= 0);
		expect_success(close(fd));
	});
	expect_success(unlink(shared.c_str()));

	auto left = base + "/left";
	auto right = base + "/right";
	expect_success(mkdir(left.c_str(), 0755));
	expect_success(mkdir(right.c_str(), 0755));
	create_file(left + "/a", 0600);
	create_file(right + "/b", 0600);
	run_concurrently(2, [&](size_t i) {
		auto source = i ? right + "/b" : left + "/a";
		auto target = i ? left + "/b" : right + "/a";
		for(int n = 0; n < 16; ++n) {
			expect_success(rename(source.c_str(), target.c_str()));
			expect_success(rename(target.c_str(), source.c_str()));
		}
	});
	expect_success(unlink((left + "/a").c_str()));
	expect_success(unlink((right + "/b").c_str()));

	int held = open(right.c_str(), O_DIRECTORY | O_RDONLY);
	assert(held >= 0);
	expect_success(rename(left.c_str(), right.c_str()));
	expect_error(mkdirat(held, "new", 0755), ENOENT);
	expect_error(openat(held, "new", O_CREAT | O_RDWR, 0600), ENOENT);
	expect_error(symlinkat("target", held, "new"), ENOENT);
	expect_success(close(held));
	held = open(right.c_str(), O_DIRECTORY | O_RDONLY);
	assert(held >= 0);
	expect_success(rmdir(right.c_str()));
	expect_error(mkdirat(held, "new", 0755), ENOENT);
	expect_error(openat(held, "new", O_CREAT | O_RDWR, 0600), ENOENT);
	expect_error(symlinkat("target", held, "new"), ENOENT);
	expect_success(close(held));
}

void test_chmod_lookup_race(const std::string &directory, const std::string &file, uid_t uid) {
	int commands[2], replies[2];
	expect_success(pipe(commands));
	expect_success(pipe(replies));
	auto child = fork();
	assert(child >= 0);
	if(!child) {
		expect_success(close(commands[1]));
		expect_success(close(replies[0]));
		expect_success(setresuid(uid, uid, 0));
		for(int i = 0; i < 16; ++i) {
			char started, searchable;
			assert(read(commands[0], &started, 1) == 1);
			int racing = open(file.c_str(), O_RDONLY);
			if(racing >= 0)
				expect_success(close(racing));
			else
				assert(errno == EACCES);
			assert(read(commands[0], &searchable, 1) == 1);
			int fd = open(file.c_str(), O_RDONLY);
			if(searchable) {
				assert(fd >= 0);
				expect_success(close(fd));
			} else {
				expect_error(fd, EACCES);
			}
			assert(write(replies[1], &searchable, 1) == 1);
		}
		_exit(0);
	}
	expect_success(close(commands[0]));
	expect_success(close(replies[1]));
	for(int i = 0; i < 16; ++i) {
		char searchable = i % 2 == 0;
		assert(write(commands[1], &searchable, 1) == 1);
		expect_success(chmod(directory.c_str(), searchable ? 0711 : 0700));
		assert(write(commands[1], &searchable, 1) == 1);
		char checked;
		assert(read(replies[0], &checked, 1) == 1 && checked == searchable);
	}
	expect_success(close(commands[1]));
	expect_success(close(replies[0]));
	wait_success(child);
}

void check_public_devices() {
	for(auto path : {"/dev/null", "/dev/zero", "/dev/full", "/dev/random", "/dev/urandom", "/dev/ptmx"}) {
		int fd = open(path, O_RDWR | O_NOCTTY);
		assert(fd >= 0);
		expect_success(close(fd));
	}
	// Opening /dev/tty also requires a controlling terminal.
	expect_success(access("/dev/tty", R_OK | W_OK));
}

std::string tmpfs_scratch_template() {
	// Use an existing mount because Managarm cannot unmount the test filesystem yet.
	const char *candidates[] = {std::getenv("TMPDIR"), "/tmp", "/dev/shm"};
	for(auto path : candidates) {
		struct statfs stats {};
		if(path && *path && statfs(path, &stats) == 0 && stats.f_type == TMPFS_MAGIC)
			return std::string(path) + "/posix-permissions-XXXXXX";
	}
	skip_test("requires an existing tmpfs at TMPDIR, /tmp, or /dev/shm");
}

void test_permissions(bool useTmpfs) {
	if(getuid() != 0 || geteuid() != 0)
		skip_test("requires real and effective UID 0");

#if defined(__managarm__)
	std::string base = "/posix-permissions-XXXXXX";
#else
	std::string base = "/tmp/posix-permissions-XXXXXX";
#endif
	if(useTmpfs)
		base = tmpfs_scratch_template();
	if(!mkdtemp(base.data())) {
		std::perror(base.c_str());
		std::abort();
	}
	frg::scope_exit removeScratch{[&] { expect_success(rmdir(base.c_str())); }};

	expect_success(chmod(base.c_str(), 0755));
	test_namespace_races(base);
	auto restricted = base + "/restricted";
	auto coldBefore = base + "/cold-before";
	auto cold = base + "/cold";
	auto coldMissing = cold + "/absent";
	auto searchable = base + "/searchable";
	auto work = base + "/work";
	auto sticky = base + "/sticky";
	auto existing = searchable + "/existing";
	auto groupFile = searchable + "/group";
	auto loop = searchable + "/loop";
	auto inaccessible = restricted + "/file";
	auto victim = sticky + "/victim";
	auto victimDir = sticky + "/dir";
	auto owned = work + "/owned";
	auto created = work + "/created";
	auto moved = sticky + "/moved";

	expect_success(mkdir(restricted.c_str(), 0700));
	expect_success(mkdir(coldBefore.c_str(), 0700));
	expect_success(mkdir(searchable.c_str(), 0555));
	expect_success(mkdir(work.c_str(), 0777));
	expect_success(chmod(work.c_str(), 0777));
	expect_success(mkdir(sticky.c_str(), 01777));
	expect_success(chmod(sticky.c_str(), 01777));
	expect_success(mkdir(victimDir.c_str(), 0755));
	create_file(inaccessible, 0644);
	create_file(existing, 0644);
	create_file(groupFile, 0040);
	create_file(victim, 0644);
	expect_success(symlink("loop", loop.c_str()));

	struct stat owner{};
	expect_success(stat(groupFile.c_str(), &owner));
	struct stat updated{};
	expect_success(chmod(groupFile.c_str(), 06755));
	expect_success(chown(groupFile.c_str(), owner.st_uid, -1));
	expect_success(stat(groupFile.c_str(), &updated));
	assert((updated.st_mode & 07777) == 0755);

	expect_success(chmod(groupFile.c_str(), 06755));
	expect_success(chown(groupFile.c_str(), -1, owner.st_gid));
	expect_success(stat(groupFile.c_str(), &updated));
	assert((updated.st_mode & 07777) == 0755);

	constexpr uid_t otherUid = 65534;
	constexpr gid_t otherGid = 65534;
	constexpr gid_t supplementaryGid = 65533;
	test_chmod_lookup_race(restricted, inaccessible, otherUid);
	expect_success(chown(groupFile.c_str(), 0, supplementaryGid));
	expect_success(chmod(groupFile.c_str(), 0040));

	int victimFd = open(victim.c_str(), O_PATH);
	assert(victimFd >= 0);
	int restrictedFd = open(restricted.c_str(), O_PATH | O_DIRECTORY);
	assert(restrictedFd >= 0);
	// Rename invalidates the name-cache entry for the destination.
	expect_success(rename(coldBefore.c_str(), cold.c_str()));

	auto child = fork();
	assert(child >= 0);
	if(!child) {
		expect_success(setgroups(1, &supplementaryGid));
		expect_success(setresgid(otherGid, otherGid, 0));
		expect_success(setresuid(otherUid, 0, 0));

		expect_error(access(inaccessible.c_str(), F_OK), EACCES);
		expect_success(faccessat(AT_FDCWD, inaccessible.c_str(), R_OK, AT_EACCESS));
		expect_error(faccessat(AT_FDCWD, inaccessible.c_str(), X_OK, AT_EACCESS), EACCES);

		expect_success(setresuid(otherUid, otherUid, 0));
		check_public_devices();
		expect_error(open(coldMissing.c_str(), O_RDONLY), EACCES);
		expect_success(seteuid(0));
		int coldFd = open(cold.c_str(), O_PATH | O_DIRECTORY);
		assert(coldFd >= 0);
		expect_success(close(coldFd));
		expect_success(seteuid(otherUid));
		expect_error(open(coldMissing.c_str(), O_RDONLY), EACCES);
		expect_error(open(inaccessible.c_str(), O_RDONLY), EACCES);
		char *const argv[] = {inaccessible.data(), nullptr};
		char *const envp[] = {nullptr};
		expect_error(execve(inaccessible.c_str(), argv, envp), EACCES);
		expect_error(openat(restrictedFd, ".", O_PATH), EACCES);
		expect_error(openat(restrictedFd, "..", O_PATH), EACCES);
		expect_error(open((restricted + "/.").c_str(), O_PATH), EACCES);
		expect_error(open((restricted + "/../searchable/existing").c_str(), O_RDONLY), EACCES);
		expect_error(openat(restrictedFd, "absent", O_RDONLY), EACCES);
		expect_error(fchdir(restrictedFd), EACCES);
		expect_error(chdir(restricted.c_str()), EACCES);
		expect_success(faccessat(victimFd, "", R_OK, AT_EMPTY_PATH));
		expect_error(faccessat(victimFd, "", W_OK, AT_EMPTY_PATH), EACCES);
		expect_error(faccessat(victimFd, "", F_OK, 0), ENOENT);
		expect_error(faccessat(AT_FDCWD, existing.c_str(), 8, 0), EINVAL);
		expect_success(faccessat(-1, existing.c_str(), R_OK, 0));
		expect_error(access(loop.c_str(), F_OK), ELOOP);
		expect_success(faccessat(AT_FDCWD, loop.c_str(), F_OK, AT_SYMLINK_NOFOLLOW));
		expect_error(open(loop.c_str(), O_CREAT | O_RDONLY, 0600), ELOOP);

		expect_success(access(groupFile.c_str(), R_OK));
		expect_error(access(groupFile.c_str(), R_OK | W_OK), EACCES);
		int fd = open(groupFile.c_str(), O_RDONLY);
		assert(fd >= 0);
		expect_success(close(fd));
		expect_error(open(groupFile.c_str(), O_RDWR), EACCES);
		fd = open(groupFile.c_str(), O_PATH);
		assert(fd >= 0);
		// Keep the inode open while changing its cached permissions and ownership.
		expect_success(seteuid(0));
		expect_success(chmod(groupFile.c_str(), 0000));
		expect_success(seteuid(otherUid));
		expect_error(open(groupFile.c_str(), O_RDONLY), EACCES);
		expect_success(seteuid(0));
		expect_success(chmod(groupFile.c_str(), 0040));
		expect_success(seteuid(otherUid));
		int readable = open(groupFile.c_str(), O_RDONLY);
		assert(readable >= 0);
		expect_success(close(readable));
		expect_success(seteuid(0));
		expect_success(chown(groupFile.c_str(), otherUid, -1));
		expect_success(seteuid(otherUid));
		expect_error(open(groupFile.c_str(), O_RDONLY), EACCES);
		expect_success(chmod(groupFile.c_str(), 0400));
		readable = open(groupFile.c_str(), O_RDONLY);
		assert(readable >= 0);
		expect_success(close(readable));
		expect_success(seteuid(0));
		constexpr uid_t newOwner = 65533;
		expect_success(chown(groupFile.c_str(), newOwner, -1));
		expect_success(seteuid(otherUid));
		expect_error(open(groupFile.c_str(), O_RDONLY), EACCES);
		expect_success(seteuid(0));
		expect_success(seteuid(newOwner));
		readable = open(groupFile.c_str(), O_RDONLY);
		assert(readable >= 0);
		expect_success(close(readable));
		expect_success(seteuid(0));
		expect_success(seteuid(otherUid));
		expect_success(close(fd));
		expect_error(open(existing.c_str(), O_RDONLY | O_TRUNC), EACCES);

		fd = open(existing.c_str(), O_CREAT | O_RDONLY, 0000);
		assert(fd >= 0);
		expect_success(close(fd));
		expect_error(open(existing.c_str(), O_CREAT | O_EXCL | O_RDONLY, 0000), EEXIST);
		expect_error(open((searchable + "/missing").c_str(), O_CREAT | O_RDONLY, 0600), EACCES);
		expect_error(mkdir((searchable + "/mkdir").c_str(), 0755), EACCES);
		expect_error(mkfifo((searchable + "/fifo").c_str(), 0600), EACCES);
		expect_error(symlink("existing", (searchable + "/symlink").c_str()), EACCES);
		expect_error(unlink(existing.c_str()), EACCES);

		create_file(created, 0000);
		expect_error(open(created.c_str(), O_RDONLY), EACCES);
		fd = open(created.c_str(), O_PATH);
		assert(fd >= 0);
		expect_success(close(fd));
		expect_error(link(created.c_str(), (searchable + "/link").c_str()), EACCES);
		expect_error(unlink(victim.c_str()), EPERM);
		expect_error(rmdir(victimDir.c_str()), EPERM);
		expect_error(rename(victim.c_str(), moved.c_str()), EPERM);
		create_file(owned, 0600);
		if(useTmpfs) {
			fd = open(owned.c_str(), O_WRONLY);
			assert(fd >= 0);
			assert(write(fd, "x", 1) == 1);
			expect_success(close(fd));

			fd = open(owned.c_str(), O_RDONLY | O_TRUNC);
			assert(fd >= 0);
			struct stat truncated{};
			expect_success(fstat(fd, &truncated));
			assert(truncated.st_size == 0);
			int flags = fcntl(fd, F_GETFL);
			assert(flags >= 0 && (flags & O_ACCMODE) == O_RDONLY);
			expect_error(write(fd, "x", 1), EBADF);
			expect_error(ftruncate(fd, 1), EINVAL);
			expect_success(close(fd));
		}
		expect_error(rename(owned.c_str(), victim.c_str()), EPERM);
		expect_success(rename(owned.c_str(), moved.c_str()));
		expect_success(unlink(moved.c_str()));
		_exit(0);
	}

	wait_success(child);
	expect_success(close(victimFd));
	expect_success(close(restrictedFd));
	expect_success(unlink(created.c_str()));
	expect_success(unlink(victim.c_str()));
	expect_success(rmdir(victimDir.c_str()));
	expect_success(unlink(existing.c_str()));
	expect_success(unlink(groupFile.c_str()));
	expect_success(unlink(loop.c_str()));
	expect_success(unlink(inaccessible.c_str()));
	expect_success(rmdir(work.c_str()));
	expect_success(rmdir(sticky.c_str()));
	expect_success(rmdir(searchable.c_str()));
	expect_success(rmdir(restricted.c_str()));
	expect_success(rmdir(cold.c_str()));
}

} // namespace

DEFINE_TEST(filesystem_permissions, ([] { test_permissions(false); }))
DEFINE_TEST(filesystem_permissions_tmpfs, ([] { test_permissions(true); }))

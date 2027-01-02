#include <cassert>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

#include <frg/scope_exit.hpp>

#include "testsuite.hpp"

namespace {

// Root runs on Managarm use the root filesystem to exercise libblockfs.
std::string make_scratch() {
	std::string path = "/tmp/posix-tests-tscreate-XXXXXX";
#if defined(__managarm__)
	if(geteuid() == 0)
		path = "/posix-tests-tscreate-XXXXXX";
#endif
	if(!mkdtemp(path.data())) {
		perror(path.c_str());
		std::abort();
	}
	return path;
}

void create_file(const std::string &path) {
	int fd = creat(path.c_str(), 0644);
	assert(fd >= 0);
	close(fd);
}

} // namespace

// Each test drives the trailing-slash code paths in the resolver: a missing
// leaf, an existing non-directory leaf and an existing directory leaf. These
// expectations match Linux: for a non-directory creator a trailing slash
// suppresses creation (ENOENT on a missing leaf, EEXIST on any existing one,
// symlinks included); for open(O_CREAT) a trailing slash is always EISDIR.

DEFINE_TEST(mkfifo_trailing_slash, ([] {
	auto dir = make_scratch();
	auto missing = dir + "/missing";
	auto file = dir + "/file";
	auto subdir = dir + "/subdir";
	auto dangling = dir + "/dangling";
	frg::scope_exit cleanup{[&] {
		unlink(file.c_str());
		unlink(dangling.c_str());
		rmdir(subdir.c_str());
		rmdir(dir.c_str());
	}};

	create_file(file);
	assert(mkdir(subdir.c_str(), 0755) == 0);
	assert(symlink("nowhere", dangling.c_str()) == 0);

	errno = 0;
	assert(mkfifo((missing + "/").c_str(), 0644) == -1);
	assert(errno == ENOENT);

	errno = 0;
	assert(mkfifo((file + "/").c_str(), 0644) == -1);
	assert(errno == EEXIST);

	errno = 0;
	assert(mkfifo((subdir + "/").c_str(), 0644) == -1);
	assert(errno == EEXIST);

	// The leaf symlink counts as existing without being followed.
	errno = 0;
	assert(mkfifo((dangling + "/").c_str(), 0644) == -1);
	assert(errno == EEXIST);
}))

DEFINE_TEST(link_trailing_slash, ([] {
	auto dir = make_scratch();
	auto src = dir + "/src";
	auto missing = dir + "/missing";
	auto file = dir + "/file";
	auto subdir = dir + "/subdir";
	frg::scope_exit cleanup{[&] {
		unlink(src.c_str());
		unlink(file.c_str());
		rmdir(subdir.c_str());
		rmdir(dir.c_str());
	}};

	create_file(src);
	create_file(file);
	assert(mkdir(subdir.c_str(), 0755) == 0);

	errno = 0;
	assert(link(src.c_str(), (missing + "/").c_str()) == -1);
	assert(errno == ENOENT);

	errno = 0;
	assert(link(src.c_str(), (file + "/").c_str()) == -1);
	assert(errno == EEXIST);

	errno = 0;
	assert(link(src.c_str(), (subdir + "/").c_str()) == -1);
	assert(errno == EEXIST);
}))

DEFINE_TEST(symlink_trailing_slash, ([] {
	auto dir = make_scratch();
	auto missing = dir + "/missing";
	auto file = dir + "/file";
	auto subdir = dir + "/subdir";
	frg::scope_exit cleanup{[&] {
		unlink(file.c_str());
		rmdir(subdir.c_str());
		rmdir(dir.c_str());
	}};

	create_file(file);
	int ret = mkdir(subdir.c_str(), 0755);
	assert(ret == 0);

	errno = 0;
	assert(symlink("target", (missing + "/").c_str()) == -1);
	assert(errno == ENOENT);

	errno = 0;
	assert(symlink("target", (file + "/").c_str()) == -1);
	assert(errno == EEXIST);

	errno = 0;
	assert(symlink("target", (subdir + "/").c_str()) == -1);
	assert(errno == EEXIST);
}))

DEFINE_TEST(open_creat_trailing_slash, ([] {
	auto dir = make_scratch();
	auto missing = dir + "/missing";
	auto file = dir + "/file";
	auto subdir = dir + "/subdir";
	frg::scope_exit cleanup{[&] {
		unlink(file.c_str());
		rmdir(subdir.c_str());
		rmdir(dir.c_str());
	}};

	create_file(file);
	assert(mkdir(subdir.c_str(), 0755) == 0);

	errno = 0;
	assert(open((missing + "/").c_str(), O_WRONLY | O_CREAT, 0644) == -1);
	assert(errno == EISDIR);

	errno = 0;
	assert(open((file + "/").c_str(), O_WRONLY | O_CREAT, 0644) == -1);
	assert(errno == EISDIR);

	errno = 0;
	assert(open((subdir + "/").c_str(), O_WRONLY | O_CREAT, 0644) == -1);
	assert(errno == EISDIR);

	// Errors on the prefix take precedence over the trailing-slash policy.
	errno = 0;
	assert(open((missing + "/x/").c_str(), O_WRONLY | O_CREAT, 0644) == -1);
	assert(errno == ENOENT);
}))

#include <cassert>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <limits.h>
#include <string>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <frg/scope_exit.hpp>

#include "testsuite.hpp"

namespace {

std::string make_scratch() {
	std::string path = "/tmp/posix-tests-patherr-XXXXXX";
#if defined(__managarm__)
	if(geteuid() == 0)
		path = "/posix-tests-patherr-XXXXXX";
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

// The expected errnos match Linux.

DEFINE_TEST(execve_path_permissions, ([] {
	auto dir = make_scratch();
	auto file = dir + "/file";
	auto script = dir + "/script";
	auto loop = dir + "/loop";
	frg::scope_exit cleanup{[&] {
		unlink(loop.c_str());
		unlink(script.c_str());
		unlink(file.c_str());
		rmdir(dir.c_str());
	}};

	create_file(file);
	assert(chmod(file.c_str(), 0644) == 0);
	int fd = open(script.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0700);
	assert(fd >= 0);
	auto shebang = "#!" + file + "\n";
	assert(write(fd, shebang.data(), shebang.size()) == static_cast<ssize_t>(shebang.size()));
	assert(close(fd) == 0);
	assert(chmod(script.c_str(), 0700) == 0);
	assert(symlink("loop", loop.c_str()) == 0);

	char *const argv[] = {file.data(), nullptr};
	char *const envp[] = {nullptr};
	assert(execve(file.c_str(), argv, envp) == -1 && errno == EACCES);
	assert(execve(script.c_str(), argv, envp) == -1 && errno == EACCES);
	assert(execve(loop.c_str(), argv, envp) == -1 && errno == ELOOP);
}))

DEFINE_TEST(rmdir_rename_mount_point, ([] {
	errno = 0;
	assert(rmdir("/") == -1);
	assert(errno == EBUSY);

	errno = 0;
	assert(rename("/", "/posix-tests-patherr-renamed") == -1);
	assert(errno == EBUSY);

	// Linux checks the permissions of the parent before the mount point.
	if(getuid())
		return;

	errno = 0;
	assert(rmdir("/proc") == -1);
	assert(errno == EBUSY);

	errno = 0;
	assert(rename("/proc", "/posix-tests-patherr-renamed") == -1);
	assert(errno == EBUSY);
}))

DEFINE_TEST(rmdir_remove_symlink, ([] {
	auto dir = make_scratch();
	auto target = dir + "/target";
	auto live = dir + "/live";
	auto dangling = dir + "/dangling";
	frg::scope_exit cleanup{[&] {
		unlink(live.c_str());
		unlink(dangling.c_str());
		rmdir(target.c_str());
		rmdir(dir.c_str());
	}};

	assert(mkdir(target.c_str(), 0755) == 0);
	assert(symlink("target", live.c_str()) == 0);
	assert(symlink("nowhere", dangling.c_str()) == 0);

	for(auto &path : {live, dangling, live + "/"}) {
		errno = 0;
		assert(rmdir(path.c_str()) == -1);
		assert(errno == ENOTDIR);
	}

	struct stat st;
	assert(lstat(live.c_str(), &st) == 0);
	assert(S_ISLNK(st.st_mode));
	assert(lstat(dangling.c_str(), &st) == 0);
	assert(S_ISLNK(st.st_mode));
	assert(stat(target.c_str(), &st) == 0);

	for(auto &path : {live, dangling}) {
		assert(remove(path.c_str()) == 0);
		errno = 0;
		assert(lstat(path.c_str(), &st) == -1);
		assert(errno == ENOENT);
	}
	assert(stat(target.c_str(), &st) == 0);
}))

DEFINE_TEST(symlink_long_target, ([] {
	auto dir = make_scratch();
	auto path = dir + "/link";
	frg::scope_exit cleanup{[&] {
		unlink(path.c_str());
		rmdir(dir.c_str());
	}};

	for(size_t length : {128, 129, PATH_MAX - 1}) {
		std::string target(length, 'x');
		assert(symlink(target.c_str(), path.c_str()) == 0);

		char buffer[PATH_MAX];
		assert(readlink(path.c_str(), buffer, sizeof(buffer)) == static_cast<ssize_t>(length));
		assert(!memcmp(buffer, target.data(), length));
		assert(unlink(path.c_str()) == 0);
	}

	errno = 0;
	assert(symlink(std::string(PATH_MAX, 'x').c_str(), path.c_str()) == -1);
	assert(errno == ENAMETOOLONG);
}))

DEFINE_TEST(create_onto_trailing_dot, ([] {
	auto dir = make_scratch();
	auto file = dir + "/file";
	auto dot = dir + "/.";
	frg::scope_exit cleanup{[&] {
		unlink(file.c_str());
		rmdir(dir.c_str());
	}};

	create_file(file);

	errno = 0;
	assert(mkfifo(dot.c_str(), 0644) == -1);
	assert(errno == EEXIST);

	errno = 0;
	assert(mknod(dot.c_str(), S_IFIFO | 0644, 0) == -1);
	assert(errno == EEXIST);

	errno = 0;
	assert(symlink("target", dot.c_str()) == -1);
	assert(errno == EEXIST);

	errno = 0;
	assert(link(file.c_str(), dot.c_str()) == -1);
	assert(errno == EEXIST);

	errno = 0;
	assert(rename(file.c_str(), dot.c_str()) == -1);
	assert(errno == EBUSY);

	int sock = socket(AF_UNIX, SOCK_STREAM, 0);
	assert(sock >= 0);
	struct sockaddr_un addr{};
	addr.sun_family = AF_UNIX;
	assert(dot.size() < sizeof(addr.sun_path));
	strcpy(addr.sun_path, dot.c_str());
	errno = 0;
	assert(bind(sock, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) == -1);
	assert(errno == EADDRINUSE);
	close(sock);
}))

DEFINE_TEST(dirfd_not_directory, ([] {
	auto dir = make_scratch();
	auto file = dir + "/file";
	frg::scope_exit cleanup{[&] {
		unlink(file.c_str());
		rmdir(dir.c_str());
	}};

	create_file(file);

	int epfd = epoll_create1(0);
	assert(epfd >= 0);
	int efd = eventfd(0, 0);
	assert(efd >= 0);
	int filefd = open(file.c_str(), O_RDONLY);
	assert(filefd >= 0);
	frg::scope_exit closeFds{[&] {
		close(filefd);
		close(efd);
		close(epfd);
	}};

	// Anonymous files have neither a mount nor a link.
	errno = 0;
	assert(openat(epfd, "x", O_RDWR | O_CREAT, 0644) == -1);
	assert(errno == ENOTDIR);

	errno = 0;
	assert(symlinkat("target", epfd, "x") == -1);
	assert(errno == ENOTDIR);

	errno = 0;
	assert(renameat(AT_FDCWD, file.c_str(), epfd, "x") == -1);
	assert(errno == ENOTDIR);

	errno = 0;
	assert(unlinkat(epfd, "", 0) == -1);
	assert(errno == ENOENT);

	errno = 0;
	assert(renameat(efd, "", AT_FDCWD, file.c_str()) == -1);
	assert(errno == ENOENT);

	errno = 0;
	assert(mkdirat(filefd, "x", 0755) == -1);
	assert(errno == ENOTDIR);

	// Absolute paths ignore the dirfd.
	int rootfd = openat(epfd, "/", O_RDONLY);
	assert(rootfd >= 0);
	close(rootfd);
}))

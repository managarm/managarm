
#include <atomic>
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <limits.h>
#include <sys/stat.h>
#include <unistd.h>
#include <coroutine>
#include <future>
#include <bragi/helpers-std.hpp>
#include <core/logging.hpp>
#include <helix/passthrough-fd.hpp>

#include "common.hpp"
#include "fs.bragi.hpp"
#include "vfs.hpp"
#include "devserver.hpp"
#include "device.hpp"
#include "tmp_fs.hpp"
#include "extern_fs.hpp"
#include "process.hpp"

namespace {

constexpr bool debugResolve = false;

// Mount IDs are never freed.
std::atomic<uint64_t> nextMountId{1};

async::result<void> releaseSuperblock(FsSuperblock *superblock, std::shared_ptr<async::oneshot_event> released) {
	if(co_await superblock->inactive())
		delete superblock;

	released->raise();
}

}


// --------------------------------------------------------
// MountView implementation.
// --------------------------------------------------------

std::shared_ptr<MountView> MountView::createRoot(smarter::shared_ptr<FsLink, LinkRc> origin) {
	return std::make_shared<MountView>(nextMountId.fetch_add(1, std::memory_order_relaxed), 0, nullptr, nullptr, std::move(origin), ViewPath{});
}

MountView::~MountView() {
	auto superblock = _origin->getTarget()->superblock();

	_origin = nullptr;
	async::detach(releaseSuperblock(superblock, std::move(superblockReleased_)));
}

std::shared_ptr<MountView> MountView::getParent() const {
	return _parent.lock();
}

smarter::shared_ptr<FsLink, LinkRc> MountView::getAnchor() const {
	return _anchor;
}

smarter::shared_ptr<FsLink, LinkRc> MountView::getOrigin() const {
	return _origin;
}

async::result<std::expected<void, Error>> MountView::mount(
		smarter::shared_ptr<FsLink, LinkRc> anchor,
		smarter::shared_ptr<FsLink, LinkRc> origin,
		uint64_t flags,
		ViewPath deviceLink) {
	co_await opMutex_.async_lock();
	frg::unique_lock opLock{frg::adopt_lock, opMutex_};

	if(isDetached())
		co_return std::unexpected{Error::noSuchFile};

	if (anchor) {
		auto result = co_await anchor->obstruct();
		(void)result;
		// result is intentionally ignored to supress warnings
	}

	auto view = std::make_shared<MountView>(nextMountId.fetch_add(1, std::memory_order_relaxed), flags, shared_from_this(),
			std::move(anchor), std::move(origin), std::move(deviceLink));

	std::unique_lock lock{_mutex};
	_mounts.insert(std::move(view));
	// TODO: check insert return value
	co_return {};
}

async::result<std::expected<void, Error>> MountView::unmount(uint64_t flags) {
	if(!_anchor)
		co_return std::unexpected{Error::busy};

	auto parent = getParent();
	if(!parent)
		co_return std::unexpected{Error::illegalArguments};

	co_await parent->opMutex_.async_lock();
	frg::unique_lock parentOpLock{frg::adopt_lock, parent->opMutex_};
	co_await opMutex_.async_lock();
	frg::unique_lock opLock{frg::adopt_lock, opMutex_};

	if(isDetached())
		co_return std::unexpected{Error::illegalArguments};

	{
		std::unique_lock parentLock{parent->_mutex};

		// For this case, parent->_mounts and the caller must be the only references
		if(!(flags & MNT_DETACH) && (weak_from_this().use_count() > 2 || !_mounts.empty()))
			co_return std::unexpected{Error::busy};

		auto it = parent->_mounts.find(_anchor);
		assert(it != parent->_mounts.end() && it->get() == this);
		parent->_mounts.erase(it);
		detached_.store(true, std::memory_order_relaxed);
	}

	co_await detachTree();
	co_return {};
}

// Expects opMutex_ held
async::result<void> MountView::detachTree() {
	(void)co_await _anchor->unobstruct();

	for(auto &child : mounts()) {
		co_await child->opMutex_.async_lock();
		frg::unique_lock childOpLock{frg::adopt_lock, child->opMutex_};

		{
			std::unique_lock lock{_mutex};
			_mounts.erase(child);
		}
		child->detached_.store(true, std::memory_order_relaxed);

		co_await child->detachTree();
	}
}

std::vector<std::shared_ptr<MountView>> MountView::mounts() const {
	std::shared_lock lock{_mutex};
	return {_mounts.begin(), _mounts.end()};
}

std::shared_ptr<MountView> MountView::getMount(smarter::shared_ptr<FsLink, LinkRc> link) const {
	std::shared_lock lock{_mutex};
	auto it = _mounts.find(link);
	if(it == _mounts.end())
		return nullptr;
	return *it;
}

MountWriteHold::MountWriteHold(std::shared_ptr<MountView> view) {
	acquire(std::move(view));
}

MountWriteHold &MountWriteHold::operator=(MountWriteHold &&other) {
	if (this != &other) {
		if (view_)
			view_->removeWrite();

		view_ = std::move(other.view_);
	}

	return *this;
}

MountWriteHold::~MountWriteHold() {
	if (view_)
		view_->removeWrite();
}

bool MountWriteHold::acquire(std::shared_ptr<MountView> view) {
	assert(!view_);

	auto result = view->addWrite();
	if (!result)
		return false;

	view_ = std::move(view);
	return true;
}

namespace {

std::shared_ptr<MountView> rootView;

} // anonymous namespace

async::result<void> populateRootView() {
	// Create a tmpfs instance for the initrd.
	auto tree = tmp_fs::createRoot(nullptr, {}).value();
	rootView = MountView::createRoot(tree);

	co_await tree->getTarget()->mkdir(tree.get(), nullptr, "realfs", 0555);

	// TODO: Check for errors from mkdir().
	auto dev = std::get<smarter::shared_ptr<FsLink, LinkRc>>(co_await tree->getTarget()->mkdir(tree.get(), nullptr, "dev", 0755));
	auto devMountResult = co_await rootView->mount(std::move(dev), getDevtmpfs(), 0);
	assert(devMountResult);

	auto sys = std::get<smarter::shared_ptr<FsLink, LinkRc>>(co_await tree->getTarget()->mkdir(tree.get(), nullptr, "sys", 0755));
	auto sysMountResult = co_await rootView->mount(std::move(sys), co_await devserver::getSysfsRoot(), 0);
	assert(sysMountResult);

	// Populate the tmpfs from the fs we are running on.
	std::vector<
		std::pair<
			smarter::shared_ptr<FsLink, LinkRc>,
			std::string
		>
	> stack;

	stack.push_back({tree, std::string{""}});

	while(!stack.empty()) {
		auto item = stack.back();
		stack.pop_back();

		auto dir_path = "/" + item.second;
		auto dir_fd = open(dir_path.c_str(), O_RDONLY);
		assert(dir_fd != -1);

		auto lane = helix::BorrowedLane{helix::handleForFd(dir_fd)};
		while(true) {
			managarm::fs::ReadEntriesRequest req;

			auto ser = req.SerializeAsString();
			auto [offer, send_req, recv_resp] = co_await helix_ng::exchangeMsgs(
				lane,
				helix_ng::offer(
					helix_ng::want_lane,
					helix_ng::sendBuffer(ser.data(), ser.size()),
					helix_ng::recvInline()
				)
			);
			HEL_CHECK(offer.error());
			auto conversation = offer.descriptor();
			HEL_CHECK(send_req.error());
			HEL_CHECK(recv_resp.error());

			auto preamble = bragi::read_preamble(recv_resp);
			if (preamble.error()) {
				recv_resp.reset();
				std::cout << "posix: error decoding preamble" << std::endl;
				auto [dismiss] = co_await helix_ng::exchangeMsgs(
					conversation, helix_ng::dismiss());
				HEL_CHECK(dismiss.error());
				break;
			}

			auto resp = *bragi::parse_head_only<managarm::fs::ReadEntriesResponse>(recv_resp);
			recv_resp.reset();

			std::vector<uint8_t> tail(preamble.tail_size());
			auto [recv_tail] = co_await helix_ng::exchangeMsgs(
				conversation,
				helix_ng::recvBuffer(tail.data(), tail.size())
			);
			HEL_CHECK(recv_tail.error());

			bragi::limited_reader reader{tail.data(), tail.size()};
			auto ok = resp.decode_tail(reader);
			assert(ok);

			if(resp.error() == managarm::fs::Errors::END_OF_FILE)
				break;
			assert(resp.error() == managarm::fs::Errors::SUCCESS);

			//std::cout << "posix: Importing " << item.second + "/" + resp.path() << std::endl;

			// Skip the /dev provided by Thor's POSIX emulation (our /dev is created above).
			if(item.second.empty() && resp.path() == "dev")
				continue;

			auto path = item.second + "/" + resp.path();
			struct stat st;
			if(stat(path.c_str(), &st))
				logPanic("posix: Failed to stat initrd entry {}: {}", path, strerror(errno));
			auto mode = st.st_mode & 07777;

			if(S_ISDIR(st.st_mode)) {
				auto link = tmp_fs::createDirectory(item.first.get(), resp.path(),
						mode, st.st_uid, st.st_gid);
				assert(link);
				stack.push_back({std::move(*link), std::move(path)});
			}else{
				assert(S_ISREG(st.st_mode));

				auto node = tmp_fs::createInheritedNode(std::move(path), mode, st.st_uid, st.st_gid);
				auto result = co_await item.first->getTarget()->link(item.first.get(), resp.path(), node);
				assert(result);
			}
		}
	}
}

#include <algorithm>
#include <array>
#include <unistd.h>

struct Path {
	static Path decompose(std::string string) {
		auto it = string.begin();

		// paths starting with '/' are absolute.
		bool relative = true;
		if(it != string.end() && *it == '/') {
			relative = false;
			++it;
		}

		// parse each individual component.
		std::vector<std::string> components;
		while(it != string.end()) {
			auto start = std::exchange(it, std::find(it, string.end(), '/'));
			auto component = string.substr(start - string.begin(), it - start);
			if (component.size())
				components.push_back(std::move(component));

			// finally we need to skip the slash we found.
			if(it != string.end())
				++it;
		}

		return Path{relative, std::move(components), !string.empty() && string.back() == '/'};
	}

	using Iterator = std::vector<std::string>::iterator;

	explicit Path(bool relative, std::vector<std::string> components, bool trailingSlash)
	: _relative(relative), _trailingSlash{trailingSlash}, _components(std::move(components)) { }

	bool isRelative() {
		return _relative;
	}

	bool trailingSlash() {
		return _trailingSlash;
	}

	bool empty() {
		return _components.empty();
	}

	Iterator begin() {
		return _components.begin();
	}
	Iterator end() {
		return _components.end();
	}

private:
	bool _relative;
	bool _trailingSlash;
	std::vector<std::string> _components;
};

async::result<std::vector<frg::unique_lock<async::mutex>>> lockInodes(FsNode &first,
		FsNode *second, FsNode *third, FsNode *fourth) {
	std::array nodes{&first, second, third, fourth};
	// Every VFS operation that takes multiple FsNode locks uses this order.
	std::ranges::sort(nodes, std::less<FsNode *>{});
	auto unique = std::ranges::unique(nodes);
	std::vector<frg::unique_lock<async::mutex>> locks;
	locks.reserve(unique.begin() - nodes.begin());
	for(auto it = nodes.begin(); it != unique.begin(); ++it) {
		if(auto node = *it) {
			co_await node->inodeMutex.async_lock();
			locks.emplace_back(frg::adopt_lock, node->inodeMutex);
		}
	}
	co_return locks;
}

async::result<Error> checkNodeAccess(const FileAccessCredentials &credentials,
		FsNode &node, int requested) {
	if(!requested)
		co_return Error::success;
	if(credentials.uid == 0 && (!(requested & X_OK) || node.getType() == VfsType::directory))
		co_return Error::success;
	auto stats = co_await node.getPermissions();
	if(!stats)
		co_return stats.error();
	co_return checkAccess(credentials, stats.value(), node.getType(), requested);
}

async::result<Error> checkDirectoryMutation(const FileAccessCredentials &credentials,
		FsNode &directory, FsNode *victim) {
	if(directory.getType() != VfsType::directory)
		co_return Error::notDirectory;
	if(credentials.uid == 0)
		co_return Error::success;
	auto stats = co_await directory.getPermissions();
	if(!stats)
		co_return stats.error();
	auto access = checkAccess(credentials, stats.value(), VfsType::directory, W_OK | X_OK);
	if(access != Error::success)
		co_return access;
	if(!victim || !(stats.value().mode & S_ISVTX)
			|| credentials.uid == static_cast<uid_t>(stats.value().uid))
		co_return Error::success;

	auto victimStats = co_await victim->getPermissions();
	if(!victimStats)
		co_return victimStats.error();
	if(credentials.uid == static_cast<uid_t>(victimStats.value().uid))
		co_return Error::success;
	co_return Error::insufficientPermissions;
}

async::result<Error> PathResolver::checkSearch() {
	auto directory = _currentPath.second->getTarget();
	if(directory->getType() != VfsType::directory)
		co_return Error::notDirectory;
	if(!_credentials || _credentials->uid == 0)
		co_return Error::success;
	co_return co_await checkNodeAccess(*_credentials, *directory, X_OK);
}

void PathResolver::setup(ViewPath root, ViewPath workdir, std::string string, Process *process,
		std::optional<FileAccessCredentials> credentials) {
	_leafParent = nullptr;
	_leafName.clear();
	_rootPath = std::move(root);
	_process = process;
	_credentials = std::move(credentials);
	if(!_credentials && process)
		_credentials = process->threadGroup()->effectiveFileCredentials();

	auto path = Path::decompose(std::move(string));
	_components = std::deque<std::string>(path.begin(), path.end());
	_followedSymlinks = 0;
	_relative = path.isRelative();
	_trailingSlash = path.trailingSlash();
	if(path.isRelative()) {
		_currentPath = std::move(workdir);
	}else{
		_currentPath = _rootPath;
	}
}

std::pair<smarter::shared_ptr<FsLink, LinkRc>, std::string> PathResolver::leafLocation() const {
	if(_leafParent)
		return {_leafParent, _leafName};
	return _currentPath.second->getParentAndName();
}

async::result<frg::expected<protocols::fs::Error, void>> PathResolver::resolve(ResolveFlags flags) {
	// The trailing-slash policies only apply to prefix resolution (see vfs.hpp).
	assert(!(flags & (resolveNoTrailingSlash | resolveOpenCreate | resolveCreatesNonDirectory))
			|| (flags & resolvePrefix));
	assert(!(flags & resolveNamedLink) || !(flags & resolvePrefix));

	auto sn = StructName::get("path-resolve");
	if(debugResolve) {
		std::cout << "posix " << sn << ": Path resolution for '";
		for(auto it = _components.begin(); it != _components.end(); ++it) {
			if(it != _components.begin())
				std::cout << "/";
			std::cout << *it;
		}
		std::cout << "'" << std::endl;
	}

	// Relative paths may start at the file of a dirfd, which need not be a directory
	// (or even have a mount and a link, like anonymous files do).
	if(_relative && (!_currentPath.first || !_currentPath.second
			|| _currentPath.second->getTarget()->getType() != VfsType::directory)) {
		if(_components.empty())
			co_return protocols::fs::Error::fileNotFound;
		co_return protocols::fs::Error::notDirectory;
	}

	if(flags & resolveNamedLink) {
		if(_components.empty())
			co_return _relative ? protocols::fs::Error::fileNotFound : protocols::fs::Error::busy;
		if(_components.back() == "." || _components.back() == "..")
			co_return protocols::fs::Error::busy;
	}

	while(true) {
		if(_components.empty()
				|| ((flags & resolvePrefix) && _components.size() == 1))
			break;

		auto name = _components.front();
		_components.pop_front();
		if(debugResolve)
			std::cout << "posix " << sn << ":     Resolving '" << name << "'" << std::endl;

		if (name.length() > NAME_MAX)
			co_return protocols::fs::Error::nameTooLong;

		auto search = co_await checkSearch();
		if(search != Error::success)
			co_return search | protocols::fs::toFsProtoError;

		// Resolve the link into the directory.
		assert(!name.empty()); // This is ensured by the path decomposition algorithm.
		if(name == ".") {
			// Ignore the component.
		}else if(name == "..") {
			if(_currentPath == _rootPath) {
				// We are at the root -- do not modify _currentPath at all.
			}else if(_currentPath.second.get() == _currentPath.first->getOrigin().get()) {
				if(auto parent = _currentPath.first->getParent(); parent && !_currentPath.first->isDetached()) {
					auto anchor = _currentPath.first->getAnchor();
					assert(anchor); // Non-root mounts must have anchors in their parents.
					auto anchorParent = anchor->getParent();
					// TODO: We have to decide if the following is something we want to support:
					assert(anchorParent && "FS mounted over root of parent mount");
					_currentPath = ViewPath{parent, std::move(anchorParent)};
				}else{
					// We are at the root -- do not modify _currentPath at all.
				}
			}else{
				auto parentLink = _currentPath.second->getParent();
				assert(parentLink && "VFS resolution crosses root directory of non-root"
							" mount! (Mount configuration broken?)");
				_currentPath = ViewPath{_currentPath.first, std::move(parentLink)};
			}
		}else{
			auto directory = _currentPath.second->getTarget();
			auto batchEnd = _components.begin();
			auto credentials = _credentials && _credentials->uid != 0 ? &*_credentials : nullptr;
			if(directory->hasTraverseLinks() && (!credentials || directory->hasPermissionAwareTraversal())) {
				auto end = _components.end();
				// Prefix resolution and creation need the final name in the VFS.
				if((flags & (resolvePrefix | resolveAllowMissing | resolveTrackLeaf)) && !_components.empty())
					--end;
				batchEnd = std::find_if(_components.begin(), end, [](const auto &component) {
					return component == "." || component == ".." || component.length() > NAME_MAX;
				});
			}

			smarter::shared_ptr<FsLink, LinkRc> child;
			if(batchEnd != _components.begin()) {
				std::deque<std::string> batch(_components.begin(), batchEnd);
				batch.push_front(std::move(name));
				auto result = co_await directory->traverseLinks(_currentPath.second.get(), std::move(batch), credentials);
				if(!result) {
					_currentPath.second = nullptr;
					if(result.error() == Error::illegalOperationTarget)
						co_return protocols::fs::Error::fileNotFound;
					co_return result.error() | protocols::fs::toFsProtoError;
				}
				auto [link, consumed] = std::move(result.value());
				if(!link) {
					_currentPath.second = nullptr;
					co_return protocols::fs::Error::fileNotFound;
				}
				assert(consumed && consumed - 1 <= _components.size());
				_components.erase(_components.begin(), _components.begin() + (consumed - 1));
				// A relative symlink is resolved from its own parent.
				if(consumed > 1)
					_currentPath.second = link->getParent();
				child = std::move(link);
			}else{
				auto result = co_await directory->getLink(_currentPath.second.get(), name);
				if(!result && result.error() != Error::noSuchFile
						&& result.error() != Error::illegalOperationTarget)
					co_return result.error() | protocols::fs::toFsProtoError;
				child = result ? std::move(result.value()) : nullptr;
				if(!child) {
					if((flags & resolveAllowMissing) && _components.empty() && !_trailingSlash
							&& (result || result.error() == Error::noSuchFile)) {
						_components.push_front(std::move(name));
						co_return {};
					}
					_currentPath.second = nullptr;
					co_return protocols::fs::Error::fileNotFound;
				}
			}

			// Next, we might need to traverse mount boundaries.
			ViewPath next;
			if(auto mount = _currentPath.first->getMount(child); mount) {
				if(debugResolve)
					std::cout << "posix " << sn << ":     VFS path is a mount point" << std::endl;
				next = ViewPath{mount, mount->getOrigin()};
			}else{
				next = ViewPath{_currentPath.first, std::move(child)};
			}

			// Finally, we might need to follow symlinks.
			if(next.second->getTarget()->getType() == VfsType::symlink
					&& !(_components.empty() && (flags & resolveDontFollow))) {
				if(++_followedSymlinks > 40)
					co_return protocols::fs::Error::symlinkLoop;
				auto symlinkResult = co_await next.second->getTarget()->readSymlink(next.second.get(), _process);
				if(auto error = std::get_if<Error>(&symlinkResult); error) {
					_currentPath = ViewPath{_currentPath.first, nullptr};
					if(*error == Error::illegalOperationTarget) {
						std::cout << "\e[33mposix: Illegal operation target in PathResolver::resolve\e[39m" << std::endl;
						co_return protocols::fs::Error::fileNotFound;
					}
					// Like Linux, links of processes that are gone resolve to ENOENT.
					if(*error == Error::noSuchProcess)
						co_return protocols::fs::Error::fileNotFound;
					co_return *error | protocols::fs::toFsProtoError;
				}
				auto link = Path::decompose(std::get<std::string>(symlinkResult));
				if(_components.empty() && link.trailingSlash())
					_trailingSlash = true;

				if(debugResolve) {
					std::cout << "posix " << sn << ":     Link target is a symlink to '"
							<< (link.isRelative() ? "" : "/");
					for(auto it = link.begin(); it != link.end(); ++it) {
						if(it != link.begin())
							std::cout << "/";
						std::cout << *it;
					}
					std::cout << "'" << std::endl;
				}

				if(!link.isRelative())
					_currentPath = _rootPath;
				_components.insert(_components.begin(), link.begin(), link.end());
			}else{
				if((flags & resolveTrackLeaf) && _components.empty() && next.first == _currentPath.first) {
					_leafParent = _currentPath.second;
					_leafName = std::move(name);
				}
				_currentPath = std::move(next);
			}
		}
	}

	if(flags & resolvePrefix) {
		// If we are resolving a prefix, an empty path is not a valid input.
		if(!_components.size())
			co_return protocols::fs::Error::fileNotFound;
		assert(_components.size() == 1);

		if (_components.front().length() > NAME_MAX)
			co_return protocols::fs::Error::nameTooLong;

		auto search = co_await checkSearch();
		if(search != Error::success)
			co_return search | protocols::fs::toFsProtoError;

		if (_components.front() == ".")
			_components.pop_front();

		// Enforce the caller's trailing-slash policy (see the flag definitions).
		if(_trailingSlash) {
			if(flags & resolveNoTrailingSlash)
				co_return protocols::fs::Error::notDirectory;
			if(flags & resolveOpenCreate)
				co_return protocols::fs::Error::isDirectory;
			if((flags & resolveCreatesNonDirectory) && !_components.empty()) {
				auto parent = _currentPath.second->getTarget();
				auto childResult = co_await parent->getLink(_currentPath.second.get(), _components.front());
				if(!childResult)
					co_return childResult.error() | protocols::fs::toFsProtoError;
				if(childResult.value())
					co_return protocols::fs::Error::alreadyExists;
				co_return protocols::fs::Error::fileNotFound;
			}
		}
	}else{
		assert(!_components.size());

		// If the syntax of the path implies that the path refers to a directory
		// (with a trailing slash), we fail if the node is not actually a directory.
		if(_trailingSlash && _currentPath.second->getTarget()->getType() != VfsType::directory)
			co_return protocols::fs::Error::notDirectory;
	}

	co_return {};
}

std::string ViewPath::getPath(ViewPath root) const {
	// Strategy: from the current ViewPath, we build up the path by traversing upwards through
	// its parents. This relies on the fact that every link knows the link of its parent
	// directory, so that we can traverse further.

	// Determine if we want a trailing slash
	std::string path = this->second->getTarget()->getType() == VfsType::directory ? "/" : "";
	auto dir = *this;
	while(true) {
		if(dir == root)
			break;

		// If we are at the origin of a mount point, traverse that mount point.
		ViewPath traversed;
		if(dir.second.get() == dir.first->getOrigin().get()) {
			auto parent = dir.first->getParent();
			if(!parent || dir.first->isDetached())
				break;
			auto anchor = dir.first->getAnchor();
			assert(anchor); // Non-root mounts must have anchors in their parents.
			traversed = ViewPath{std::move(parent), anchor};
		}else{
			traversed = dir;
		}

		auto parentLink = traversed.second->getParent();
		assert(parentLink); // Otherwise, we would have been at the root.
		path = "/" + traversed.second->getName() + path;

		dir = ViewPath{traversed.first, std::move(parentLink)};
	}

	return path;
}

ViewPath rootPath() {
	return ViewPath{rootView, rootView->getOrigin()};
}

async::result<frg::expected<protocols::fs::Error, ViewPath>> resolve(ViewPath root, ViewPath workdir,
		std::string name, Process *process, ResolveFlags flags) {
	PathResolver resolver;
	resolver.setup(std::move(root), std::move(workdir), std::move(name), process);
	auto result = co_await resolver.resolve(flags);
	if (!result)
		co_return result.error();
	co_return ViewPath(resolver.currentView(), resolver.currentLink());
}

async::result<frg::expected<Error, smarter::shared_ptr<File, FileHandle>>> open(ViewPath root,
		ViewPath workdir, std::string name, Process *process, ResolveFlags resolve_flags,
		SemanticFlags semantic_flags) {
	auto resolveResult = co_await resolve(std::move(root), std::move(workdir),
			std::move(name), process, resolve_flags);
	if (!resolveResult)
		co_return resolveResult.error() | toPosixError;
	ViewPath current = resolveResult.value();

	auto file = co_await current.second->getTarget()->open(process, current.first, current.second,
			semantic_flags);
	if(file)
		file.value()->setAccessMode(semantic_flags);
	co_return std::move(file);
}


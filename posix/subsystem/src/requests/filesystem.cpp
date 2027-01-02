#include "common.hpp"
#include "../vfs.hpp"
#include "../device.hpp"
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <fcntl.h>
#include <unistd.h>
#include <linux/limits.h>
#include <algorithm>
#include <iostream>
#include <map>

namespace requests {

namespace {

void collectSuperblocks(const std::shared_ptr<MountView> &mount,
		std::map<FsSuperblock *, std::shared_ptr<MountView>> &superblocks) {
	auto origin = mount->getOrigin();
	if(origin) {
		auto target = origin->getTarget();
		if(target)
			superblocks.try_emplace(target->superblock(), mount);
	}

	for(auto &child : mount->mounts())
		collectSuperblocks(child, superblocks);
}

async::result<Error> revalidateLink(FsLink &parent, const std::string &name, const FsLink *expected) {
	auto result = co_await parent.getTarget()->getLink(&parent, name);
	if(!result && result.error() != Error::noSuchFile)
		co_return result.error();
	auto actual = result ? result.value().get() : nullptr;
	co_return actual == expected ? Error::success : Error::noSuchFile;
}

async::result<Error> checkRenamePermissions(const FileAccessCredentials &credentials,
		FsNode &sourceParent, FsNode &source, FsNode &targetParent, FsNode *target, bool exchange) {
	auto permission = co_await checkDirectoryMutation(credentials, sourceParent, &source);
	if(permission != Error::success)
		co_return permission;
	permission = co_await checkDirectoryMutation(credentials, targetParent, target);
	if(permission != Error::success)
		co_return permission;
	if(&sourceParent == &targetParent)
		co_return Error::success;

	// Moving a directory to another parent changes its '..' entry.
	if(source.getType() == VfsType::directory) {
		permission = co_await checkNodeAccess(credentials, source, W_OK);
		if(permission != Error::success)
			co_return permission;
	}
	if(exchange && target && target->getType() == VfsType::directory)
		co_return co_await checkNodeAccess(credentials, *target, W_OK);
	co_return Error::success;
}

async::result<managarm::posix::Errors> exchangeLinks(std::shared_ptr<Process> self, ViewPath first,
		smarter::shared_ptr<FsLink, LinkRc> firstParent, const std::string &firstName,
		ViewPath secondRelativeTo, std::string secondPath, const FileAccessCredentials &credentials) {
	PathResolver resolver;
	resolver.setup(self->fsContext()->getRoot(), secondRelativeTo, std::move(secondPath), self.get(), credentials);
	auto resolveResult = co_await resolver.resolve(resolveDontFollow | resolveNamedLink | resolveTrackLeaf);
	if(!resolveResult)
		co_return resolveResult.error() | toPosixError | toPosixProtoError;
	ViewPath second{resolver.currentView(), resolver.currentLink()};

	// Mount points and the root resolve to root links, which have no parent to exchange them in.
	auto [secondParent, secondName] = resolver.leafLocation();
	if(!firstParent || !secondParent)
		co_return managarm::posix::Errors::RESOURCE_IN_USE;

	logRequest(logRequests || logPaths, self, "RENAMEAT", "exchange '{}' and '{}'",
			first.getPath(self->fsContext()->getRoot()), second.getPath(self->fsContext()->getRoot()));

	MountWriteHold firstWriteHold{first.first};
	MountWriteHold secondWriteHold{second.first};
	if(!firstWriteHold || !secondWriteHold)
		co_return managarm::posix::Errors::READONLY_FILESYSTEM;

	// Files that are inherited from the initrd do not have the same superblock as their links.
	auto firstDirectory = firstParent->getTarget();
	auto secondDirectory = secondParent->getTarget();
	auto superblock = firstDirectory->superblock();
	if(superblock != secondDirectory->superblock())
		co_return managarm::posix::Errors::CROSS_DEVICE_LINK;

	auto firstTarget = first.second->getTarget();
	auto secondTarget = second.second->getTarget();
	auto inodeLocks = co_await lockInodes(*firstDirectory, secondDirectory.get(),
			firstTarget.get(), secondTarget.get());
	auto valid = co_await revalidateLink(*firstParent, firstName, first.second.get());
	if(valid != Error::success)
		co_return valid | toPosixProtoError;
	valid = co_await revalidateLink(*secondParent, secondName, second.second.get());
	if(valid != Error::success)
		co_return valid | toPosixProtoError;
	if(firstTarget.get() != secondTarget.get()) {
		auto permission = co_await checkRenamePermissions(credentials,
				*firstDirectory, *firstTarget, *secondDirectory, secondTarget.get(), true);
		if(permission != Error::success)
			co_return permission | toPosixProtoError;
	}

	auto result = co_await superblock->exchange(first.second.get(), second.second.get());
	if(!result)
		co_return result.error() | toPosixProtoError;
	co_return managarm::posix::Errors::SUCCESS;
}

} // namespace

async::result<std::expected<void, DispatchError>>
HandleRequest::operator()(managarm::posix::ChrootRequest &&req,
		helix::BorrowedDescriptor conversation, bragi::preamble preamble,
		std::shared_ptr<Process> self, std::shared_ptr<Generation>) {
	id = preamble.id();

	auto tailRes = co_await dispatchTail(req, conversation, preamble);
	if(!tailRes)
		co_return std::unexpected(tailRes.error());
	logBragiRequest(req);

	logRequest(logRequests, self, "CHROOT");

	auto pathResult = co_await resolve(self->fsContext()->getRoot(),
			self->fsContext()->getWorkingDirectory(), req.path(), self.get());
	if(!pathResult) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::ChrootResponse>(conversation, pathResult.error() | toPosixError | toPosixProtoError));
		co_return {};
	}
	auto path = pathResult.value();
	auto rootResult = self->fsContext()->changeRoot(path);
	if(!rootResult) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::ChrootResponse>(conversation, rootResult.error() | toPosixProtoError));
		co_return {};
	}

	managarm::posix::ChrootResponse resp;
	resp.set_error(managarm::posix::Errors::SUCCESS);

	auto [send_resp] = co_await helix_ng::exchangeMsgs(conversation,
		helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{})
	);
	FRG_CO_TRY(checkClientIpc(send_resp.error()));
	logBragiReply(resp);
	co_return {};
}

async::result<std::expected<void, DispatchError>>
HandleRequest::operator()(managarm::posix::ChdirRequest &&req,
		helix::BorrowedDescriptor conversation, bragi::preamble preamble,
		std::shared_ptr<Process> self, std::shared_ptr<Generation>) {
	id = preamble.id();

	auto tailRes = co_await dispatchTail(req, conversation, preamble);
	if(!tailRes)
		co_return std::unexpected(tailRes.error());
	logBragiRequest(req);

	logRequest(logRequests, self, "CHDIR");

	PathResolver resolver;
	resolver.setup(self->fsContext()->getRoot(), self->fsContext()->getWorkingDirectory(), req.path(), self.get());
	auto result = co_await resolver.resolve();
	if(!result) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::ChdirResponse>(conversation, result.error() | toPosixError | toPosixProtoError));
		co_return {};
	}
	ViewPath path{resolver.currentView(), resolver.currentLink()};
	auto node = path.second->getTarget();
	auto permission = node->getType() == VfsType::directory
			? co_await checkNodeAccess(resolver.accessCredentials(), *node, X_OK) : Error::notDirectory;
	if(permission != Error::success) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::ChdirResponse>(conversation, permission | toPosixProtoError));
		co_return {};
	}
	auto cwdResult = self->fsContext()->changeWorkingDirectory(path);
	if(!cwdResult) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::ChdirResponse>(conversation, cwdResult.error() | toPosixProtoError));
		co_return {};
	}

	managarm::posix::ChdirResponse resp;
	resp.set_error(managarm::posix::Errors::SUCCESS);

	auto [send_resp] = co_await helix_ng::exchangeMsgs(conversation,
		helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{})
	);
	FRG_CO_TRY(checkClientIpc(send_resp.error()));
	logBragiReply(resp);
	co_return {};
}

async::result<std::expected<void, DispatchError>>
HandleRequest::operator()(managarm::posix::FchdirRequest &&req,
		helix::BorrowedDescriptor conversation, bragi::preamble preamble,
		std::shared_ptr<Process> self, std::shared_ptr<Generation>) {
	id = preamble.id();
	logBragiRequest(req);
	logRequest(logRequests, self, "FCHDIR");

	managarm::posix::FchdirResponse resp;

	auto file = self->fileContext()->getFile(req.fd());

	if(!file) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::FchdirResponse>(conversation, managarm::posix::Errors::NO_SUCH_FD));
		co_return {};
	}

	auto node = file->associatedLink()->getTarget();
	auto permission = node->getType() == VfsType::directory
			? co_await checkNodeAccess(self->threadGroup()->effectiveFileCredentials(), *node, X_OK)
			: Error::notDirectory;
	if(permission != Error::success) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::FchdirResponse>(conversation, permission | toPosixProtoError));
		co_return {};
	}
	auto cwdResult = self->fsContext()->changeWorkingDirectory({file->associatedMount(), file->associatedLink()});
	if(!cwdResult) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::FchdirResponse>(conversation, cwdResult.error() | toPosixProtoError));
		co_return {};
	}

	resp.set_error(managarm::posix::Errors::SUCCESS);

	auto [send_resp] = co_await helix_ng::exchangeMsgs(conversation,
		helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{})
	);
	FRG_CO_TRY(checkClientIpc(send_resp.error()));
	logBragiReply(resp);
	co_return {};
}

async::result<std::expected<void, DispatchError>>
HandleRequest::operator()(managarm::posix::AccessAtRequest &&req,
		helix::BorrowedDescriptor conversation, bragi::preamble preamble,
		std::shared_ptr<Process> self, std::shared_ptr<Generation>) {
	id = preamble.id();

	auto tailRes = co_await dispatchTail(req, conversation, preamble);
	if(!tailRes)
		co_return std::unexpected(tailRes.error());
	logBragiRequest(req);

	if((req.mode() & ~(R_OK | W_OK | X_OK))
			|| (req.flags() & ~(AT_SYMLINK_NOFOLLOW | AT_EACCESS | AT_EMPTY_PATH))) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::AccessAtResponse>(conversation,
				managarm::posix::Errors::ILLEGAL_ARGUMENTS));
		co_return {};
	}
	if(req.path().empty() && !(req.flags() & AT_EMPTY_PATH)) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::AccessAtResponse>(conversation,
				managarm::posix::Errors::FILE_NOT_FOUND));
		co_return {};
	}

	auto credentials = (req.flags() & AT_EACCESS)
			? self->threadGroup()->effectiveFileCredentials()
			: self->threadGroup()->realFileCredentials();
	auto relativeTo = self->fsContext()->getWorkingDirectory();
	if(!req.path().starts_with('/') && req.fd() != AT_FDCWD) {
		auto file = self->fileContext()->getFile(req.fd());
		if(!file) {
			FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::AccessAtResponse>(conversation,
					managarm::posix::Errors::NO_SUCH_FD));
			co_return {};
		}
		relativeTo = {file->associatedMount(), file->associatedLink()};
	}

	ViewPath target;
	if(req.path().empty() && (req.flags() & AT_EMPTY_PATH)) {
		target = std::move(relativeTo);
	} else {
		PathResolver resolver;
		resolver.setup(self->fsContext()->getRoot(), std::move(relativeTo), req.path(), self.get(),
				credentials);
		auto flags = (req.flags() & AT_SYMLINK_NOFOLLOW) ? resolveDontFollow : 0;
		auto result = co_await resolver.resolve(flags);
		if(!result) {
			FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::AccessAtResponse>(conversation,
					result.error() | toPosixError | toPosixProtoError));
			co_return {};
		}
		target = {resolver.currentView(), resolver.currentLink()};
	}

	auto node = target.second->getTarget();
	auto result = co_await checkNodeAccess(credentials, *node, req.mode());
	if(result == Error::success && (req.mode() & W_OK) && target.first && target.first->isReadOnly()) {
		auto type = node->getType();
		if(type != VfsType::charDevice && type != VfsType::blockDevice
				&& type != VfsType::fifo && type != VfsType::socket)
			result = Error::readOnlyFilesystem;
	}
	FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::AccessAtResponse>(conversation, result | toPosixProtoError));
	co_return {};
}

async::result<std::expected<void, DispatchError>>
HandleRequest::operator()(managarm::posix::MkdirAtRequest &&req,
		helix::BorrowedDescriptor conversation, bragi::preamble preamble,
		std::shared_ptr<Process> self, std::shared_ptr<Generation>) {
	id = preamble.id();

	auto tailRes = co_await dispatchTail(req, conversation, preamble);
	if(!tailRes)
		co_return std::unexpected(tailRes.error());
	logBragiRequest(req);

	logRequest(logRequests || logPaths, self, "MKDIRAT", "path='{}'", req.path());

	if(!req.path().size()) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::MkdirAtResponse>(conversation, managarm::posix::Errors::ILLEGAL_ARGUMENTS));
		co_return {};
	}

	ViewPath relative_to;
	smarter::shared_ptr<File, FileHandle> file;

	if(req.fd() == AT_FDCWD) {
		relative_to = self->fsContext()->getWorkingDirectory();
	} else {
		file = self->fileContext()->getFile(req.fd());

		if (!file) {
			FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::MkdirAtResponse>(conversation, managarm::posix::Errors::NO_SUCH_FD));
			co_return {};
		}

		relative_to = {file->associatedMount(), file->associatedLink()};
	}

	PathResolver resolver;
	resolver.setup(self->fsContext()->getRoot(),
			relative_to, req.path(), self.get());
	auto resolveResult = co_await resolver.resolve(resolvePrefix);
	if(!resolveResult) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::MkdirAtResponse>(conversation, resolveResult.error() | toPosixError | toPosixProtoError));
		co_return {};
	}

	if(!resolver.hasComponent()) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::MkdirAtResponse>(conversation, managarm::posix::Errors::ALREADY_EXISTS));
		co_return {};
	}

	auto parentLink = resolver.currentLink();
	auto parent = parentLink->getTarget();
	co_await parent->inodeMutex.async_lock();
	frg::unique_lock inodeLock{frg::adopt_lock, parent->inodeMutex};
	auto search = co_await checkNodeAccess(resolver.accessCredentials(), *parent, X_OK);
	if(search != Error::success) {
		inodeLock.unlock();
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::MkdirAtResponse>(conversation, search | toPosixProtoError));
		co_return {};
	}

	// Report existing entries before calling into the file system, which may
	// not support creating entries at all. This is only a hint: a concurrent creation is
	// caught by the file system, whose error stays authoritative.
	auto existsResult = co_await parent->getLink(parentLink.get(), resolver.nextComponent());
	if (existsResult) {
		inodeLock.unlock();
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::MkdirAtResponse>(conversation, managarm::posix::Errors::ALREADY_EXISTS));
		co_return {};
	}

	MountWriteHold writeHold{resolver.currentView()};
	if(!writeHold) {
		inodeLock.unlock();
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::MkdirAtResponse>(conversation, managarm::posix::Errors::READONLY_FILESYSTEM));
		co_return {};
	}

	auto permission = co_await checkDirectoryMutation(resolver.accessCredentials(), *parent);
	if(permission != Error::success) {
		inodeLock.unlock();
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::MkdirAtResponse>(conversation,
				permission | toPosixProtoError));
		co_return {};
	}

	auto result = co_await parent->mkdir(
		parentLink.get(),
	    self.get(),
	    resolver.nextComponent(),
	    req.mode() & (S_IRWXU | S_IRWXG | S_IRWXO | S_ISVTX)
	);
	inodeLock.unlock();

	if(auto error = std::get_if<Error>(&result); error) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::MkdirAtResponse>(conversation, *error | toPosixProtoError));
		co_return {};
	}

	FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::MkdirAtResponse>(conversation, managarm::posix::Errors::SUCCESS));
	co_return {};
}

async::result<std::expected<void, DispatchError>>
HandleRequest::operator()(managarm::posix::MkfifoAtRequest &&req,
		helix::BorrowedDescriptor conversation, bragi::preamble preamble,
		std::shared_ptr<Process> self, std::shared_ptr<Generation>) {
	id = preamble.id();

	auto tailRes = co_await dispatchTail(req, conversation, preamble);
	if(!tailRes)
		co_return std::unexpected(tailRes.error());
	logBragiRequest(req);

	logRequest(logRequests || logPaths, self, "MKFIFOAT", "path='{}'", req.path());

	if (!req.path().size()) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::MkfifoAtResponse>(conversation, managarm::posix::Errors::ILLEGAL_ARGUMENTS));
		co_return {};
	}

	ViewPath relative_to;
	smarter::shared_ptr<File, FileHandle> file;
	smarter::shared_ptr<FsLink, LinkRc> target_link;

	if (req.fd() == AT_FDCWD) {
		relative_to = self->fsContext()->getWorkingDirectory();
	} else {
		file = self->fileContext()->getFile(req.fd());

		if (!file) {
			FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::MkfifoAtResponse>(conversation, managarm::posix::Errors::NO_SUCH_FD));
			co_return {};
		}

		relative_to = {file->associatedMount(), file->associatedLink()};
	}

	PathResolver resolver;
	resolver.setup(self->fsContext()->getRoot(),
			relative_to, req.path(), self.get());
	auto resolveResult = co_await resolver.resolve(resolvePrefix | resolveCreatesNonDirectory);
	if(!resolveResult) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::MkfifoAtResponse>(conversation,
				resolveResult.error() | toPosixError | toPosixProtoError));
		co_return {};
	}

	if(!resolver.hasComponent()) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::MkfifoAtResponse>(conversation, managarm::posix::Errors::ALREADY_EXISTS));
		co_return {};
	}

	auto parentLink = resolver.currentLink();
	auto parent = parentLink->getTarget();
	co_await parent->inodeMutex.async_lock();
	frg::unique_lock inodeLock{frg::adopt_lock, parent->inodeMutex};
	auto search = co_await checkNodeAccess(resolver.accessCredentials(), *parent, X_OK);
	if(search != Error::success) {
		inodeLock.unlock();
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::MkfifoAtResponse>(conversation, search | toPosixProtoError));
		co_return {};
	}

	// Report existing entries before calling into the file system, which may
	// not support creating entries at all. This is only a hint: a concurrent creation is
	// caught by the file system, whose error stays authoritative.
	if(co_await parent->getLink(parentLink.get(), resolver.nextComponent())) {
		inodeLock.unlock();
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::MkfifoAtResponse>(conversation, managarm::posix::Errors::ALREADY_EXISTS));
		co_return {};
	}

	MountWriteHold writeHold{resolver.currentView()};
	if(!writeHold) {
		inodeLock.unlock();
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::MkfifoAtResponse>(conversation, managarm::posix::Errors::READONLY_FILESYSTEM));
		co_return {};
	}

	auto permission = co_await checkDirectoryMutation(resolver.accessCredentials(), *parent);
	if(permission != Error::success) {
		inodeLock.unlock();
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::MkfifoAtResponse>(conversation,
				permission | toPosixProtoError));
		co_return {};
	}

	auto result = co_await parent->mkfifo(
		parentLink.get(), self.get(),
		resolver.nextComponent(),
		req.mode() & 07777, self->fsContext()->getUmask()
	);
	inodeLock.unlock();

	if(!result) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::MkfifoAtResponse>(conversation,
				result.error() | toPosixProtoError));
		co_return {};
	}

	FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::MkfifoAtResponse>(conversation, managarm::posix::Errors::SUCCESS));
	co_return {};
}

async::result<std::expected<void, DispatchError>>
HandleRequest::operator()(managarm::posix::LinkAtRequest &&req,
		helix::BorrowedDescriptor conversation, bragi::preamble preamble,
		std::shared_ptr<Process> self, std::shared_ptr<Generation>) {
	id = preamble.id();

	auto tailRes = co_await dispatchTail(req, conversation, preamble);
	if(!tailRes)
		co_return std::unexpected(tailRes.error());
	logBragiRequest(req);

	logRequest(logRequests, self, "LINKAT");

	if(req.flags() & ~(AT_EMPTY_PATH | AT_SYMLINK_FOLLOW)) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::LinkAtResponse>(conversation, managarm::posix::Errors::ILLEGAL_ARGUMENTS));
		co_return {};
	}

	if(req.flags() & AT_EMPTY_PATH) {
		std::cout << "posix: AT_EMPTY_PATH is unimplemented for linkat" << std::endl;
	}

	if(req.flags() & AT_SYMLINK_FOLLOW) {
		std::cout << "posix: AT_SYMLINK_FOLLOW is unimplemented for linkat" << std::endl;
	}

	ViewPath relative_to;
	smarter::shared_ptr<File, FileHandle> file;

	if(req.fd() == AT_FDCWD) {
		relative_to = self->fsContext()->getWorkingDirectory();
	} else {
		file = self->fileContext()->getFile(req.fd());

		if(!file) {
			FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::LinkAtResponse>(conversation, managarm::posix::Errors::NO_SUCH_FD));
			co_return {};
		}

		relative_to = {file->associatedMount(), file->associatedLink()};
	}

	PathResolver resolver;
	resolver.setup(self->fsContext()->getRoot(),
			relative_to, req.path(), self.get());
	auto resolveResult = co_await resolver.resolve();
	if(!resolveResult) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::LinkAtResponse>(conversation, resolveResult.error() | toPosixError | toPosixProtoError));
		co_return {};
	}

	if (req.newfd() == AT_FDCWD) {
		relative_to = self->fsContext()->getWorkingDirectory();
	} else {
		file = self->fileContext()->getFile(req.newfd());

		if(!file) {
			FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::LinkAtResponse>(conversation, managarm::posix::Errors::NO_SUCH_FD));
			co_return {};
		}

		relative_to = {file->associatedMount(), file->associatedLink()};
	}

	PathResolver new_resolver;
	new_resolver.setup(self->fsContext()->getRoot(),
			relative_to, req.target_path(), self.get(), resolver.accessCredentials());
	auto new_resolveResult = co_await new_resolver.resolve(
			resolvePrefix | resolveCreatesNonDirectory);
	if(!new_resolveResult) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::LinkAtResponse>(conversation,
				new_resolveResult.error() | toPosixError | toPosixProtoError));
		co_return {};
	}

	if(!new_resolver.hasComponent()) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::LinkAtResponse>(conversation, managarm::posix::Errors::ALREADY_EXISTS));
		co_return {};
	}

	MountWriteHold writeHold{new_resolver.currentView()};
	if(!writeHold) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::LinkAtResponse>(conversation, managarm::posix::Errors::READONLY_FILESYSTEM));
		co_return {};
	}

	auto target = resolver.currentLink()->getTarget();
	auto directoryLink = new_resolver.currentLink();
	auto directory = directoryLink->getTarget();
	if(target->superblock() != directory->superblock()) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::LinkAtResponse>(conversation, managarm::posix::Errors::CROSS_DEVICE_LINK));
		co_return {};
	}
	// Never create hard links to directories: the directory tree must stay acyclic.
	if(target->getType() == VfsType::directory) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::LinkAtResponse>(conversation, managarm::posix::Errors::INSUFFICIENT_PERMISSION));
		co_return {};
	}
	co_await directory->inodeMutex.async_lock();
	frg::unique_lock inodeLock{frg::adopt_lock, directory->inodeMutex};
	auto permission = co_await checkDirectoryMutation(new_resolver.accessCredentials(), *directory);
	if(permission != Error::success) {
		inodeLock.unlock();
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::LinkAtResponse>(conversation,
				permission | toPosixProtoError));
		co_return {};
	}

	auto result = co_await directory->link(directoryLink.get(), new_resolver.nextComponent(), target);
	inodeLock.unlock();

	if(!result) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::LinkAtResponse>(conversation, result.error() | toPosixProtoError));
		co_return {};
	}

	FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::LinkAtResponse>(conversation, managarm::posix::Errors::SUCCESS));
	co_return {};
}

async::result<std::expected<void, DispatchError>>
HandleRequest::operator()(managarm::posix::SymlinkAtRequest &&req,
		helix::BorrowedDescriptor conversation, bragi::preamble preamble,
		std::shared_ptr<Process> self, std::shared_ptr<Generation>) {
	id = preamble.id();

	auto tailRes = co_await dispatchTail(req, conversation, preamble);
	if(!tailRes)
		co_return std::unexpected(tailRes.error());
	logBragiRequest(req);

	ViewPath relativeTo;
	smarter::shared_ptr<File, FileHandle> file;

	if(req.target_path().size() >= PATH_MAX) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::SymlinkAtResponse>(conversation, managarm::posix::Errors::NAME_TOO_LONG));
		co_return {};
	}

	if (!req.path().size()) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::SymlinkAtResponse>(conversation, managarm::posix::Errors::ILLEGAL_ARGUMENTS));
		co_return {};
	}

	if(req.fd() == AT_FDCWD) {
		relativeTo = self->fsContext()->getWorkingDirectory();
	} else {
		file = self->fileContext()->getFile(req.fd());
		if (!file) {
			FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::SymlinkAtResponse>(conversation, managarm::posix::Errors::NO_SUCH_FD));
			co_return {};
		}

		relativeTo = {file->associatedMount(), file->associatedLink()};
	}

	PathResolver resolver;
	resolver.setup(self->fsContext()->getRoot(),
			relativeTo, req.path(), self.get());
	auto resolveResult = co_await resolver.resolve(
			resolvePrefix | resolveCreatesNonDirectory);
	if(!resolveResult) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::SymlinkAtResponse>(conversation,
				resolveResult.error() | toPosixError | toPosixProtoError));
		co_return {};
	}

	if(!resolver.hasComponent()) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::SymlinkAtResponse>(conversation, managarm::posix::Errors::ALREADY_EXISTS));
		co_return {};
	}

	logRequest(logRequests || logPaths, self, "SYMLINK", "'{}{}' -> '{}'",
		ViewPath{resolver.currentView(), resolver.currentLink()}
			.getPath(self->fsContext()->getRoot()),
		resolver.nextComponent(),
		req.target_path());

	MountWriteHold writeHold{resolver.currentView()};
	if(!writeHold) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::SymlinkAtResponse>(conversation, managarm::posix::Errors::READONLY_FILESYSTEM));
		co_return {};
	}

	auto parentLink = resolver.currentLink();
	auto parent = parentLink->getTarget();
	co_await parent->inodeMutex.async_lock();
	frg::unique_lock inodeLock{frg::adopt_lock, parent->inodeMutex};
	auto permission = co_await checkDirectoryMutation(resolver.accessCredentials(), *parent);
	if(permission != Error::success) {
		inodeLock.unlock();
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::SymlinkAtResponse>(conversation,
				permission | toPosixProtoError));
		co_return {};
	}

	auto result = co_await parent->symlink(parentLink.get(), self.get(), resolver.nextComponent(), req.target_path());
	inodeLock.unlock();

	if(auto error = std::get_if<Error>(&result); error) {
		auto posixError = *error == Error::illegalOperationTarget
			? managarm::posix::Errors::ILLEGAL_ARGUMENTS
			: *error | toPosixProtoError;
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::SymlinkAtResponse>(conversation, posixError));
		co_return {};
	}

	managarm::posix::SymlinkAtResponse resp;
	resp.set_error(managarm::posix::Errors::SUCCESS);

	auto [sendResp] = co_await helix_ng::exchangeMsgs(
		conversation,
		helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{})
	);
	FRG_CO_TRY(checkClientIpc(sendResp.error()));
	logBragiReply(resp);
	co_return {};
}

async::result<std::expected<void, DispatchError>>
HandleRequest::operator()(managarm::posix::ReadlinkAtRequest &&req,
		helix::BorrowedDescriptor conversation, bragi::preamble preamble,
		std::shared_ptr<Process> self, std::shared_ptr<Generation>) {
	id = preamble.id();

	auto tailRes = co_await dispatchTail(req, conversation, preamble);
	if(!tailRes)
		co_return std::unexpected(tailRes.error());
	logBragiRequest(req);

	ViewPath relative_to;
	smarter::shared_ptr<File, FileHandle> file;

	if(req.fd() == AT_FDCWD) {
		relative_to = self->fsContext()->getWorkingDirectory();
	} else {
		file = self->fileContext()->getFile(req.fd());

		if (!file) {
			FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::ReadlinkAtResponse>(conversation, managarm::posix::Errors::NO_SUCH_FD));
			co_return {};
		}

		relative_to = {file->associatedMount(), file->associatedLink()};
	}

	auto pathResult = co_await resolve(self->fsContext()->getRoot(),
			relative_to, req.path(), self.get(), resolveDontFollow);
	if(!pathResult) {
		managarm::posix::ReadlinkAtResponse resp;
		resp.set_error(pathResult.error() | toPosixError | toPosixProtoError);

		auto [send_resp, send_data] = co_await helix_ng::exchangeMsgs(conversation,
			helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{}),
			helix_ng::sendBuffer(nullptr, 0)
		);
		FRG_CO_TRY(checkClientIpc(send_resp.error()));
		logBragiReply(resp);
		co_return {};
	}
	auto path = pathResult.value();

	auto result = co_await path.second->getTarget()->readSymlink(path.second.get(), self.get());
	if(auto error = std::get_if<Error>(&result); error) {
		managarm::posix::ReadlinkAtResponse resp;
		resp.set_error(*error | toPosixProtoError);

		auto [send_resp, send_data] = co_await helix_ng::exchangeMsgs(conversation,
			helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{}),
			helix_ng::sendBuffer(nullptr, 0)
		);
		FRG_CO_TRY(checkClientIpc(send_resp.error()));
		logBragiReply(resp);
	}else{
		auto &target = std::get<std::string>(result);

		logRequest(logRequests || logPaths, self, "READLINKAT", "'{}' -> '{}'",
			path.getPath(self->fsContext()->getRoot()),
			target);

		managarm::posix::ReadlinkAtResponse resp;
		resp.set_error(managarm::posix::Errors::SUCCESS);

		auto [send_resp, send_data] = co_await helix_ng::exchangeMsgs(conversation,
			helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{}),
			helix_ng::sendBuffer(target.data(), std::min(static_cast<size_t>(req.size()), target.size()))
		);
		FRG_CO_TRY(checkClientIpc(send_resp.error()));
		logBragiReply(resp);
	}
	co_return {};
}

async::result<std::expected<void, DispatchError>>
HandleRequest::operator()(managarm::posix::RenameAtRequest &&req,
		helix::BorrowedDescriptor conversation, bragi::preamble preamble,
		std::shared_ptr<Process> self, std::shared_ptr<Generation>) {
	id = preamble.id();

	auto tailRes = co_await dispatchTail(req, conversation, preamble);
	if(!tailRes)
		co_return std::unexpected(tailRes.error());
	logBragiRequest(req);

	// RENAME_NOREPLACE etc. are not implemented; callers fall back to plain rename() on EINVAL.
	if(req.flags() & ~RENAME_EXCHANGE) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::RenameAtResponse>(conversation, managarm::posix::Errors::ILLEGAL_ARGUMENTS));
		co_return {};
	}

	ViewPath relative_to;
	smarter::shared_ptr<File, FileHandle> file;

	if (req.fd() == AT_FDCWD) {
		relative_to = self->fsContext()->getWorkingDirectory();
	} else {
		file = self->fileContext()->getFile(req.fd());

		if (!file) {
			FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::RenameAtResponse>(conversation, managarm::posix::Errors::NO_SUCH_FD));
			co_return {};
		}

		relative_to = {file->associatedMount(), file->associatedLink()};
	}

	PathResolver resolver;
	resolver.setup(self->fsContext()->getRoot(),
			relative_to, req.path(), self.get());
	auto resolveResult = co_await resolver.resolve(resolveDontFollow | resolveNamedLink | resolveTrackLeaf);
	if(!resolveResult) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::RenameAtResponse>(conversation, resolveResult.error() | toPosixError | toPosixProtoError));
		co_return {};
	}

	// Mount points and the root resolve to root links, which have no parent to rename them in.
	auto [sourceParentLink, sourceName] = resolver.leafLocation();
	if(!sourceParentLink) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::RenameAtResponse>(conversation, managarm::posix::Errors::RESOURCE_IN_USE));
		co_return {};
	}

	if (req.newfd() == AT_FDCWD) {
		relative_to = self->fsContext()->getWorkingDirectory();
	} else {
		file = self->fileContext()->getFile(req.newfd());

		if (!file) {
			FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::RenameAtResponse>(conversation, managarm::posix::Errors::NO_SUCH_FD));
			co_return {};
		}

		relative_to = {file->associatedMount(), file->associatedLink()};
	}

	if(req.flags() & RENAME_EXCHANGE) {
		auto error = co_await exchangeLinks(self,
				{resolver.currentView(), resolver.currentLink()}, sourceParentLink, sourceName,
				relative_to, req.target_path(),
				resolver.accessCredentials());
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::RenameAtResponse>(conversation, error));
		co_return {};
	}

	// TODO: Add resolveNoTrailingSlash if source is not a directory?
	PathResolver new_resolver;
	new_resolver.setup(self->fsContext()->getRoot(),
			relative_to, req.target_path(), self.get(), resolver.accessCredentials());
	auto new_resolveResult = co_await new_resolver.resolve(resolvePrefix);
	if(!new_resolveResult) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::RenameAtResponse>(conversation, new_resolveResult.error() | toPosixError | toPosixProtoError));
		co_return {};
	}

	// A path that ends in "." leaves no name to rename to.
	if(!new_resolver.hasComponent()) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::RenameAtResponse>(conversation, managarm::posix::Errors::RESOURCE_IN_USE));
		co_return {};
	}

	logRequest(logRequests || logPaths, self, "RENAMEAT", "'{}' -> '{}{}'",
		ViewPath(resolver.currentView(), resolver.currentLink())
		.getPath(self->fsContext()->getRoot()),
		ViewPath(new_resolver.currentView(), new_resolver.currentLink())
		.getPath(self->fsContext()->getRoot()),
		new_resolver.nextComponent());

	MountWriteHold newWriteHold{new_resolver.currentView()};
	MountWriteHold writeHold{resolver.currentView()};
	if(!writeHold || !newWriteHold) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::RenameAtResponse>(conversation, managarm::posix::Errors::READONLY_FILESYSTEM));
		co_return {};
	}

	auto superblock = resolver.currentLink()->getTarget()->superblock();
	auto directoryLink = new_resolver.currentLink();
	auto directory = directoryLink->getTarget();
	if(superblock != directory->superblock()) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::RenameAtResponse>(conversation, managarm::posix::Errors::CROSS_DEVICE_LINK));
		co_return {};
	}
	auto source = resolver.currentLink()->getTarget();
	auto sourceParent = sourceParentLink->getTarget();
	while(true) {
		auto destination = co_await directory->getLink(directoryLink.get(), new_resolver.nextComponent());
		if(!destination && destination.error() != Error::noSuchFile) {
			FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::RenameAtResponse>(conversation,
					destination.error() | toPosixProtoError));
			co_return {};
		}
		auto victim = destination && destination.value() ? destination.value()->getTarget() : nullptr;
		auto inodeLocks = co_await lockInodes(*sourceParent, directory.get(), source.get(), victim.get());
		auto sourceValid = co_await revalidateLink(*sourceParentLink, sourceName, resolver.currentLink().get());
		if(sourceValid != Error::success) {
			inodeLocks.clear();
			FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::RenameAtResponse>(conversation, sourceValid | toPosixProtoError));
			co_return {};
		}
		auto destinationValid = co_await revalidateLink(*directoryLink, new_resolver.nextComponent(),
				destination ? destination.value().get() : nullptr);
		if(destinationValid == Error::noSuchFile)
			continue;
		if(destinationValid != Error::success) {
			inodeLocks.clear();
			FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::RenameAtResponse>(conversation, destinationValid | toPosixProtoError));
			co_return {};
		}
		// Neither directory entry changes when both names refer to the same inode.
		if(source.get() == victim.get()) {
			inodeLocks.clear();
			FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::RenameAtResponse>(conversation, managarm::posix::Errors::SUCCESS));
			co_return {};
		}

		auto permission = co_await checkRenamePermissions(resolver.accessCredentials(),
				*sourceParent, *source, *directory, victim.get(), false);
		if(permission != Error::success) {
			inodeLocks.clear();
			FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::RenameAtResponse>(conversation, permission | toPosixProtoError));
			co_return {};
		}

		auto result = co_await superblock->rename(resolver.currentLink().get(),
				directoryLink.get(), new_resolver.nextComponent());
		inodeLocks.clear();

		if(!result) {
			FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::RenameAtResponse>(conversation, result.error() | toPosixProtoError));
			co_return {};
		}

		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::RenameAtResponse>(conversation, managarm::posix::Errors::SUCCESS));
		co_return {};
	}
}

async::result<std::expected<void, DispatchError>>
HandleRequest::operator()(managarm::posix::UnlinkAtRequest &&req,
		helix::BorrowedDescriptor conversation, bragi::preamble preamble,
		std::shared_ptr<Process> self, std::shared_ptr<Generation>) {
	id = preamble.id();

	auto tailRes = co_await dispatchTail(req, conversation, preamble);
	if(!tailRes)
		co_return std::unexpected(tailRes.error());
	logBragiRequest(req);

	ViewPath relative_to;
	smarter::shared_ptr<File, FileHandle> file;
	smarter::shared_ptr<FsLink, LinkRc> target_link;

	if(req.flags() & ~AT_REMOVEDIR) {
		std::cout << "posix: UNLINKAT flag handling unimplemented with unknown flag: " << req.flags() << std::endl;
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::UnlinkAtResponse>(conversation, managarm::posix::Errors::ILLEGAL_ARGUMENTS));
		co_return {};
	}

	if(req.fd() == AT_FDCWD) {
		relative_to = self->fsContext()->getWorkingDirectory();
	} else {
		file = self->fileContext()->getFile(req.fd());

		if (!file) {
			FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::UnlinkAtResponse>(conversation, managarm::posix::Errors::NO_SUCH_FD));
			co_return {};
		}

		relative_to = {file->associatedMount(), file->associatedLink()};
	}

	PathResolver resolver;
	resolver.setup(self->fsContext()->getRoot(),
			relative_to, req.path(), self.get());

	auto resolveResult = co_await resolver.resolve(resolveDontFollow | resolveTrackLeaf);
	if(!resolveResult) {
		// TODO: Only send IS_DIRECTORY when AT_REMOVEDIR is not specified, fix this when flag handling is implemented.
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::UnlinkAtResponse>(conversation, resolveResult.error() | toPosixError | toPosixProtoError));
		co_return {};
	}

	logRequest(logRequests || logPaths, self, "UNLINKAT", "path='{}'",
		ViewPath(resolver.currentView(), resolver.currentLink())
		.getPath(self->fsContext()->getRoot()));

	target_link = resolver.currentLink();

	auto [parent, name] = resolver.leafLocation();
	if(!parent) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::UnlinkAtResponse>(conversation, managarm::posix::Errors::RESOURCE_IN_USE));
		co_return {};
	}
	MountWriteHold writeHold{resolver.currentView()};
	if(!writeHold) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::UnlinkAtResponse>(conversation, managarm::posix::Errors::READONLY_FILESYSTEM));
		co_return {};
	}
	auto owner = parent->getTarget();
	auto victim = target_link->getTarget();
	auto inodeLocks = co_await lockInodes(*owner, victim.get());
	auto valid = co_await revalidateLink(*parent, name, target_link.get());
	if(valid != Error::success) {
		inodeLocks.clear();
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::UnlinkAtResponse>(conversation, valid | toPosixProtoError));
		co_return {};
	}
	auto permission = co_await checkDirectoryMutation(resolver.accessCredentials(), *owner,
			victim.get());
	if(permission != Error::success) {
		inodeLocks.clear();
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::UnlinkAtResponse>(conversation,
				permission | toPosixProtoError));
		co_return {};
	}

	if (req.flags() & AT_REMOVEDIR) {
		auto result = co_await owner->rmdir(std::move(name));
		if(!result) {
			inodeLocks.clear();
			FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::UnlinkAtResponse>(conversation, result.error() | toPosixProtoError));
			co_return {};
		}
	} else {
		auto result = co_await owner->unlink(std::move(name));
		if(!result) {
			inodeLocks.clear();
			FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::UnlinkAtResponse>(conversation, result.error() | toPosixProtoError));
			co_return {};
		}
	}

	inodeLocks.clear();
	FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::UnlinkAtResponse>(conversation, managarm::posix::Errors::SUCCESS));
	co_return {};
}

async::result<std::expected<void, DispatchError>>
HandleRequest::operator()(managarm::posix::RmdirRequest &&req,
		helix::BorrowedDescriptor conversation, bragi::preamble preamble,
		std::shared_ptr<Process> self, std::shared_ptr<Generation>) {
	id = preamble.id();

	auto tailRes = co_await dispatchTail(req, conversation, preamble);
	if(!tailRes)
		co_return std::unexpected(tailRes.error());
	logBragiRequest(req);

	smarter::shared_ptr<FsLink, LinkRc> target_link;

	PathResolver resolver;
	resolver.setup(self->fsContext()->getRoot(), self->fsContext()->getWorkingDirectory(),
			req.path(), self.get());

	auto resolveResult = co_await resolver.resolve(resolveDontFollow | resolveTrackLeaf);
	if(!resolveResult) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::RmdirResponse>(conversation, resolveResult.error() | toPosixError | toPosixProtoError));
		co_return {};
	}

	logRequest(logRequests || logPaths, self, "RMDIR", "path='{}'",
		ViewPath(resolver.currentView(), resolver.currentLink())
		.getPath(self->fsContext()->getRoot()));

	target_link = resolver.currentLink();

	auto [parent, name] = resolver.leafLocation();
	// Mount points resolve to the root link of the mounted file system, which has no parent.
	if(!parent) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::RmdirResponse>(conversation, managarm::posix::Errors::RESOURCE_IN_USE));
		co_return {};
	}
	MountWriteHold writeHold{resolver.currentView()};
	if(!writeHold) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::RmdirResponse>(conversation, managarm::posix::Errors::READONLY_FILESYSTEM));
		co_return {};
	}
	auto owner = parent->getTarget();
	auto victim = target_link->getTarget();
	auto inodeLocks = co_await lockInodes(*owner, victim.get());
	auto valid = co_await revalidateLink(*parent, name, target_link.get());
	if(valid != Error::success) {
		inodeLocks.clear();
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::RmdirResponse>(conversation, valid | toPosixProtoError));
		co_return {};
	}
	auto permission = co_await checkDirectoryMutation(resolver.accessCredentials(), *owner,
			victim.get());
	if(permission != Error::success) {
		inodeLocks.clear();
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::RmdirResponse>(conversation,
				permission | toPosixProtoError));
		co_return {};
	}

	auto result = co_await owner->rmdir(std::move(name));
	inodeLocks.clear();

	if(!result) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::RmdirResponse>(conversation, result.error() | toPosixProtoError));
		co_return {};
	}

	FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::RmdirResponse>(conversation, managarm::posix::Errors::SUCCESS));
	co_return {};
}

async::result<std::expected<void, DispatchError>>
HandleRequest::operator()(managarm::posix::FstatAtRequest &&req,
		helix::BorrowedDescriptor conversation, bragi::preamble preamble,
		std::shared_ptr<Process> self, std::shared_ptr<Generation>) {
	id = preamble.id();

	auto tailRes = co_await dispatchTail(req, conversation, preamble);
	if(!tailRes)
		co_return std::unexpected(tailRes.error());
	logBragiRequest(req);

	logRequest(logRequests, self, "FSTATAT");

	if (req.flags() & ~(AT_SYMLINK_NOFOLLOW | AT_EMPTY_PATH | AT_NO_AUTOMOUNT | AT_STATX_DONT_SYNC)) {
		std::cout << std::format("posix: unsupported flags {:#x} given to FSTATAT request", req.flags()) << std::endl;
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::FstatAtResponse>(conversation, managarm::posix::Errors::ILLEGAL_ARGUMENTS));
		co_return {};
	}

	ViewPath relative_to;
	smarter::shared_ptr<File, FileHandle> file;
	smarter::shared_ptr<FsLink, LinkRc> target_link;
	std::shared_ptr<MountView> target_mount;

	if (req.fd() == AT_FDCWD) {
		relative_to = self->fsContext()->getWorkingDirectory();
	} else {
		file = self->fileContext()->getFile(req.fd());

		if (!file) {
			FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::FstatAtResponse>(conversation, managarm::posix::Errors::NO_SUCH_FD));
			co_return {};
		}

		relative_to = {file->associatedMount(), file->associatedLink()};
	}

	if (req.path().empty() && (req.flags() & AT_EMPTY_PATH)) {
		target_link = relative_to.second;
		target_mount = relative_to.first;
	} else {
		PathResolver resolver;
		resolver.setup(self->fsContext()->getRoot(),
				relative_to, req.path(), self.get());

		ResolveFlags resolveFlags = 0;
		if (req.flags() & AT_SYMLINK_NOFOLLOW)
		    resolveFlags |= resolveDontFollow;

		auto resolveResult = co_await resolver.resolve(resolveFlags);
		if(!resolveResult) {
			FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::FstatAtResponse>(conversation, resolveResult.error() | toPosixError | toPosixProtoError));
			co_return {};
		}

		target_mount = resolver.currentView();
		target_link = resolver.currentLink();
	}

	auto statsResult = co_await target_link->getTarget()->getStats();
	managarm::posix::FstatAtResponse resp;

	if (statsResult) {
		constexpr int statxAttrMask = STATX_ATTR_MOUNT_ROOT;
		int attr = 0;
		if(target_mount && target_link.get() == target_mount->getOrigin().get())
			attr |= STATX_ATTR_MOUNT_ROOT;
		auto stats = statsResult.value();
		assert((attr & ~statxAttrMask) == 0);

		resp.set_error(managarm::posix::Errors::SUCCESS);

		DeviceId devnum;
		switch(target_link->getTarget()->getType()) {
		case VfsType::regular:
			resp.set_file_type(managarm::posix::FileType::FT_REGULAR);
			break;
		case VfsType::directory:
			resp.set_file_type(managarm::posix::FileType::FT_DIRECTORY);
			break;
		case VfsType::symlink:
			resp.set_file_type(managarm::posix::FileType::FT_SYMLINK);
			break;
		case VfsType::charDevice:
			resp.set_file_type(managarm::posix::FileType::FT_CHAR_DEVICE);
			devnum = target_link->getTarget()->readDevice();
			resp.set_ref_devnum(makedev(devnum.first, devnum.second));
			break;
		case VfsType::blockDevice:
			resp.set_file_type(managarm::posix::FileType::FT_BLOCK_DEVICE);
			devnum = target_link->getTarget()->readDevice();
			resp.set_ref_devnum(makedev(devnum.first, devnum.second));
			break;
		case VfsType::socket:
			resp.set_file_type(managarm::posix::FileType::FT_SOCKET);
			break;
		case VfsType::fifo:
			resp.set_file_type(managarm::posix::FileType::FT_FIFO);
			break;
		default:
			assert(target_link->getTarget()->getType() == VfsType::null);
		}

		if(stats.mode & ~0xFFFu)
			std::cout << "\e[31m" "posix: FsNode::getStats() returned illegal mode of "
					<< stats.mode << "\e[39m" << std::endl;

		resp.set_fs_inode(stats.inodeNumber);
		resp.set_mode(stats.mode);
		resp.set_num_links(stats.numLinks);
		resp.set_uid(stats.uid);
		resp.set_gid(stats.gid);
		resp.set_file_size(stats.fileSize);
		resp.set_atime_secs(stats.atimeSecs);
		resp.set_atime_nanos(stats.atimeNanos);
		resp.set_mtime_secs(stats.mtimeSecs);
		resp.set_mtime_nanos(stats.mtimeNanos);
		resp.set_ctime_secs(stats.ctimeSecs);
		resp.set_ctime_nanos(stats.ctimeNanos);
		resp.set_mount_id(target_mount ? target_mount->mountId() : 0);
		resp.set_stat_dev(target_link->getTarget()->superblock()->deviceNumber());
		resp.set_statx_attr(attr);
		resp.set_statx_attr_mask(statxAttrMask);
	} else {
		resp.set_error(statsResult.error() | toPosixProtoError);
	}

	auto [send_resp] = co_await helix_ng::exchangeMsgs(
			conversation,
			helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{})
		);

	FRG_CO_TRY(checkClientIpc(send_resp.error()));
	logBragiReply(resp);
	co_return {};
}

async::result<std::expected<void, DispatchError>>
HandleRequest::operator()(managarm::posix::FstatfsRequest &&req,
		helix::BorrowedDescriptor conversation, bragi::preamble preamble,
		std::shared_ptr<Process> self, std::shared_ptr<Generation>) {
	id = preamble.id();

	auto tailRes = co_await dispatchTail(req, conversation, preamble);
	if(!tailRes)
		co_return std::unexpected(tailRes.error());
	logBragiRequest(req);

	logRequest(logRequests, self, "FSTATFS");

	smarter::shared_ptr<File, FileHandle> file;
	smarter::shared_ptr<FsLink, LinkRc> targetLink;
	std::shared_ptr<MountView> targetMount;
	managarm::posix::FstatfsResponse resp;

	if(req.fd() >= 0) {
		file = self->fileContext()->getFile(req.fd());

		if (!file) {
			FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::FstatfsResponse>(conversation, managarm::posix::Errors::NO_SUCH_FD));
			co_return {};
		}

		targetLink = file->associatedLink();
		targetMount = file->associatedMount();
	} else {
		PathResolver resolver;
		resolver.setup(self->fsContext()->getRoot(), self->fsContext()->getWorkingDirectory(),
				req.path(), self.get());
		auto resolveResult = co_await resolver.resolve();
		if(!resolveResult) {
			FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::FstatfsResponse>(conversation, resolveResult.error() | toPosixError | toPosixProtoError));
			co_return {};
		}

		targetLink = resolver.currentLink();
		targetMount = resolver.currentView();
	}

	auto fsStatsResult = co_await targetLink->getTarget()->superblock()->getFsStats();
	if(!fsStatsResult) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::FstatfsResponse>(conversation, fsStatsResult.error() | toPosixProtoError));
		co_return {};
	}
	auto fsStats = fsStatsResult.value();

	if(targetMount && targetMount->isReadOnly())
		fsStats.flags |= ST_RDONLY;

	resp.set_error(managarm::posix::Errors::SUCCESS);
	resp.set_fstype(fsStats.fsType);
	resp.set_block_size(fsStats.blockSize);
	resp.set_fragment_size(fsStats.fragmentSize);
	resp.set_num_blocks(fsStats.numBlocks);
	resp.set_blocks_free(fsStats.blocksFree);
	resp.set_blocks_free_user(fsStats.blocksFreeUser);
	resp.set_num_inodes(fsStats.numInodes);
	resp.set_inodes_free(fsStats.inodesFree);
	resp.set_inodes_free_user(fsStats.inodesFreeUser);
	resp.set_max_name_length(fsStats.maxNameLength);
	resp.set_fsid0(fsStats.fsid[0]);
	resp.set_fsid1(fsStats.fsid[1]);
	resp.set_flags(fsStats.flags);

	auto [send_resp] = co_await helix_ng::exchangeMsgs(
			conversation,
			helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{})
		);

	FRG_CO_TRY(checkClientIpc(send_resp.error()));
	logBragiReply(resp);
	co_return {};
}

async::result<std::expected<void, DispatchError>>
HandleRequest::operator()(managarm::posix::SynchronizeRequest &&req,
		helix::BorrowedDescriptor conversation, bragi::preamble preamble,
		std::shared_ptr<Process> self, std::shared_ptr<Generation>) {
	id = preamble.id();
	logBragiRequest(req);
	logRequest(logRequests, self, "SYNCHRONIZE", "fd={}, scope={}, flags={:#x}",
			req.fd(), static_cast<int>(req.scope()), req.flags());

	if(req.flags() & ~managarm::posix::SynchronizeFlags::DATA_ONLY) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::SynchronizeResponse>(
			conversation, managarm::posix::Errors::ILLEGAL_ARGUMENTS));
		co_return {};
	}

	auto flags = req.flags() & managarm::posix::SynchronizeFlags::DATA_ONLY
		? protocols::fs::SynchronizeFlags::dataOnly
		: protocols::fs::SynchronizeFlags::none;
	Error result = Error::success;

	if(req.scope() == managarm::posix::SynchronizeScope::FILE
			|| req.scope() == managarm::posix::SynchronizeScope::FILESYSTEM) {
		auto file = self->fileContext()->getFile(req.fd());
		if(!file) {
			FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::SynchronizeResponse>(
				conversation, managarm::posix::Errors::NO_SUCH_FD));
			co_return {};
		}

		if(req.scope() == managarm::posix::SynchronizeScope::FILE) {
			result = co_await file->synchronize(flags);
		} else {
			auto link = file->associatedLink();
			if(!link->getTarget()) {
				FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::SynchronizeResponse>(
					conversation, managarm::posix::Errors::ILLEGAL_OPERATION_TARGET));
				co_return {};
			}

			result = co_await link->getTarget()->superblock()->synchronize(flags);
		}
	} else if(req.scope() == managarm::posix::SynchronizeScope::ALL) {
		auto devices = blockRegistry.devices();

		std::map<FsSuperblock *, std::shared_ptr<MountView>> superblocks;
		collectSuperblocks(rootPath().first, superblocks);
		for(auto &[superblock, view] : superblocks) {
			// Synchronizing a block device also covers the file system mounted on it.
			auto devno = superblock->deviceNumber();
			DeviceId id(major(devno), minor(devno));
			if(std::ranges::any_of(devices, [&](auto &device) { return device->getId() == id; }))
				continue;

			auto e = co_await superblock->synchronize(flags);
			if(result == Error::success && e != Error::success)
				result = e;
		}

		for(auto &device : devices) {
			auto e = co_await device->synchronize(flags);
			if(result == Error::success && e != Error::success)
				result = e;
		}
	} else {
		result = Error::illegalArguments;
	}

	managarm::posix::SynchronizeResponse resp;
	resp.set_error(result | toPosixProtoError);
	auto [sendResp] = co_await helix_ng::exchangeMsgs(
		conversation,
		helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{})
	);
	FRG_CO_TRY(checkClientIpc(sendResp.error()));
	logBragiReply(resp);
	co_return {};
}

async::result<std::expected<void, DispatchError>>
HandleRequest::operator()(managarm::posix::FchmodAtRequest &&req,
		helix::BorrowedDescriptor conversation, bragi::preamble preamble,
		std::shared_ptr<Process> self, std::shared_ptr<Generation>) {
	id = preamble.id();

	auto tailRes = co_await dispatchTail(req, conversation, preamble);
	if(!tailRes)
		co_return std::unexpected(tailRes.error());
	logBragiRequest(req);

	logRequest(logRequests, self, "FCHMODAT");

	ViewPath relative_to;
	smarter::shared_ptr<File, FileHandle> file;
	smarter::shared_ptr<FsLink, LinkRc> target_link;
	std::shared_ptr<MountView> targetMount;

	if(req.fd() == AT_FDCWD) {
		relative_to = self->fsContext()->getWorkingDirectory();
	} else {
		file = self->fileContext()->getFile(req.fd());

		if (!file) {
			FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::FchmodAtResponse>(conversation, managarm::posix::Errors::NO_SUCH_FD));
			co_return {};
		}

		relative_to = {file->associatedMount(), file->associatedLink()};
	}

	if(req.flags() & ~(AT_EMPTY_PATH | AT_SYMLINK_NOFOLLOW)) {
		std::println("posix: unexpected flags {:#x} in fchmodat request", req.flags() & ~(AT_EMPTY_PATH | AT_SYMLINK_NOFOLLOW));
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::FchmodAtResponse>(conversation, managarm::posix::Errors::ILLEGAL_ARGUMENTS));
		co_return {};
	}

	if(req.path().empty() && (req.flags() & AT_EMPTY_PATH)) {
		target_link = relative_to.second;
		targetMount = relative_to.first;
	} else {
		PathResolver resolver;
		resolver.setup(self->fsContext()->getRoot(),
			relative_to, req.path(), self.get());

		ResolveFlags resolveFlags = 0;
		if(req.flags() & AT_SYMLINK_NOFOLLOW)
			resolveFlags |= resolveDontFollow;

		auto resolveResult = co_await resolver.resolve(resolveFlags);

		if(!resolveResult) {
			FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::FchmodAtResponse>(conversation, resolveResult.error() | toPosixError | toPosixProtoError));
			co_return {};
		}

		target_link = resolver.currentLink();
		targetMount = resolver.currentView();
	}

	MountWriteHold writeHold;
	if(targetMount && !writeHold.acquire(targetMount)) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::FchmodAtResponse>(conversation, managarm::posix::Errors::READONLY_FILESYSTEM));
		co_return {};
	}

	auto result = co_await target_link->getTarget()->chmodForCaller(*self, req.mode());
	FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::FchmodAtResponse>(
			conversation, result | toPosixProtoError));
	co_return {};
}

async::result<std::expected<void, DispatchError>>
HandleRequest::operator()(managarm::posix::FchownAtRequest &&req,
		helix::BorrowedDescriptor conversation, bragi::preamble preamble,
		std::shared_ptr<Process> self, std::shared_ptr<Generation>) {
	id = preamble.id();

	auto tailRes = co_await dispatchTail(req, conversation, preamble);
	if(!tailRes)
		co_return std::unexpected(tailRes.error());
	logBragiRequest(req);

	logRequest(logRequests, self, "FCHOWNAT");

	ViewPath relativeTo;
	smarter::shared_ptr<File, FileHandle> file;
	smarter::shared_ptr<FsLink, LinkRc> targetLink;
	std::shared_ptr<MountView> targetMount;

	if(req.fd() == AT_FDCWD) {
		relativeTo = self->fsContext()->getWorkingDirectory();
	} else {
		file = self->fileContext()->getFile(req.fd());

		if (!file) {
			FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::FchownAtResponse>(conversation, managarm::posix::Errors::NO_SUCH_FD));
			co_return {};
		}

		relativeTo = {file->associatedMount(), file->associatedLink()};
	}

	if(req.flags() & ~(AT_EMPTY_PATH | AT_SYMLINK_NOFOLLOW)) {
		std::println("posix: unexpected flags {:#x} in fchownat request", req.flags() & ~(AT_EMPTY_PATH | AT_SYMLINK_NOFOLLOW));
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::FchownAtResponse>(conversation, managarm::posix::Errors::ILLEGAL_ARGUMENTS));
		co_return {};
	}

	if(req.path().empty() && (req.flags() & AT_EMPTY_PATH)) {
		targetLink = relativeTo.second;
		targetMount = relativeTo.first;
	} else {
		PathResolver resolver;
		resolver.setup(self->fsContext()->getRoot(),
			relativeTo, req.path(), self.get());

		ResolveFlags resolveFlags = 0;
		if(req.flags() & AT_SYMLINK_NOFOLLOW)
			resolveFlags |= resolveDontFollow;

		auto resolveResult = co_await resolver.resolve(resolveFlags);

		if(!resolveResult) {
			FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::FchownAtResponse>(conversation, resolveResult.error() | toPosixError | toPosixProtoError));
			co_return {};
		}

		targetLink = resolver.currentLink();
		targetMount = resolver.currentView();
	}

	MountWriteHold writeHold;
	if(targetMount && !writeHold.acquire(targetMount)) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::FchownAtResponse>(conversation, managarm::posix::Errors::READONLY_FILESYSTEM));
		co_return {};
	}

	std::optional<uid_t> uid;
	std::optional<gid_t> gid;
	if(req.uid() != -1)
		uid = req.uid();
	if(req.gid() != -1)
		gid = req.gid();

	auto result = co_await targetLink->getTarget()->chownForCaller(*self, uid, gid);
	if(!result) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::FchownAtResponse>(conversation, result.error() | toPosixProtoError));
		co_return {};
	}

	FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::FchownAtResponse>(conversation, managarm::posix::Errors::SUCCESS));
	co_return {};
}

async::result<std::expected<void, DispatchError>>
HandleRequest::operator()(managarm::posix::UtimensAtRequest &&req,
		helix::BorrowedDescriptor conversation, bragi::preamble preamble,
		std::shared_ptr<Process> self, std::shared_ptr<Generation>) {
	id = preamble.id();

	auto tailRes = co_await dispatchTail(req, conversation, preamble);
	if(!tailRes)
		co_return std::unexpected(tailRes.error());
	logBragiRequest(req);

	logRequest(logRequests || logPaths, self, "UTIMENSAT");

	if(req.atimeNsec() == UTIME_OMIT && req.mtimeNsec() == UTIME_OMIT) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::UtimensAtResponse>(
				conversation, managarm::posix::Errors::SUCCESS));
		co_return {};
	}

	ViewPath relativeTo;
	smarter::shared_ptr<File, FileHandle> file;
	smarter::shared_ptr<FsNode> target = nullptr;
	std::shared_ptr<MountView> targetMount;

	if(req.flags() & ~(AT_SYMLINK_NOFOLLOW | AT_EMPTY_PATH)) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::UtimensAtResponse>(conversation, managarm::posix::Errors::ILLEGAL_ARGUMENTS));
		co_return {};
	}

	if(req.fd() == AT_FDCWD) {
		relativeTo = self->fsContext()->getWorkingDirectory();
	} else {
		file = self->fileContext()->getFile(req.fd());
		if (!file) {
			FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::UtimensAtResponse>(conversation, managarm::posix::Errors::NO_SUCH_FD));
			co_return {};
		}

		relativeTo = {file->associatedMount(), file->associatedLink()};
	}

	if(!req.path().size() && (req.flags() & AT_EMPTY_PATH)) {
		target = relativeTo.second->getTarget();
		targetMount = relativeTo.first;
	} else {
		ResolveFlags resolveFlags = 0;
		if(req.flags() & AT_SYMLINK_NOFOLLOW) {
			resolveFlags |= resolveDontFollow;
		}

		PathResolver resolver;
		resolver.setup(self->fsContext()->getRoot(),
				relativeTo, req.path(), self.get());
		auto resolveResult = co_await resolver.resolve(resolveFlags);
		if(!resolveResult) {
			FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::UtimensAtResponse>(conversation, resolveResult.error() | toPosixError | toPosixProtoError));
			co_return {};
		}

		target = resolver.currentLink()->getTarget();
		targetMount = resolver.currentView();
	}

	MountWriteHold writeHold;
	if(targetMount && !writeHold.acquire(targetMount)) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::UtimensAtResponse>(conversation, managarm::posix::Errors::READONLY_FILESYSTEM));
		co_return {};
	}

	std::optional<timespec> atime = std::nullopt;
	std::optional<timespec> mtime = std::nullopt;

	auto time = clk::getRealtime();
	if(req.atimeNsec() == UTIME_NOW) {
		atime = {time.tv_sec, time.tv_nsec};
	} else if(req.atimeNsec() != UTIME_OMIT) {
		if(req.atimeNsec() > 999'999'999) {
			FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::UtimensAtResponse>(conversation, managarm::posix::Errors::ILLEGAL_ARGUMENTS));
			co_return {};
		}
		atime = {static_cast<time_t>(req.atimeSec()), static_cast<long>(req.atimeNsec())};
	}

	if(req.mtimeNsec() == UTIME_NOW) {
		mtime = {time.tv_sec, time.tv_nsec};
	} else if(req.mtimeNsec() != UTIME_OMIT) {
		if(req.mtimeNsec() > 999'999'999) {
			FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::UtimensAtResponse>(conversation, managarm::posix::Errors::ILLEGAL_ARGUMENTS));
			co_return {};
		}
		mtime = {static_cast<time_t>(req.mtimeSec()), static_cast<long>(req.mtimeNsec())};
	}

	auto setBothToNow = req.atimeNsec() == UTIME_NOW && req.mtimeNsec() == UTIME_NOW;
	auto error = co_await target->utimensatForCaller(*self, atime, mtime, time, setBothToNow);

	FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::UtimensAtResponse>(conversation, error | toPosixProtoError));
	co_return {};
}

async::result<std::expected<void, DispatchError>>
HandleRequest::operator()(managarm::posix::OpenAtRequest &&req,
		helix::BorrowedDescriptor conversation, bragi::preamble preamble,
		std::shared_ptr<Process> self, std::shared_ptr<Generation>) {
	id = preamble.id();

	auto tailRes = co_await dispatchTail(req, conversation, preamble);
	if(!tailRes)
		co_return std::unexpected(tailRes.error());
	logBragiRequest(req);

	if((req.flags() & ~(managarm::posix::OpenFlags::OF_CREATE
			| managarm::posix::OpenFlags::OF_EXCLUSIVE
			| managarm::posix::OpenFlags::OF_NONBLOCK
			| managarm::posix::OpenFlags::OF_CLOEXEC
			| managarm::posix::OpenFlags::OF_TRUNC
			| managarm::posix::OpenFlags::OF_RDONLY
			| managarm::posix::OpenFlags::OF_WRONLY
			| managarm::posix::OpenFlags::OF_RDWR
			| managarm::posix::OpenFlags::OF_PATH
			| managarm::posix::OpenFlags::OF_NOCTTY
			| managarm::posix::OpenFlags::OF_APPEND
			| managarm::posix::OpenFlags::OF_NOFOLLOW
			| managarm::posix::OpenFlags::OF_DIRECTORY))) {
		std::cout << "posix: OPENAT flags not recognized: " << req.flags() << std::endl;
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::OpenAtResponse>(conversation, managarm::posix::Errors::ILLEGAL_ARGUMENTS));
		co_return {};
	}

	if (req.path().length() > PATH_MAX) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::OpenAtResponse>(conversation, managarm::posix::Errors::NAME_TOO_LONG));
		co_return {};
	}

	SemanticFlags semantic_flags = 0;
	if(req.flags() & managarm::posix::OpenFlags::OF_NONBLOCK)
		semantic_flags |= semanticNonBlock;

	if (req.flags() & managarm::posix::OpenFlags::OF_RDONLY)
		semantic_flags |= semanticRead;
	else if (req.flags() & managarm::posix::OpenFlags::OF_WRONLY)
		semantic_flags |= semanticWrite;
	else if (req.flags() & managarm::posix::OpenFlags::OF_RDWR)
		semantic_flags |= semanticRead | semanticWrite;

	if(req.flags() & managarm::posix::OpenFlags::OF_APPEND)
		semantic_flags |= semanticAppend;

	// Special files that don't actually change on-disk data can be opened for writing.
	auto writesToMount = [&](VfsType type) {
		if(!(semantic_flags & semanticWrite) && !(req.flags() & managarm::posix::OpenFlags::OF_TRUNC))
			return false;

		return type == VfsType::regular;
	};

	ViewPath relative_to;
	smarter::shared_ptr<File, FileHandle> file;

	if(req.fd() == AT_FDCWD || req.path().starts_with('/')) {
		relative_to = self->fsContext()->getWorkingDirectory();
	} else {
		file = self->fileContext()->getFile(req.fd());

		if (!file) {
			FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::OpenAtResponse>(conversation, managarm::posix::Errors::NO_SUCH_FD));
			co_return {};
		}

		relative_to = {file->associatedMount(), file->associatedLink()};
	}

	PathResolver resolver;
	resolver.setup(self->fsContext()->getRoot(),
			relative_to, req.path(), self.get());
	auto pathOnly = bool(req.flags() & managarm::posix::OpenFlags::OF_PATH);
	auto create = !pathOnly && (req.flags() & managarm::posix::OpenFlags::OF_CREATE);
	auto exclusive = create && (req.flags() & managarm::posix::OpenFlags::OF_EXCLUSIVE);
	if(create && (req.flags() & managarm::posix::OpenFlags::OF_DIRECTORY)) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::OpenAtResponse>(conversation, managarm::posix::Errors::ILLEGAL_ARGUMENTS));
		co_return {};
	}
	ResolveFlags resolveFlags = 0;
	if(exclusive || (req.flags() & managarm::posix::OpenFlags::OF_NOFOLLOW))
		resolveFlags |= resolveDontFollow;
	MountWriteHold writeHold;
	smarter::shared_ptr<FsLink, LinkRc> link;
	bool created = false;

	if(create) {
		while(true) {
			auto prefix = co_await resolver.resolve(resolvePrefix | resolveOpenCreate);
			if(!prefix) {
				FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::OpenAtResponse>(conversation,
						prefix.error() | toPosixError | toPosixProtoError));
				co_return {};
			}

			auto resolved = co_await resolver.resolve(resolveFlags | resolveAllowMissing);
			if(!resolved) {
				FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::OpenAtResponse>(conversation,
						resolved.error() | toPosixError | toPosixProtoError));
				co_return {};
			}
			if(resolver.hasComponent()) {
				auto parent = resolver.currentLink();
				auto directory = parent->getTarget();
				co_await directory->inodeMutex.async_lock();
				frg::unique_lock inodeLock{frg::adopt_lock, directory->inodeMutex};
				auto search = co_await checkNodeAccess(resolver.accessCredentials(), *directory, X_OK);
				if(search != Error::success) {
					inodeLock.unlock();
					FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::OpenAtResponse>(conversation,
							search | toPosixProtoError));
					co_return {};
				}
				auto existing = co_await directory->getLink(parent.get(), resolver.nextComponent());
				if(existing && existing.value()) {
					inodeLock.unlock();
					if(exclusive) {
						FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::OpenAtResponse>(conversation,
								managarm::posix::Errors::ALREADY_EXISTS));
						co_return {};
					}
					resolver.setup(self->fsContext()->getRoot(), relative_to, req.path(), self.get(),
							resolver.accessCredentials());
					continue;
				}
				if(!existing && existing.error() != Error::noSuchFile) {
					inodeLock.unlock();
					FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::OpenAtResponse>(conversation,
							existing.error() | toPosixProtoError));
					co_return {};
				}
				if(!writeHold.acquire(resolver.currentView())) {
					inodeLock.unlock();
					FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::OpenAtResponse>(conversation,
							managarm::posix::Errors::READONLY_FILESYSTEM));
					co_return {};
				}
				auto permission = co_await checkDirectoryMutation(resolver.accessCredentials(), *directory);
				if(permission != Error::success) {
					inodeLock.unlock();
					FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::OpenAtResponse>(conversation,
							permission | toPosixProtoError));
					co_return {};
				}
				auto result = co_await directory->getLinkOrCreate(parent.get(), self.get(),
						resolver.nextComponent(), req.mode() & 07777, true, self->fsContext()->getUmask());
				if(!result && result.error() == Error::alreadyExists && !exclusive) {
					writeHold = {};
					resolver.setup(self->fsContext()->getRoot(), relative_to, req.path(), self.get(),
							resolver.accessCredentials());
					continue;
				}
				if(!result) {
					inodeLock.unlock();
					FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::OpenAtResponse>(conversation,
							result.error() | toPosixProtoError));
					co_return {};
				}
				link = std::move(result.value());
				created = true;
			} else if(exclusive) {
				FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::OpenAtResponse>(conversation,
						managarm::posix::Errors::ALREADY_EXISTS));
				co_return {};
			} else {
				link = resolver.currentLink();
			}
			break;
		}
	} else {
		auto resolved = co_await resolver.resolve(resolveFlags);
		if(!resolved) {
			FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::OpenAtResponse>(conversation,
					resolved.error() | toPosixError | toPosixProtoError));
			co_return {};
		}
		link = resolver.currentLink();
	}

	logRequest(logRequests || logPaths, self, "OPENAT", "'{}'",
			ViewPath{resolver.currentView(), link}.getPath(self->fsContext()->getRoot()));

	auto node = link->getTarget();
	auto type = node->getType();
	if(type == VfsType::directory && (create || (semantic_flags & semanticWrite))) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::OpenAtResponse>(conversation, managarm::posix::Errors::IS_DIRECTORY));
		co_return {};
	}
	if((req.flags() & managarm::posix::OpenFlags::OF_DIRECTORY) && type != VfsType::directory) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::OpenAtResponse>(conversation, managarm::posix::Errors::NOT_A_DIRECTORY));
		co_return {};
	}

	if(pathOnly) {
		auto dummyFile = smarter::make_shared<DummyFile>(resolver.currentView(), link);
		dummyFile->setupWeakFile(dummyFile);
		DummyFile::serve(dummyFile);
		file = File::constructHandle(std::move(dummyFile));
	} else {
		if(type == VfsType::symlink) {
			FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::OpenAtResponse>(conversation, managarm::posix::Errors::SYMBOLIC_LINK_LOOP));
			co_return {};
		}

		auto requested = 0;
		if(semantic_flags & semanticRead)
			requested |= R_OK;
		if((semantic_flags & semanticWrite) || (req.flags() & managarm::posix::OpenFlags::OF_TRUNC))
			requested |= W_OK;
		if(!created) {
			auto permission = co_await checkNodeAccess(resolver.accessCredentials(), *node, requested);
			if(permission != Error::success) {
				FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::OpenAtResponse>(conversation,
						permission | toPosixProtoError));
				co_return {};
			}
		}

		if(writesToMount(type) && !writeHold && !writeHold.acquire(resolver.currentView())) {
			FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::OpenAtResponse>(conversation,
					managarm::posix::Errors::READONLY_FILESYSTEM));
			co_return {};
		}
		auto result = co_await node->open(self.get(), resolver.currentView(), std::move(link), semantic_flags);
		if(!result) {
			FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::OpenAtResponse>(conversation, result.error() | toPosixProtoError));
			co_return {};
		}
		file = std::move(result.value());
		if(file && type == VfsType::regular && (semantic_flags & semanticWrite))
			file->setWriteHold(std::move(writeHold));
	}

	if(!file) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::OpenAtResponse>(conversation, managarm::posix::Errors::FILE_NOT_FOUND));
		co_return {};
	}
	file->setAccessMode(semantic_flags);

	auto pg = self->pgPointer();
	if(file->isTerminal() &&
		!(req.flags() & managarm::posix::OpenFlags::OF_NOCTTY) &&
		pg &&
		pg->getSession()->getSessionId() == (pid_t)self->pid() &&
		!pg->getSession()->hasControllingTerminal()) {
		// POSIX 1003.1-2017 11.1.3
		auto cts = co_await file->getControllingTerminal();
		if(!cts) {
			if(cts.error() != Error::notTerminal)
				std::cout << "posix: Unable to get controlling terminal (" << (int)cts.error() << ")" << std::endl;
		} else {
			// This re-checks the conditions above since the session may have changed meanwhile.
			(void)cts.value()->assignSessionOf(self.get(), false);
		}
	}

	if(!pathOnly && (req.flags() & managarm::posix::OpenFlags::OF_TRUNC)) {
		auto result = co_await file->truncateOnOpen();
		// Objects that do not support truncation ignore O_TRUNC.
		if(!result && result.error() != protocols::fs::Error::illegalOperationTarget) {
			FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::OpenAtResponse>(conversation, result.error() | toPosixError | toPosixProtoError));
			co_return {};
		}
	}
	auto fd = self->fileContext()->attachFile(file,
			req.flags() & managarm::posix::OpenFlags::OF_CLOEXEC);

	managarm::posix::OpenAtResponse resp;
	if (fd) {
		resp.set_error(managarm::posix::Errors::SUCCESS);
		resp.set_fd(fd.value());
	} else {
		resp.set_error(fd.error() | toPosixProtoError);
	}

	auto [sendResp] = co_await helix_ng::exchangeMsgs(
			conversation,
			helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{})
		);
	FRG_CO_TRY(checkClientIpc(sendResp.error()));
	logBragiReply(resp);
	co_return {};
}

async::result<std::expected<void, DispatchError>>
HandleRequest::operator()(managarm::posix::MknodAtRequest &&req,
		helix::BorrowedDescriptor conversation, bragi::preamble preamble,
		std::shared_ptr<Process> self, std::shared_ptr<Generation>) {
	id = preamble.id();

	auto tailRes = co_await dispatchTail(req, conversation, preamble);
	if(!tailRes)
		co_return std::unexpected(tailRes.error());
	logBragiRequest(req);

	logRequest(logRequests || logPaths, self, "MKNODAT", "path='{}' mode={:o} device={:#x}", req.path(), req.mode(), req.device());

	managarm::posix::MknodAtResponse resp;

	ViewPath relative_to;
	smarter::shared_ptr<File, FileHandle> file;

	if(!req.path().size()) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::MknodAtResponse>(conversation, managarm::posix::Errors::ILLEGAL_ARGUMENTS));
		co_return {};
	}

	if(req.dirfd() == AT_FDCWD) {
		relative_to = self->fsContext()->getWorkingDirectory();
	} else {
		file = self->fileContext()->getFile(req.dirfd());

		if(!file) {
			FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::MknodAtResponse>(conversation, managarm::posix::Errors::NO_SUCH_FD));
			co_return {};
		}

		relative_to = {file->associatedMount(), file->associatedLink()};
	}

	// mknod never creates a directory, so a trailing slash suppresses creation.
	PathResolver resolver;
	resolver.setup(self->fsContext()->getRoot(),
			relative_to, req.path(), self.get());
	auto resolveResult = co_await resolver.resolve(resolvePrefix | resolveCreatesNonDirectory);
	if(!resolveResult) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::MknodAtResponse>(conversation,
				resolveResult.error() | toPosixError | toPosixProtoError));
		co_return {};
	}

	if(!resolver.hasComponent()) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::MknodAtResponse>(conversation, managarm::posix::Errors::ALREADY_EXISTS));
		co_return {};
	}

	auto parentLink = resolver.currentLink();
	auto parent = parentLink->getTarget();
	co_await parent->inodeMutex.async_lock();
	frg::unique_lock inodeLock{frg::adopt_lock, parent->inodeMutex};
	auto search = co_await checkNodeAccess(resolver.accessCredentials(), *parent, X_OK);
	if(search != Error::success) {
		inodeLock.unlock();
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::MknodAtResponse>(conversation, search | toPosixProtoError));
		co_return {};
	}

	// Report existing entries before calling into the file system, which may
	// not support creating entries at all. This is only a hint: a concurrent creation is
	// caught by the file system, whose error stays authoritative.
	auto existsResult = co_await parent->getLink(parentLink.get(), resolver.nextComponent());
	if (existsResult) {
		inodeLock.unlock();
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::MknodAtResponse>(conversation, managarm::posix::Errors::ALREADY_EXISTS));
		co_return {};
	}

	MountWriteHold writeHold{resolver.currentView()};
	if(!writeHold) {
		inodeLock.unlock();
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::MknodAtResponse>(conversation, managarm::posix::Errors::READONLY_FILESYSTEM));
		co_return {};
	}

	auto permission = co_await checkDirectoryMutation(resolver.accessCredentials(), *parent);
	if(permission != Error::success) {
		inodeLock.unlock();
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::MknodAtResponse>(conversation,
				permission | toPosixProtoError));
		co_return {};
	}

	VfsType type;
	DeviceId dev;
	if(S_ISDIR(req.mode())) {
		type = VfsType::directory;
	} else if(S_ISCHR(req.mode())) {
		type = VfsType::charDevice;
	} else if(S_ISBLK(req.mode())) {
		type = VfsType::blockDevice;
	} else if(S_ISREG(req.mode())) {
		type = VfsType::regular;
	} else if(S_ISFIFO(req.mode())) {
		type = VfsType::fifo;
	} else if(S_ISLNK(req.mode())) {
		type = VfsType::symlink;
	} else if(S_ISSOCK(req.mode())) {
		type = VfsType::socket;
	} else {
		type = VfsType::null;
	}

	// TODO: Verify the proper error return here.
	if(type == VfsType::charDevice || type == VfsType::blockDevice) {
		dev.first = major(req.device());
		dev.second = minor(req.device());

		auto result = co_await parent->mkdev(parentLink.get(), self.get(), resolver.nextComponent(), type, dev,
				req.mode() & 07777, self->fsContext()->getUmask());
		inodeLock.unlock();
		if(!result) {
			if(result.error() == Error::illegalOperationTarget) {
				FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::MknodAtResponse>(conversation, managarm::posix::Errors::ILLEGAL_ARGUMENTS));
				co_return {};
			} else {
				FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::MknodAtResponse>(conversation,
						result.error() | toPosixProtoError));
				co_return {};
			}
		}
	} else if(type == VfsType::fifo) {
		auto result = co_await parent->mkfifo(
			parentLink.get(), self.get(),
			resolver.nextComponent(),
			req.mode() & 07777, self->fsContext()->getUmask()
		);
		inodeLock.unlock();
		if(!result) {
			if(result.error() == Error::illegalOperationTarget) {
				FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::MknodAtResponse>(conversation, managarm::posix::Errors::ILLEGAL_ARGUMENTS));
				co_return {};
			} else {
				FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::MknodAtResponse>(conversation,
						result.error() | toPosixProtoError));
				co_return {};
			}
		}
	} else if(type == VfsType::socket) {
		auto result = co_await parent->mksocket(parentLink.get(), self.get(), resolver.nextComponent(),
				req.mode() & 07777, self->fsContext()->getUmask());
		inodeLock.unlock();
		if(!result) {
			if(result.error() == Error::illegalOperationTarget) {
				FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::MknodAtResponse>(conversation, managarm::posix::Errors::ILLEGAL_ARGUMENTS));
				co_return {};
			} else {
				FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::MknodAtResponse>(conversation,
						result.error() | toPosixProtoError));
				co_return {};
			}
		}
	} else {
		// TODO: Handle regular files.
		std::cout << "\e[31mposix: Creating regular files with mknod is not supported.\e[39m" << std::endl;
		inodeLock.unlock();
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::MknodAtResponse>(conversation, managarm::posix::Errors::ILLEGAL_ARGUMENTS));
		co_return {};
	}
	resp.set_error(managarm::posix::Errors::SUCCESS);

	auto [send_resp] = co_await helix_ng::exchangeMsgs(
			conversation,
			helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{})
		);

	FRG_CO_TRY(checkClientIpc(send_resp.error()));
	logBragiReply(resp);
	co_return {};
}

async::result<std::expected<void, DispatchError>>
HandleRequest::operator()(managarm::posix::UmaskRequest &&req,
		helix::BorrowedDescriptor conversation, bragi::preamble preamble,
		std::shared_ptr<Process> self, std::shared_ptr<Generation>) {
	id = preamble.id();
	logBragiRequest(req);

	logRequest(logRequests, self, "UMASK", "newmask={:o}", req.newmask());

	managarm::posix::UmaskResponse resp;
	mode_t oldmask = self->fsContext()->setUmask(req.newmask());
	resp.set_oldmask(oldmask);

	auto [send_resp] = co_await helix_ng::exchangeMsgs(
		conversation,
		helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{})
	);

	FRG_CO_TRY(checkClientIpc(send_resp.error()));
	logBragiReply(resp);
	co_return {};
}

async::result<std::expected<void, DispatchError>>
HandleRequest::operator()(managarm::posix::GetCwdRequest &&req,
		helix::BorrowedDescriptor conversation, bragi::preamble preamble,
		std::shared_ptr<Process> self, std::shared_ptr<Generation>) {
	id = preamble.id();
	logBragiRequest(req);
	auto cwd = self->fsContext()->getWorkingDirectory();

	managarm::posix::GetCwdResponse resp;
	std::string path;
	if(cwd.first->isDetached()) {
		resp.set_error(managarm::posix::Errors::FILE_NOT_FOUND);
	}else{
		path = cwd.getPath(self->fsContext()->getRoot());
		resp.set_error(managarm::posix::Errors::SUCCESS);
	}
	resp.set_size(path.size());

	logRequest(logRequests, self, "GETCWD", "path={}", path);

	auto [send_resp, send_path] = co_await helix_ng::exchangeMsgs(
	    conversation,
	    helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{}),
	    helix_ng::sendBuffer(
	        path.data(), std::min(static_cast<size_t>(req.size()), path.size() + 1)
	    )
	);
	FRG_CO_TRY(checkClientIpc(send_resp.error()));
	FRG_CO_TRY(checkClientIpc(send_path.error()));
	logBragiReply(resp);
	co_return {};
}

async::result<std::expected<void, DispatchError>>
HandleRequest::operator()(managarm::posix::TtyNameRequest &&req,
		helix::BorrowedDescriptor conversation, bragi::preamble preamble,
		std::shared_ptr<Process> self, std::shared_ptr<Generation>) {
	id = preamble.id();
	logBragiRequest(req);
	logRequest(logRequests, self, "TTY_NAME", "fd={}", req.fd());

	managarm::posix::TtyNameResponse resp;
	resp.set_error(managarm::posix::Errors::SUCCESS);

	auto file = self->fileContext()->getFile(req.fd());
	if(!file) {
		resp.set_error(managarm::posix::Errors::NO_SUCH_FD);
	} else if(auto ttynameResult = co_await file->ttyname(); !ttynameResult) {
		resp.set_error(ttynameResult.error() | toPosixProtoError);
	} else {
		resp.set_path(ttynameResult.value());
	}

	auto [send_resp, send_tail] = co_await helix_ng::exchangeMsgs(conversation,
		helix_ng::sendBragiHeadTail(resp, frg::stl_allocator{})
	);
	FRG_CO_TRY(checkClientIpc(send_resp.error()));
	FRG_CO_TRY(checkClientIpc(send_tail.error()));
	logBragiReply(resp);
	co_return {};
}

} // namespace requests

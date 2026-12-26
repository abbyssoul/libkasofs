/*
*  Copyright (C) Ivan Ryabov - All Rights Reserved
*
*  Unauthorized copying of this file, via any medium is strictly prohibited.
*  Proprietary and confidential.
*
*  Written by Ivan Ryabov <abbyssoul@gmail.com>
*/
#include "kasofs/extras/hostDriver.hpp"

#include <solace/posixErrorDomain.hpp>

#include <algorithm>  // std::min
#include <cerrno>
#include <charconv>  // std::to_chars
#include <climits>  // NAME_MAX
#include <cstddef>  // offsetof
#include <cstring>  // memcpy
#include <functional>  // std::less
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <string_view>

#include <dirent.h>
#include <fcntl.h>
#include <linux/fs.h>  // RENAME_NOREPLACE
#include <sys/fanotify.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <sys/uio.h>  // preadv2
#include <unistd.h>


using namespace kasofs;
using namespace Solace;


namespace {

/// A file descriptor that is closed with its owner.
struct Descriptor {
	explicit Descriptor(int descriptor) noexcept
		: fd{descriptor}
	{}

	~Descriptor() {
		if (fd >= 0) {
			::close(fd);
		}
	}

	Descriptor(Descriptor const&) = delete;
	Descriptor& operator= (Descriptor const&) = delete;

	explicit operator bool() const noexcept { return fd >= 0; }

	int release() noexcept { return exchange(fd, -1); }

	void close() noexcept { Descriptor{release()}; }

	int fd;
};


/// Whether to close a descriptor can take long: the file is freed if it was removed, or was written to.
bool
canWaitToClose(int fd, bool isPathFd = false) noexcept {
	struct stat stats;
	if (!isPathFd && (fcntl(fd, F_GETFL) & O_ACCMODE) != O_RDONLY) {
		return true;
	}
	return fstat(fd, &stats) == 0 && stats.st_nlink == 0;
}


kasofs::Result<void>
closeWith(std::shared_ptr<HostFS::Closer const> const& closer, int fd, bool isPathFd = false) noexcept {
	if (closer && canWaitToClose(fd, isPathFd)) {
		(*closer)(fd);
		return Ok();
	}

	if (::close(fd) != 0) {
		return makeErrno("close");
	}

	return Ok();
}


/// Path of a file that is open, whatever its name is now. It leads to the file itself, also from an O_PATH descriptor.
struct PathOf {
	explicit PathOf(int fd) noexcept {
		constexpr char Prefix[] = "/proc/self/fd/";
		constexpr size_t PrefixLen = sizeof(Prefix) - 1;
		std::memcpy(value, Prefix, PrefixLen);
		auto const [end, ec] = std::to_chars(value + PrefixLen, value + sizeof(value) - 1, fd);
		*end = '\0';
	}

	char value[32];
};


std::string
toString(StringView view) {
	return std::string{view.data(), view.size()};
}

/// A name as the system wants it. One that is too long is cut, but stays too long, so the system refuses it.
struct NameOf {
	explicit NameOf(StringView name) noexcept {
		auto const size = std::min<size_t>(name.size(), NAME_MAX + 1);
		std::memcpy(value, name.data(), size);
		value[size] = '\0';
	}

	char value[NAME_MAX + 2];
};

/// A node is represented by an O_PATH descriptor of its file. Such a one gives no access to the content.
int
fdOf(INode const& node) noexcept {
	return static_cast<int>(node.vfsData);
}

int
openFlags(Permissions op) noexcept {
	auto const access = !op.can(Permissions::WRITE)
			? O_RDONLY
			: op.can(Permissions::READ) ? O_RDWR : O_WRONLY;

	return access | O_CLOEXEC | O_NOCTTY | O_NONBLOCK;
}

NodeKind
kindOf(mode_t mode) noexcept {
	return S_ISREG(mode) ? NodeKind::File
		 : S_ISDIR(mode) ? NodeKind::Directory
		 : S_ISLNK(mode) ? NodeKind::Symlink
						 : NodeKind::Special;
}

INode
toNode(struct stat const& stats, int fd) noexcept {
	auto const kind = kindOf(stats.st_mode);
	auto node = INode{static_cast<VfsNodeType>(kind),
					  User{stats.st_uid, stats.st_gid},
					  FilePermissions{kind == NodeKind::Special ? 0 : static_cast<uint32>(stats.st_mode & 0777)}};
	node.kind = kind;
	node.fileId = stats.st_ino;
	node.vfsData = static_cast<INode::VfsData>(fd);
	node.nLinks = static_cast<uint32>(stats.st_nlink);
	node.dataSize = static_cast<INode::size_type>(stats.st_size);
	node.atime = static_cast<uint32>(stats.st_atim.tv_sec);
	node.atimeNsec = static_cast<uint32>(stats.st_atim.tv_nsec);
	node.mtime = static_cast<uint32>(stats.st_mtim.tv_sec);
	node.mtimeNsec = static_cast<uint32>(stats.st_mtim.tv_nsec);
	// Changes with the content, also when others change it
	node.version = (node.mtime * 2654435761U) ^ node.mtimeNsec ^ static_cast<uint32>(stats.st_size);

	return node;
}

/// What a directory says about a file: its kind and its identity.
INode
toNode(dirent const& entry) noexcept {
	auto const kind = kindOf(DTTOIF(entry.d_type));
	auto node = INode{static_cast<VfsNodeType>(kind), User{0, 0}, FilePermissions{0}};
	node.kind = kind;
	node.fileId = entry.d_ino;

	return node;
}

/// Node of a file, which takes over the descriptor.
kasofs::Result<INode>
makeNode(Descriptor&& file, uint64 device, StringLiteral tag) noexcept {
	struct stat stats;
	if (!file || fstat(file.fd, &stats) != 0) {
		return makeErrno(tag);
	}
	if (stats.st_dev != device) {  // Something is mounted here
		return makeError(GenericError::XDEV, tag);
	}

	return kasofs::Result<INode>{types::okTag, toNode(stats, file.release())};
}

/// Look up a name in a directory, without following it.
kasofs::Result<INode>
nodeAt(INode const& dir, char const* name, uint64 device, StringLiteral tag) noexcept {
	return makeNode(Descriptor{openat(fdOf(dir), name, O_PATH | O_NOFOLLOW | O_CLOEXEC)}, device, tag);
}

kasofs::Result<off_t>
toOffset(Filesystem::size_type offset, StringLiteral tag) noexcept {
	if (offset > static_cast<Filesystem::size_type>(std::numeric_limits<off_t>::max())) {
		return makeError(GenericError::INVAL, tag);
	}

	return Ok(static_cast<off_t>(offset));
}

kasofs::Result<Filesystem::size_type>
readFrom(int fd, Filesystem::size_type offset, MutableMemoryView dest) noexcept {
	auto const position = toOffset(offset, "read");
	if (!position) {
		return Error{position.getError()};
	}

	while (true) {
		auto const count = pread(fd, dest.dataAddress(), dest.size(), *position);
		if (count >= 0) {
			return Ok(static_cast<Filesystem::size_type>(count));
		}
		if (errno != EINTR) {
			return makeErrno("read");
		}
	}
}

/// Writes of at least this size are for the disk soon, if they are past the beginning of the file, @see startStoring.
constexpr Filesystem::size_type LargeWrite = 64 * 1024;
/// What is written before this offset is left to the kernel: small files are often removed or replaced soon.
constexpr off_t EndOfSmallFiles = 8 * 1024 * 1024;

/**
 * Have the kernel begin to put what was written on the disk, instead of some seconds later. Otherwise most of a large
 * file is still in memory when it is synced, and the client has to wait for all of that then. This does not wait for
 * the disk, unless it has more to do than it can queue. It promises nothing: the sync does, and it reports errors.
 */
void
startStoring(int fd, off_t offset, Filesystem::size_type size) noexcept {
	if (size >= LargeWrite && offset >= EndOfSmallFiles) {
		sync_file_range(fd, offset, static_cast<off_t>(size), SYNC_FILE_RANGE_WRITE);
	}
}

kasofs::Result<Filesystem::size_type>
writeTo(int fd, Filesystem::size_type offset, MemoryView src) noexcept {
	auto const position = toOffset(offset, "write");
	if (!position) {
		return Error{position.getError()};
	}

	Filesystem::size_type written = 0;
	while (written < src.size()) {
		auto const rest = src.slice(written, src.size());
		auto const count = pwrite(fd, rest.dataAddress(), rest.size(), *position + static_cast<off_t>(written));
		if (count > 0) {
			written += static_cast<Filesystem::size_type>(count);
		} else if (count == 0 || errno != EINTR) {
			if (written > 0) {  // The next write gets the error
				break;
			}
			return makeErrno("write");
		}
	}
	startStoring(fd, *position, written);

	return Ok(mv(written));
}

/// @see SharedContent::splice
kasofs::Result<Optional<Filesystem::size_type>>
spliceFrom(int fd, Filesystem::size_type offset, Filesystem::size_type count, int pipe) noexcept {
	using Outcome = kasofs::Result<Optional<Filesystem::size_type>>;

	auto const start = toOffset(offset, "read");
	if (!start) {
		return Error{start.getError()};
	}

	off64_t position = *start;
	Filesystem::size_type moved = 0;
	while (moved < count) {
		auto const size = ::splice(fd, &position, pipe, nullptr, count - moved, SPLICE_F_NONBLOCK);
		if (size > 0) {
			moved += static_cast<Filesystem::size_type>(size);
		} else if (size == 0 || moved > 0) {  // The end, or a full pipe. An error is for the read of the rest to report.
			break;
		} else if (errno == EINVAL || errno == EAGAIN) {  // Not for this file system, or no space at all
			return Outcome{types::okTag, Optional<Filesystem::size_type>{none}};
		} else if (errno != EINTR) {
			return makeErrno("read");
		}
	}

	return Outcome{types::okTag, Optional<Filesystem::size_type>{moved}};
}

kasofs::Result<void>
syncOf(int fd) noexcept {
	if (fsync(fd) != 0) {
		return makeErrno("sync");
	}

	return Ok();
}


/// An open file with a descriptor of its own.
struct HostContent final : public SharedContent {
	/// Takes over the descriptor.
	HostContent(int fd, std::shared_ptr<HostFS::Closer const> closer) noexcept
		: _file{fd}
		, _closer{mv(closer)}
	{}

	~HostContent() override { closeWith(_closer, _file.release()); }

	HostContent(HostContent const&) = delete;
	HostContent& operator= (HostContent const&) = delete;

	kasofs::Result<size_type>
	read(size_type offset, MutableMemoryView dest) override { return readFrom(_file.fd, offset, dest); }

	kasofs::Result<size_type>
	write(size_type offset, MemoryView src) override { return writeTo(_file.fd, offset, src); }

	kasofs::Result<void>
	sync() override { return syncOf(_file.fd); }

	kasofs::Result<Optional<size_type>>
	splice(size_type offset, size_type count, int pipe) override { return spliceFrom(_file.fd, offset, count, pipe); }

	int descriptor() const noexcept override { return _file.fd; }

private:
	Descriptor								_file;
	std::shared_ptr<HostFS::Closer const>	_closer;
};

}  // anonymous namespace


/// The files that are watched, by the handles that the kernel names them with in its events.
struct HostFS::Watches {
	explicit Watches(Descriptor&& queue) noexcept
		: events{queue.release()}
	{}

	Descriptor									events;
	std::map<std::string, uint64, std::less<>>	fileIds{};  //!< Can be searched without making a string
};


kasofs::Result<std::unique_ptr<HostFS>>
HostFS::make(StringView path, Closer closer) {
	auto root = Descriptor{::open(toString(path).c_str(), O_PATH | O_DIRECTORY | O_CLOEXEC)};
	struct stat stats;
	if (!root || fstat(root.fd, &stats) != 0) {
		return makeErrno("HostFS: directory");
	}

	// Open files are found by it: better to fail now than on every request
	if (access(PathOf{root.fd}.value, F_OK) != 0) {
		return makeErrno("HostFS: /proc is needed");
	}

	auto shared = closer ? std::make_shared<Closer const>(mv(closer)) : nullptr;
	auto driver = std::make_unique<HostFS>(PassKey{}, root.fd, stats.st_dev, geteuid(), mv(shared));
	root.release();

	return Ok(mv(driver));
}


HostFS::HostFS(PassKey, int rootFd, uint64 device, uint32 uid, std::shared_ptr<Closer const> closer) noexcept
	: _root{rootFd}
	, _device{device}
	, _uid{uid}
	, _closer{mv(closer)}
{}


HostFS::~HostFS() {
	::close(_root);
}


kasofs::Result<INode>
HostFS::root() {
	return makeNode(Descriptor{fcntl(_root, F_DUPFD_CLOEXEC, 0)}, _device, "HostFS::root");
}


bool
HostFS::userCan(User user, INode const&, Permissions) const noexcept {
	return user.uid == _uid;  // The kernel checks the rest: it knows more than the permission bits
}


kasofs::Result<INode>
HostFS::stat(INode const& node) noexcept {
	struct stat stats;
	if (fstat(fdOf(node), &stats) != 0) {
		return makeErrno("HostFS::stat");
	}

	return kasofs::Result<INode>{types::okTag, toNode(stats, fdOf(node))};
}


kasofs::Result<INode>
HostFS::lookup(INode const& dir, StringView name) {
	return nodeAt(dir, NameOf{name}.value, _device, "lookup");
}


kasofs::Result<INode>
HostFS::describe(INode const& dir, StringView name) {
	struct stat stats;
	if (fstatat(fdOf(dir), NameOf{name}.value, &stats, AT_SYMLINK_NOFOLLOW) != 0) {
		return makeErrno("lookup");
	}
	if (stats.st_dev != _device) {  // As for lookup
		return makeError(GenericError::XDEV, "lookup");
	}

	return kasofs::Result<INode>{types::okTag, toNode(stats, -1)};
}


namespace {

kasofs::Result<TreeFilesystem::NewFile>
createFileIn(INode const& dir, StringView name, FilePermissions perms, Permissions op, uint64 device) noexcept {
	auto const fileName = NameOf{name};
	auto file = Descriptor{openat(fdOf(dir), fileName.value, O_CREAT | O_EXCL | O_NOFOLLOW | openFlags(op),
								  static_cast<mode_t>(perms.value & 0777))};
	if (!file) {
		return makeErrno("create");
	}

	auto maybeNode = makeNode(Descriptor{::open(PathOf{file.fd}.value, O_PATH | O_CLOEXEC)}, device, "create");
	if (!maybeNode) {
		unlinkat(fdOf(dir), fileName.value, 0);
		return maybeNode.moveError();
	}

	auto const fid = static_cast<Filesystem::OpenFID>(file.release());
	return kasofs::Result<TreeFilesystem::NewFile>{types::okTag, TreeFilesystem::NewFile{*maybeNode, fid}};
}

kasofs::Result<INode>
createDirectoryIn(INode const& dir, StringView name, FilePermissions perms, uint64 device) noexcept {
	auto const dirName = NameOf{name};
	if (mkdirat(fdOf(dir), dirName.value, static_cast<mode_t>(perms.value & 0777)) != 0) {
		return makeErrno("mkdir");
	}

	return nodeAt(dir, dirName.value, device, "mkdir");
}

kasofs::Result<INode>
createSymlinkIn(INode const& dir, StringView name, StringView target, uint64 device) {
	auto const linkName = NameOf{name};
	if (target.contains('\0')) {
		return makeError(GenericError::INVAL, "symlink");
	}
	if (symlinkat(toString(target).c_str(), fdOf(dir), linkName.value) != 0) {
		return makeErrno("symlink");
	}

	return nodeAt(dir, linkName.value, device, "symlink");
}

kasofs::Result<void>
linkIn(INode const& dir, StringView name, INode const& target) noexcept {
	if (target.kind == NodeKind::Symlink) {  // The path of its descriptor would be followed
		return makeError(SystemErrors::OPNOTSUPP, "link: symbolic link");
	}
	if (linkat(AT_FDCWD, PathOf{fdOf(target)}.value, fdOf(dir), NameOf{name}.value, AT_SYMLINK_FOLLOW) != 0) {
		return makeErrno("link");
	}

	return Ok();
}

kasofs::Result<void>
removeIn(INode const& dir, StringView name) noexcept {
	auto const fileName = NameOf{name};
	if (unlinkat(fdOf(dir), fileName.value, 0) != 0 &&
		(errno != EISDIR || unlinkat(fdOf(dir), fileName.value, AT_REMOVEDIR) != 0)) {
		return makeErrno("remove");
	}

	return Ok();
}

kasofs::Result<void>
renameIn(INode const& fromDir, StringView from, INode const& toDir, StringView to, bool replaces) noexcept {
	// Not every C library has a function for it
	if (syscall(SYS_renameat2, fdOf(fromDir), NameOf{from}.value, fdOf(toDir), NameOf{to}.value,
				replaces ? 0U : static_cast<unsigned>(RENAME_NOREPLACE)) != 0) {
		return makeErrno("rename");
	}

	return Ok();
}

kasofs::Result<Filesystem::OpenFID>
openFile(INode const& node, Permissions op, bool truncates = false) noexcept {
	if (node.kind == NodeKind::Symlink) {
		return makeError(SystemErrors::LOOP, "open: symbolic link");
	}
	if (node.kind == NodeKind::Special) {  // To open a device can have effects, and a pipe can wait
		return makeError(GenericError::PERM, "open: not a file");
	}

	auto const flags = openFlags(op) | (truncates ? O_TRUNC : 0);
	auto const fd = ::open(PathOf{fdOf(node)}.value, flags);
	if (fd < 0) {
		return makeErrno("open");
	}

	return Ok(static_cast<Filesystem::OpenFID>(fd));
}

kasofs::Result<void>
truncateTo(int fd, Filesystem::size_type size) noexcept {
	auto const newSize = toOffset(size, "truncate");
	if (!newSize) {
		return Error{newSize.getError()};
	}
	if (ftruncate(fd, *newSize) != 0) {
		return makeErrno("truncate");
	}

	return Ok();
}

/// An operation for another thread. It has descriptors of its own, as the nodes can be gone when it runs.
struct HostTask final : public TreeTask {
	HostTask(TreeRequest const& request, Descriptor&& node, Descriptor&& otherNode, uint64 device) noexcept
		: _request{request}
		, _device{device}
		, _node{node.release()}
		, _otherNode{otherNode.release()}
	{
		_request.node.vfsData = static_cast<INode::VfsData>(_node.fd);
		_request.otherNode.vfsData = static_cast<INode::VfsData>(_otherNode.fd);
	}

	void run() noexcept override {
		try {
			_error = perform();
		} catch (...) {
			_error = makeError(GenericError::NOMEM, "HostFS");
		}

		// Here, as it can be the last to use a file that somebody removed
		_node.close();
		_otherNode.close();
	}

	kasofs::Result<Made> take() override {
		if (_error) {
			return Error{*_error};
		}

		_madeNode.release();
		return kasofs::Result<Made>{types::okTag, Made{_made, static_cast<Filesystem::OpenFID>(_madeFile.release())}};
	}

private:
	using Failure = std::optional<Error>;

	Failure perform() {
		auto const& dir = _request.node;
		auto const name = _request.name;
		using enum TreeRequest::Kind;
		switch (_request.kind) {
		case CreateFile: {
			auto made = createFileIn(dir, name, _request.permissions, _request.mode, _device);
			if (!made) {
				return made.moveError();
			}
			_madeFile.fd = static_cast<int>((*made).fid);
			return keep((*made).node);
		}
		case CreateDirectory:
			return keep(createDirectoryIn(dir, name, _request.permissions, _device));
		case CreateSymlink:
			return keep(createSymlinkIn(dir, name, _request.otherName, _device));
		case Open:
			return open();
		case Link:
			return failureOf(linkIn(dir, name, _request.otherNode));
		case Remove:
			return failureOf(removeIn(dir, name));
		case Rename:
			return failureOf(renameIn(dir, name, _request.otherNode, _request.otherName, _request.replaces));
		}

		return makeError(SystemErrors::OPNOTSUPP, "HostFS");
	}

	Failure open() noexcept {
		auto const canOpenTrunc = _request.truncates && _request.mode.can(Permissions::WRITE);
		if (_request.truncates && !canOpenTrunc) {
			auto maybeFile = openFile(_request.node, Permissions::WRITE);
			if (!maybeFile) {
				return maybeFile.moveError();
			}
			auto const file = Descriptor{static_cast<int>(*maybeFile)};
			if (auto truncated = truncateTo(file.fd, 0); !truncated) {
				return truncated.moveError();
			}
		}

		auto maybeFile = openFile(_request.node, _request.mode, canOpenTrunc);
		if (!maybeFile) {
			return maybeFile.moveError();
		}
		_madeFile.fd = static_cast<int>(*maybeFile);
		return std::nullopt;
	}

	Failure keep(INode const& node) noexcept {
		_made = node;
		_madeNode.fd = fdOf(node);
		return std::nullopt;
	}

	Failure keep(kasofs::Result<INode>&& node) noexcept { return node ? keep(*node) : Failure{node.moveError()}; }

	static Failure
	failureOf(kasofs::Result<void>&& result) noexcept { return result ? Failure{} : Failure{result.moveError()}; }

	TreeRequest	_request;
	uint64		_device;
	Descriptor	_node;
	Descriptor	_otherNode;
	Failure		_error{};
	INode		_made{0, User{0, 0}, FilePermissions{0}};
	Descriptor	_madeNode{-1};
	Descriptor	_madeFile{-1};
};

}  // anonymous namespace


kasofs::Result<TreeFilesystem::NewFile>
HostFS::createFile(INode const& dir, StringView name, FilePermissions perms, Permissions op) {
	return createFileIn(dir, name, perms, op, _device);
}


kasofs::Result<INode>
HostFS::createDirectory(INode const& dir, StringView name, FilePermissions perms) {
	return createDirectoryIn(dir, name, perms, _device);
}


kasofs::Result<INode>
HostFS::createSymlink(INode const& dir, StringView name, StringView target) {
	return createSymlinkIn(dir, name, target, _device);
}


kasofs::Result<void>
HostFS::link(INode const& dir, StringView name, INode const& target) {
	return linkIn(dir, name, target);
}


kasofs::Result<void>
HostFS::remove(INode const& dir, StringView name) {
	return removeIn(dir, name);
}


kasofs::Result<void>
HostFS::rename(INode const& fromDir, StringView from, INode const& toDir, StringView to, bool replaces) {
	return renameIn(fromDir, from, toDir, to, replaces);
}


kasofs::Result<std::unique_ptr<TreeTask>>
HostFS::prepare(TreeRequest const& request) {
	using Task = std::unique_ptr<TreeTask>;

	auto const hasOther = (request.kind == TreeRequest::Kind::Link || request.kind == TreeRequest::Kind::Rename);
	auto node = Descriptor{fcntl(fdOf(request.node), F_DUPFD_CLOEXEC, 0)};
	auto otherNode = Descriptor{hasOther ? fcntl(fdOf(request.otherNode), F_DUPFD_CLOEXEC, 0) : -1};
	if (!node || (hasOther && !otherNode)) {
		return makeErrno("HostFS::prepare");
	}

	return kasofs::Result<Task>{types::okTag,
								Task{std::make_unique<HostTask>(request, mv(node), mv(otherNode), _device)}};
}


kasofs::Result<HostFS::size_type>
HostFS::readSymlink(INode const& node, MutableMemoryView dest) {
	if (node.kind != NodeKind::Symlink) {
		return makeError(GenericError::INVAL, "readlink");
	}

	auto const length = readlinkat(fdOf(node), "", reinterpret_cast<char*>(dest.dataAddress()), dest.size());
	if (length < 0) {
		return makeErrno("readlink");
	}
	if (static_cast<size_type>(length) == dest.size()) {  // It may have been cut
		return makeError(GenericError::RANGE, "readlink");
	}

	return Ok(static_cast<size_type>(length));
}


kasofs::Result<void>
HostFS::setAttributes(INode const& node, INode const& wanted) {
	struct stat stats;
	if (fstat(fdOf(node), &stats) != 0) {
		return makeErrno("setAttributes");
	}

	auto const now = toNode(stats, fdOf(node));
	if (wanted.owner.uid != now.owner.uid || wanted.owner.gid != now.owner.gid || now.kind == NodeKind::Special) {
		return makeError(GenericError::PERM, "setAttributes");
	}

	if (wanted.permissions != now.permissions) {
		if (now.kind == NodeKind::Symlink) {
			return makeError(SystemErrors::OPNOTSUPP, "setAttributes: symbolic link");
		}

		// The special bits of a directory are kept. A file never keeps, nor gets, those that make it run as its owner.
		auto const special = S_ISDIR(stats.st_mode) ? (stats.st_mode & 07000) : 0;
		if (chmod(PathOf{fdOf(node)}.value, special | (wanted.permissions.value & 0777)) != 0) {
			return makeErrno("setAttributes: permissions");
		}
	}

	auto const isSameAccess = (wanted.atime == now.atime && wanted.atimeNsec == now.atimeNsec);
	auto const isSameChange = (wanted.mtime == now.mtime && wanted.mtimeNsec == now.mtimeNsec);
	if (isSameAccess && isSameChange) {
		return Ok();
	}

	timespec const times[2] = {
		{.tv_sec = wanted.atime,
		 .tv_nsec = isSameAccess ? UTIME_OMIT : static_cast<long>(wanted.atimeNsec)},  // NOLINT(runtime/int)
		{.tv_sec = wanted.mtime,
		 .tv_nsec = isSameChange ? UTIME_OMIT : static_cast<long>(wanted.mtimeNsec)},  // NOLINT(runtime/int)
	};
	auto const result = (now.kind == NodeKind::Symlink)
			? utimensat(fdOf(node), "", times, AT_EMPTY_PATH)
			: utimensat(AT_FDCWD, PathOf{fdOf(node)}.value, times, 0);
	if (result != 0) {
		return makeErrno("setAttributes: times");
	}

	return Ok();
}


kasofs::Result<void>
HostFS::readDirectory(INode const& dir, uint64 offset, EntryDetail detail, EntryVisitor const& visitor) {
	auto const position = toOffset(offset, "readDirectory");
	if (!position) {
		return Error{position.getError()};
	}

	auto file = Descriptor{::open(PathOf{fdOf(dir)}.value, O_RDONLY | O_DIRECTORY | O_CLOEXEC)};
	if (!file) {
		return makeErrno("readDirectory");
	}

	struct CloseDirectory {
		void operator() (DIR* directory) const noexcept { closedir(directory); }
	};
	auto const stream = std::unique_ptr<DIR, CloseDirectory>{fdopendir(file.fd)};
	if (!stream) {
		return makeErrno("readDirectory");
	}
	file.release();

	if (*position != 0) {
		seekdir(stream.get(), *position);
	}

	while (true) {
		errno = 0;
		auto const* const entry = readdir(stream.get());  // NOLINT(runtime/threadsafe_fn): the stream is not shared
		if (!entry) {
			break;
		}

		auto const name = StringView{entry->d_name};
		if (name.equals(".") || name.equals("..")) {
			continue;
		}

		auto const next = static_cast<uint64>(entry->d_off);
		// Something can be mounted on a directory, and then it is not shown
		if (detail == EntryDetail::Kind && entry->d_type != DT_DIR && entry->d_type != DT_UNKNOWN) {
			if (!visitor(name, toNode(*entry), next)) {
				return Ok();
			}
			continue;
		}

		struct stat stats;
		if (fstatat(dirfd(stream.get()), entry->d_name, &stats, AT_SYMLINK_NOFOLLOW) != 0) {
			if (errno == ENOENT) {  // Removed a moment ago
				continue;
			}
			return makeErrno("readDirectory: entry");
		}
		if (stats.st_dev != _device) {  // As for lookup
			continue;
		}

		if (!visitor(name, toNode(stats, -1), next)) {
			return Ok();
		}
	}

	if (errno != 0) {
		return makeErrno("readDirectory");
	}
	return Ok();
}


kasofs::Result<TreeFilesystem::Space>
HostFS::space(INode const& node) {
	struct statvfs stats;
	if (fstatvfs(fdOf(node), &stats) != 0) {
		return makeErrno("space");
	}

	return Ok(Space{
		.blockSize = stats.f_frsize,
		.blocks = stats.f_blocks,
		.freeBlocks = stats.f_bfree,
		.availableBlocks = stats.f_bavail,
		.files = stats.f_files,
		.freeFiles = stats.f_ffree,
	});
}


//----------------------------------------------------------------------------------------------------------------------
// Changes by others
//----------------------------------------------------------------------------------------------------------------------

#if defined(FAN_REPORT_DFID_NAME)

namespace {

constexpr uint64 NameEvents = FAN_CREATE | FAN_DELETE | FAN_MOVED_FROM | FAN_MOVED_TO;
constexpr uint64 ContentEvents = FAN_MODIFY | FAN_CLOSE_WRITE;  // When it is closed, writes through a mapping are done

uint64
eventsOf(INode const& node) noexcept {
	return FAN_ATTRIB | (node.kind == NodeKind::Directory ? NameEvents | FAN_ONDIR : ContentEvents);
}

/// The bytes of a handle that identify the file: its type, and what follows that. They are not copied.
std::string_view
keyOf(file_handle const& handle) noexcept {
	static_assert(offsetof(file_handle, f_handle) == offsetof(file_handle, handle_type) + sizeof(handle.handle_type));

	return {reinterpret_cast<char const*>(&handle) + offsetof(file_handle, handle_type),
			sizeof(handle.handle_type) + handle.handle_bytes};
}

/// The handle of a node's file.
struct NodeHandle {
	explicit NodeHandle(INode const& node) noexcept {
		auto* const handle = new (_space) file_handle;
		handle->handle_bytes = MAX_HANDLE_SZ;
		int mountId = 0;
		if (name_to_handle_at(fdOf(node), "", handle, &mountId, AT_EMPTY_PATH) == 0) {
			_key = keyOf(*handle);
		}
	}

	NodeHandle(NodeHandle const&) = delete;
	NodeHandle& operator= (NodeHandle const&) = delete;

	/// Empty if the file system has no handles.
	std::string_view key() const noexcept { return _key; }

private:
	alignas(file_handle) char	_space[sizeof(file_handle) + MAX_HANDLE_SZ];
	std::string_view			_key{};  //!< Of the bytes above
};

/// What an event is about: a file, and a directory with a name in it. The kernel sends either or both. These are views
/// into the event.
struct Subject {
	Subject(char const* start, fanotify_event_metadata const& event) noexcept {
		for (auto at = static_cast<size_t>(event.metadata_len); at + sizeof(fanotify_event_info_fid) <= event.event_len;) {
			auto const& info = *reinterpret_cast<fanotify_event_info_fid const*>(start + at);
			auto const& handle = *reinterpret_cast<file_handle const*>(info.handle);
			if (info.hdr.info_type == FAN_EVENT_INFO_TYPE_FID) {
				file = keyOf(handle);
			} else if (info.hdr.info_type == FAN_EVENT_INFO_TYPE_DFID_NAME) {
				directory = keyOf(handle);
				name = StringView{reinterpret_cast<char const*>(handle.f_handle + handle.handle_bytes)};
			}
			if (info.hdr.len == 0) {
				break;
			}
			at += info.hdr.len;
		}

		if (file.empty() && name.equals(".")) {  // The directory itself
			file = directory;
		}
	}

	std::string_view	file{};
	std::string_view	directory{};
	StringView			name{};
};

}  // anonymous namespace


kasofs::Result<void>
HostFS::watch(INode const& node) {
	if (!_watches) {
		auto queue = Descriptor{fanotify_init(FAN_CLASS_NOTIF | FAN_NONBLOCK | FAN_CLOEXEC |
											  FAN_REPORT_FID | FAN_REPORT_DFID_NAME, O_RDONLY | O_CLOEXEC)};
		if (!queue) {
			return makeErrno("watch: fanotify");
		}
		_watches = std::make_unique<Watches>(mv(queue));
	}

	auto const handle = NodeHandle{node};
	if (handle.key().empty()) {
		return makeErrno("watch: file handle");
	}

	// First, as events can come at once
	auto const known = _watches->fileIds.insert_or_assign(std::string{handle.key()}, node.fileId).first;
	if (fanotify_mark(_watches->events.fd, FAN_MARK_ADD, eventsOf(node), AT_FDCWD, PathOf{fdOf(node)}.value) != 0) {
		auto const reason = errno;
		_watches->fileIds.erase(known);
		errno = reason;
		return makeErrno("watch");
	}

	return Ok();
}


void
HostFS::unwatch(INode const& node) noexcept {
	if (_watches) {
		// This is how files are closed, so it has to work without memory
		auto const known = _watches->fileIds.find(NodeHandle{node}.key());
		if (known != _watches->fileIds.end()) {
			_watches->fileIds.erase(known);  // Events that wait in the queue are ignored from now on
		}
		fanotify_mark(_watches->events.fd, FAN_MARK_REMOVE, eventsOf(node), AT_FDCWD, PathOf{fdOf(node)}.value);
	}
}


void
HostFS::takeChanges(ChangeVisitor const& visitor) {
	if (!_watches) {
		return;
	}

	auto const report = [&](ChangeKind kind, std::string_view key, StringView name) {
		auto const known = _watches->fileIds.find(key);
		if (known != _watches->fileIds.end()) {
			visitor(kind, known->second, name);
		}
	};

	auto const self = getpid();
	while (true) {
		alignas(fanotify_event_metadata) char buffer[16 * 1024];
		auto size = ::read(_watches->events.fd, buffer, sizeof(buffer));
		if (size < 0 && errno == EINTR) {
			continue;
		}
		if (size <= 0) {
			if (size < 0 && errno != EAGAIN) {  // Nobody knows what was lost
				visitor(ChangeKind::Everything, 0, {});
			}
			return;
		}

		fanotify_event_metadata event;
		for (size_t at = 0; at + sizeof(event) <= static_cast<size_t>(size); at += event.event_len) {
			std::memcpy(&event, buffer + at, sizeof(event));  // It is aligned to 4 bytes only
			if ((event.mask & FAN_Q_OVERFLOW) != 0) {
				visitor(ChangeKind::Everything, 0, {});
				continue;
			}
			if (event.pid == self) {  // The VFS has reported it. For others the kernel says 0, without privileges
				continue;
			}

			auto const subject = Subject{buffer + at, event};
			if ((event.mask & NameEvents) != 0) {
				report(ChangeKind::Name, subject.directory, subject.name);
			}
			if ((event.mask & ContentEvents) != 0) {
				report(ChangeKind::Content, subject.file, {});
			} else if ((event.mask & FAN_ATTRIB) != 0) {
				report(ChangeKind::Attributes, subject.file, {});
			}
		}
	}
}

#else  // The headers are older than what the kernel needs to have for it

kasofs::Result<void>
HostFS::watch(INode const&) {
	return makeError(SystemErrors::OPNOTSUPP, "watch");
}

void
HostFS::unwatch(INode const&) noexcept {}

void
HostFS::takeChanges(ChangeVisitor const&) {}

#endif


int
HostFS::changesDescriptor() const noexcept {
	return _watches ? _watches->events.fd : -1;
}


kasofs::Result<INode>
HostFS::createNode(NodeType, User, FilePermissions) {
	return makeError(SystemErrors::OPNOTSUPP, "HostFS::createNode");
}


kasofs::Result<void>
HostFS::destroyNode(INode& node) {
	closeWith(_closer, fdOf(node), true);  // O_PATH descriptor: never writable
	return Ok();
}


kasofs::Result<HostFS::OpenFID>
HostFS::open(INode& node, Permissions op) {
	return openFile(node, op);
}


kasofs::Result<HostFS::size_type>
HostFS::read(OpenFID fid, INode&, size_type offset, MutableMemoryView dest) {
	return readFrom(static_cast<int>(fid), offset, dest);
}


kasofs::Result<HostFS::size_type>
HostFS::write(OpenFID fid, INode&, size_type offset, MemoryView src) {
	return writeTo(static_cast<int>(fid), offset, src);
}


kasofs::Result<std::shared_ptr<SharedContent>>
HostFS::share(OpenFID fid) {
	auto& content = _shared[fid];
	if (!content) {
		content = std::make_shared<HostContent>(static_cast<int>(fid), _closer);
	}

	return kasofs::Result<std::shared_ptr<SharedContent>>{types::okTag, content};
}


kasofs::Result<Optional<HostFS::size_type>>
HostFS::readAtOnce([[maybe_unused]] OpenFID fid, size_type offset, [[maybe_unused]] MutableMemoryView dest) {
	using Outcome = kasofs::Result<Optional<size_type>>;

	auto const position = toOffset(offset, "read");
	if (!position) {
		return Error{position.getError()};
	}

#if defined(__GLIBC__) && defined(RWF_NOWAIT)
	auto const fd = static_cast<int>(fid);
	auto const space = iovec{dest.dataAddress(), dest.size()};
	auto const count = preadv2(fd, &space, 1, *position, RWF_NOWAIT);
	if (count >= 0) {
		auto const size = static_cast<size_type>(count);
		struct stat stats;  // Less than asked for is either all there is, or all there is in memory
		if (size == dest.size() ||
			(fstat(fd, &stats) == 0 && *position + static_cast<off_t>(count) >= stats.st_size)) {
			return Outcome{types::okTag, Optional<size_type>{size}};
		}
	}
#endif

	return Outcome{types::okTag, Optional<size_type>{none}};  // Errors are for a read that waits to report
}


kasofs::Result<HostFS::size_type>
HostFS::seek(OpenFID, INode&, size_type offset, SeekDirection direction) {
	if (direction != SeekDirection::FromStart) {
		return makeError(GenericError::INVAL, "seek: only from the start");
	}

	return toOffset(offset, "seek").then([](off_t position) { return static_cast<size_type>(position); });
}


kasofs::Result<void>
HostFS::close(OpenFID fid, INode&) {
	auto const shared = _shared.find(fid);
	if (shared != _shared.end()) {
		auto const isOwner = (shared->second != nullptr);
		_shared.erase(shared);  // Closes the file, unless another thread still works on it
		if (isOwner) {
			return Ok();
		}
	}

	return closeWith(_closer, static_cast<int>(fid));
}


kasofs::Result<void>
HostFS::truncate(OpenFID fid, INode&, size_type size) {
	return truncateTo(static_cast<int>(fid), size);
}


kasofs::Result<void>
HostFS::sync(OpenFID fid, INode&) {
	return syncOf(static_cast<int>(fid));
}

/*
*  Copyright (C) Ivan Ryabov - All Rights Reserved
*
*  Unauthorized copying of this file, via any medium is strictly prohibited.
*  Proprietary and confidential.
*
*  Written by Ivan Ryabov <abbyssoul@gmail.com>
*/
#include "kasofs/file.hpp"
#include "kasofs/vfs.hpp"


#include <solace/posixErrorDomain.hpp>

#include <limits>


using namespace kasofs;
using namespace Solace;


File::~File() {
	close();
}


void
File::close() noexcept {
	auto* const vfs = exchange(_vfs, nullptr);
	if (!vfs) {  // Moved from
		return;
	}

	if (auto maybeNode = vfs->usedNode(_nodeId)) {
		auto node = *maybeNode;
		if (auto maybeFs = vfs->findFsOf(node)) {
			(*maybeFs)->close(_fid, node);  // Nothing is left to report a close error to
			vfs->storeNode(_nodeId, node);
		}
	}

	vfs->unpinNode(_nodeId);  // Destroys the node if it was unlinked while open
}


template <typename T, typename F>
kasofs::Result<T>
File::update(StringLiteral tag, F&& operation, bool storesNode) {
	if (!_vfs)
		return makeError(GenericError::NODEV, tag);

	auto maybeNode = _vfs->usedNode(_nodeId);
	if (!maybeNode) {
		return makeError(GenericError::BADF, tag);
	}

	auto node = *maybeNode;
	auto maybeFs = _vfs->findFsOf(node);
	if (!maybeFs) {
		return makeError(GenericError::NXIO, tag);
	}

	kasofs::Result<T> result = operation(**maybeFs, node);
	if (result && storesNode) {
		_vfs->storeNode(_nodeId, node);
	}

	return result;
}


kasofs::Result<INode>
File::stat() const noexcept {
	if (!_vfs)
		return makeError(GenericError::NODEV, "File::stat");

	auto maybeNode = _vfs->liveNode(_nodeId);
	if (!maybeNode) {
		return makeError(GenericError::BADF, "File::stat");
	}

	return kasofs::Result<INode>{types::okTag, *maybeNode};
}


kasofs::Result<File::size_type>
File::read(MutableMemoryView dest) {
	if (!_op.can(Permissions::READ) && !_op.can(Permissions::EXEC)) {
		return makeError(GenericError::BADF, "File::read: not open for reading");
	}

	return update<size_type>("File::read", [this, dest](Filesystem& fs, INode& node) {
		return fs.read(_fid, node, _readOffset, dest)
				.then([this](size_type bytesTransferred) {
					_readOffset += bytesTransferred;
					return bytesTransferred;
				});
	});
}


kasofs::Result<File::size_type>
File::write(MemoryView src) {
	if (!_op.can(Permissions::WRITE)) {
		return makeError(GenericError::BADF, "File::write: not open for writing");
	}

	auto written = update<size_type>("File::write", [this, src](Filesystem& fs, INode& node) {
		return fs.write(_fid, node, _writeOffset, src)
				.then([this, &node](size_type bytesTransferred) {
					_writeOffset += bytesTransferred;
					node.version += 1;  // Content changed
					return bytesTransferred;
				});
	});
	if (_vfs) {  // One that failed can have changed something too
		_vfs->changed(_nodeId, ChangeKind::Content);
	}

	return written;
}


kasofs::Result<void>
File::truncate(size_type size) {
	if (!_op.can(Permissions::WRITE)) {
		return makeError(GenericError::BADF, "File::truncate: not open for writing");
	}

	auto truncated = update<void>("File::truncate", [this, size](Filesystem& fs, INode& node) {
		return fs.truncate(_fid, node, size)
				.then([&node]() {
					node.version += 1;  // Content changed
				});
	});
	if (_vfs) {
		_vfs->changed(_nodeId, ChangeKind::Content);
	}

	return truncated;
}


kasofs::Result<void>
File::sync() {
	return update<void>("File::sync", [this](Filesystem& fs, INode& node) {
		return fs.sync(_fid, node);
	});
}


kasofs::Result<std::shared_ptr<SharedContent>>
File::share(Permissions op) {
	auto const isAllowed = op.can(Permissions::WRITE)
			? _op.can(Permissions::WRITE)
			: (_op.can(Permissions::READ) || _op.can(Permissions::EXEC));
	if (!isAllowed) {
		return makeError(GenericError::BADF, "File::share: not open for this");
	}

	return update<std::shared_ptr<SharedContent>>("File::share", [this](Filesystem& fs, INode&) {
		return fs.share(_fid);
	}, false);
}


kasofs::Result<Optional<File::size_type>>
File::readAtOnce(size_type offset, MutableMemoryView dest) {
	if (!_op.can(Permissions::READ) && !_op.can(Permissions::EXEC)) {
		return makeError(GenericError::BADF, "File::readAtOnce: not open for reading");
	}

	return update<Optional<size_type>>("File::readAtOnce", [this, offset, dest](Filesystem& fs, INode&) {
		return fs.readAtOnce(_fid, offset, dest);
	}, false);
}


kasofs::Result<File::size_type>
File::seekFrom(size_type& cursor, size_type offset, Filesystem::SeekDirection direction, StringLiteral tag) {
	auto const base = (direction == Filesystem::SeekDirection::Relative) ? cursor : size_type{0};
	if (offset > std::numeric_limits<size_type>::max() - base) {
		return makeError(SystemErrors::Overflow, tag);
	}

	return update<size_type>(tag, [this, &cursor, position = base + offset](Filesystem& fs, INode& node) {
		return fs.seek(_fid, node, position, Filesystem::SeekDirection::FromStart)
				.then([&cursor](size_type pos) {
					cursor = pos;
					return pos;
				});
	});
}


kasofs::Result<File::size_type>
File::seekRead(size_type offset, Filesystem::SeekDirection direction) {
	return seekFrom(_readOffset, offset, direction, "File::seekRead");
}


kasofs::Result<File::size_type>
File::seekWrite(size_type offset, Filesystem::SeekDirection direction) {
	return seekFrom(_writeOffset, offset, direction, "File::seekWrite");
}

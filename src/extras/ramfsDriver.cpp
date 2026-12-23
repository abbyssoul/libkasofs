/*
*  Copyright (C) Ivan Ryabov - All Rights Reserved
*
*  Unauthorized copying of this file, via any medium is strictly prohibited.
*  Proprietary and confidential.
*
*  Written by Ivan Ryabov <abbyssoul@gmail.com>
*/
#include "kasofs/extras/ramfsDriver.hpp"

#include <solace/posixErrorDomain.hpp>

#include <ctime>  // std::time
#include <new>  // std::bad_alloc
#include <stdexcept>  // std::length_error


using namespace kasofs;
using namespace Solace;


uint32 nodeEpochTime() noexcept {
	return static_cast<uint32>(std::time(nullptr));
}


kasofs::Result<INode>
RamFS::createNode(NodeType type, User owner, FilePermissions perms) {
	if (kNodeType != type) {
		return makeError(GenericError::NXIO, "RamFs::createNode");
	}

	INode node{type, owner, perms};
	node.dataSize = 0;
	node.vfsData = nextId();
	node.atime = nodeEpochTime();
	node.mtime = nodeEpochTime();
	_dataStore.emplace(node.vfsData, ByteBuffer{});

	return mv(node);
}


kasofs::Result<void>
RamFS::destroyNode(INode& node) {
	if (!isRamNode(node)) {
		return makeError(GenericError::NXIO, "RamFs::destroyNode");
	}

	auto const it = _dataStore.find(node.vfsData);
	if (it != _dataStore.end()) {
		_totalSize -= it->second.size();
		_dataStore.erase(it);
	}

	return Ok();
}


kasofs::Result<Filesystem::OpenFID>
RamFS::open(INode& node, Permissions) {
	if (!isRamNode(node)) {
		return makeError(GenericError::NXIO, "RamFs::open");
	}

	node.atime = nodeEpochTime();
	return Ok<OpenFID>(0);
}


kasofs::Result<RamFS::size_type>
RamFS::read(OpenFID, INode& node, size_type offset, MutableMemoryView dest) {
	if (!isRamNode(node)) {
		return makeError(GenericError::NXIO, "RamFs::read");
	}

	auto const id = node.vfsData;
	auto it = _dataStore.find(id);
	if (it == _dataStore.end())
		return makeError(GenericError::BADF, "RamFS::read");

	auto& buffer = it->second;
	if (offset >= buffer.size())
		return Ok(size_type{0});

	auto data = wrapMemory(buffer.data() + offset, buffer.size() - offset).slice(0, dest.size());
	auto isOk = dest.write(data);
	if (!isOk) {
		return isOk.moveError();
	}

	return Ok(data.size());
}


kasofs::Result<void>
RamFS::resize(ByteBuffer& buffer, size_type newSize, StringLiteral tag) {
	auto const oldSize = size_type{buffer.size()};
	if (newSize > oldSize) {
		if (newSize > _limits.maxFileSize) {
			return makeError(GenericError::FBIG, tag);
		}
		if (_totalSize > _limits.maxTotalSize || newSize - oldSize > _limits.maxTotalSize - _totalSize) {
			return makeError(GenericError::NOSPC, tag);
		}
	}

	try {
		buffer.resize(static_cast<ByteBuffer::size_type>(newSize));  // New bytes, if any, are zeros
	} catch (std::bad_alloc const&) {
		return makeError(GenericError::NOMEM, tag);
	} catch (std::length_error const&) {
		return makeError(GenericError::FBIG, tag);
	}

	_totalSize = _totalSize - oldSize + newSize;
	if (buffer.capacity() / 2 > buffer.size()) {  // Or memory use could stay at the peak size of every file
		buffer.shrink_to_fit();
	}

	return Ok();
}


kasofs::Result<Filesystem::size_type>
RamFS::write(OpenFID, INode& node, size_type offset, MemoryView src) {
	if (!isRamNode(node)) {
		return makeError(GenericError::NXIO, "RamFs::write");
	}

	auto const id = node.vfsData;
	auto it = _dataStore.find(id);
	if (it == _dataStore.end())
		return makeError(GenericError::BADF, "RamFs::write");

	auto& buffer = it->second;
	if (src.empty())
		return Ok(size_type{0});

	if (offset > _limits.maxFileSize || src.size() > _limits.maxFileSize - offset)  // Before the sum can wrap around
		return makeError(GenericError::FBIG, "RamFs::write");

	auto const newSize = offset + src.size();
	if (buffer.size() < newSize) {
		auto resized = resize(buffer, newSize, "RamFs::write");
		if (!resized)
			return resized.moveError();
	}
	auto writeResult = wrapMemory(buffer.data(), buffer.size())
			.slice(offset, buffer.size())
			.write(src);

	if (!writeResult)
		return writeResult.moveError();

	node.dataSize = buffer.size();
	node.mtime = nodeEpochTime();

	return Ok(src.size());
}


kasofs::Result<RamFS::size_type>
RamFS::seek(OpenFID, INode& node, size_type offset, SeekDirection direction) {
	if (!isRamNode(node)) {
		return makeError(GenericError::NXIO, "RamFs::seek");
	}

	if (direction != SeekDirection::FromStart) {  // Positions are kept by files, not here
		return makeError(GenericError::INVAL, "RamFs::seek");
	}

	return Ok(offset);
}


kasofs::Result<void>
RamFS::close(OpenFID, INode& node) {
	if (!isRamNode(node)) {
		return makeError(GenericError::NXIO, "RamFs::close");
	}

	return Ok();
}


kasofs::Result<void>
RamFS::truncate(OpenFID, INode& node, size_type size) {
	if (!isRamNode(node)) {
		return makeError(GenericError::NXIO, "RamFs::truncate");
	}

	auto it = _dataStore.find(node.vfsData);
	if (it == _dataStore.end())
		return makeError(GenericError::BADF, "RamFs::truncate");

	auto resized = resize(it->second, size, "RamFs::truncate");
	if (!resized)
		return resized.moveError();

	node.dataSize = size;
	node.mtime = nodeEpochTime();

	return Ok();
}

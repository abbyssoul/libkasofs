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

#include <algorithm>  // std::copy_n, std::min
#include <ctime>  // std::time
#include <new>  // std::bad_alloc
#include <stdexcept>  // std::length_error


using namespace kasofs;
using namespace Solace;


namespace {

uint32 nodeEpochTime() noexcept {
	return static_cast<uint32>(std::time(nullptr));
}

}  // namespace


kasofs::Result<INode>
RamFS::createNode(NodeType type, User owner, FilePermissions perms) {
	if (kNodeType != type) {
		return makeError(GenericError::NXIO, "RamFs::createNode");
	}

	auto const now = nodeEpochTime();
	INode node{type, owner, perms};
	node.dataSize = 0;
	node.vfsData = nextId();
	node.atime = now;
	node.mtime = now;
	_dataStore.emplace(node.vfsData, Content{});

	return mv(node);
}


kasofs::Result<void>
RamFS::destroyNode(INode& node) {
	if (!isRamNode(node)) {
		return makeError(GenericError::NXIO, "RamFs::destroyNode");
	}

	auto const it = _dataStore.find(node.vfsData);
	if (it != _dataStore.end()) {
		_totalSize -= it->second.size;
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

	auto const& content = it->second;
	if (offset >= content.size)
		return Ok(size_type{0});

	auto const count = std::min<size_type>(dest.size(), content.size - offset);
	for (size_type done = 0; done < count;) {
		auto const& block = content.blocks[(offset + done) / BlockSize];
		auto const start = (offset + done) % BlockSize;
		auto const size = std::min(BlockSize - start, count - done);
		auto const stored = std::min(size, block.size() - std::min<size_type>(block.size(), start));

		auto const data = block.begin() + static_cast<std::ptrdiff_t>(std::min<size_type>(start, block.size()));
		auto const part = std::copy_n(data, stored, dest.begin() + done);
		std::fill_n(part, size - stored, byte{0});
		done += size;
	}

	return Ok(count);
}


kasofs::Result<void>
RamFS::resize(Content& content, size_type newSize, StringLiteral tag) {
	auto const oldSize = content.size;
	if (newSize > oldSize) {
		if (newSize > _limits.maxFileSize) {
			return makeError(GenericError::FBIG, tag);
		}
		if (_totalSize > _limits.maxTotalSize || newSize - oldSize > _limits.maxTotalSize - _totalSize) {
			return makeError(GenericError::NOSPC, tag);
		}
	}

	auto& blocks = content.blocks;
	try {
		blocks.resize(newSize / BlockSize + (newSize % BlockSize != 0 ? 1 : 0));
	} catch (std::bad_alloc const&) {
		return makeError(GenericError::NOMEM, tag);
	} catch (std::length_error const&) {
		return makeError(GenericError::FBIG, tag);
	}

	if (newSize < oldSize) {  // Or memory use could stay at the peak size of every file
		auto const rest = newSize % BlockSize;
		if (rest != 0 && blocks.back().size() > rest) {
			blocks.back().resize(rest);
			blocks.back().shrink_to_fit();
		}
		if (blocks.capacity() / 2 > blocks.size()) {
			blocks.shrink_to_fit();
		}
	}

	content.size = newSize;
	_totalSize = _totalSize - oldSize + newSize;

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

	auto& content = it->second;
	if (src.empty())
		return Ok(size_type{0});

	if (offset > _limits.maxFileSize || src.size() > _limits.maxFileSize - offset)  // Before the sum can wrap around
		return makeError(GenericError::FBIG, "RamFs::write");

	auto const oldSize = content.size;
	auto const newSize = offset + src.size();
	if (oldSize < newSize) {
		auto resized = resize(content, newSize, "RamFs::write");
		if (!resized)
			return resized.moveError();
	}

	// First get all the memory, and then change data: that can not fail
	try {
		for (auto at = offset - offset % BlockSize; at < newSize; at += BlockSize) {
			auto& block = content.blocks[at / BlockSize];
			auto const needed = std::min(BlockSize, newSize - at);
			if (block.capacity() < needed) {
				block.reserve(std::min<size_type>(BlockSize, std::max<size_type>(needed, 2 * block.capacity())));
			}
		}
	} catch (std::bad_alloc const&) {
		if (oldSize < newSize) {
			resize(content, oldSize, "RamFs::write");
		}
		return makeError(GenericError::NOMEM, "RamFs::write");
	}

	for (size_type done = 0; done < src.size();) {
		auto& block = content.blocks[(offset + done) / BlockSize];
		auto const start = (offset + done) % BlockSize;
		auto const size = std::min<size_type>(BlockSize - start, src.size() - done);
		auto const part = src.slice(done, done + size);
		if (block.size() < start) {
			block.resize(start);  // A gap
		}

		auto const replaced = std::min<size_type>(size, block.size() - start);
		std::copy_n(part.begin(), replaced, block.begin() + static_cast<std::ptrdiff_t>(start));
		block.insert(block.end(), part.begin() + replaced, part.end());
		done += size;
	}

	node.dataSize = content.size;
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

/*
*  Copyright (C) Ivan Ryabov - All Rights Reserved
*
*  Unauthorized copying of this file, via any medium is strictly prohibited.
*  Proprietary and confidential.
*
*  Written by Ivan Ryabov <abbyssoul@gmail.com>
*/
/*******************************************************************************
 * KasoFS: Virtual filesystem
 *	@file		extras/ramfsDriver.hpp
 ******************************************************************************/
#pragma once
#ifndef KASOFS_RAMFS_DRIVER_HPP
#define KASOFS_RAMFS_DRIVER_HPP

#include "kasofs/fs.hpp"

#include <solace/memoryView.hpp>

#include <unordered_map>
#include <vector>


namespace kasofs {

/**
 * An example Virtual FS driver that exposes RAM as a filesystem.
 *
 * The size of the data it keeps is limited. Growing a file over a limit fails, and leaves the file as it was: with FBIG
 * if the file would be too large, and NOSPC if all files together would be. The limits count bytes of files. The memory
 * allocated for them can be up to twice that, as a file that grows is given room to grow further.
 *
 * Data is kept in blocks, so a file can grow without copying what it has.
 *
 * A file can be written past its end: the gap reads as zeros, and counts as data. It takes no memory until it is
 * written.
 */
struct RamFS final : public kasofs::Filesystem {

	static constexpr VfsNodeType kNodeType{3213};

	/// How much data to keep, in bytes.
	struct Limits {
		size_type	maxFileSize;  //!< Size of a file.
		size_type	maxTotalSize;  //!< Size of all files together.
	};

	explicit RamFS(Limits limits) noexcept
		: _limits{limits}
	{}

	/// @param capacity Size of all files together. One file can use all of it.
	explicit RamFS(size_type capacity) noexcept
		: RamFS{Limits{capacity, capacity}}
	{}

	/// Size of all files together, in bytes.
	size_type totalSize() const noexcept { return _totalSize; }

	// Filesystem interface
	FilePermissions defaultFilePermissions(NodeType) const noexcept override { return { 0644 }; }

	kasofs::Result<kasofs::INode>
	createNode(NodeType type, kasofs::User owner, kasofs::FilePermissions perms) override;

	kasofs::Result<void> destroyNode(kasofs::INode& node) override;

	kasofs::Result<OpenFID>
	open(kasofs::INode&, kasofs::Permissions) override;

	kasofs::Result<size_type>
	read(OpenFID streamId, kasofs::INode& node, size_type offset, Solace::MutableMemoryView dest) override;


	kasofs::Result<size_type>
	write(OpenFID streamId, kasofs::INode& node, size_type offset, Solace::MemoryView src) override;

	kasofs::Result<size_type>
	seek(OpenFID streamId, kasofs::INode& node, size_type offset, SeekDirection direction) override;


	kasofs::Result<void>
	close(OpenFID streamId, kasofs::INode& node) override;

	kasofs::Result<void>
	truncate(OpenFID streamId, kasofs::INode& node, size_type size) override;

	/// Data is kept in memory only: there is nothing to make durable.
	kasofs::Result<void>
	sync(OpenFID, kasofs::INode&) override { return Solace::Ok(); }

	static bool isRamNode(INode const& node) noexcept {
		return (kNodeType == node.nodeTypeId);
	}

protected:
	using DataId = INode::VfsData;
	static constexpr size_type BlockSize = 64 * 1024;

	struct Content {
		/// Each has the beginning of its BlockSize bytes of the file. What a block does not have reads as zeros.
		std::vector<std::vector<Solace::byte>>	blocks{};
		size_type								size{0};
	};

	DataId nextId() noexcept { return _idBase++; }

private:
	/// Change the size of a file's data within the limits. On error nothing is changed.
	kasofs::Result<void>
	resize(Content& content, size_type newSize, Solace::StringLiteral tag);

	Limits									_limits;
	size_type								_totalSize{0};
	DataId									_idBase{0};
	std::unordered_map<DataId, Content>		_dataStore;
};


}  // namespace kasofs
#endif  // KASOFS_RAMFS_DRIVER_HPP

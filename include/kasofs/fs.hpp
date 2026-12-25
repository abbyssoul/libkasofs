/*
*  Copyright (C) Ivan Ryabov - All Rights Reserved
*
*  Unauthorized copying of this file, via any medium is strictly prohibited.
*  Proprietary and confidential.
*
*  Written by Ivan Ryabov <abbyssoul@gmail.com>
*/
/*******************************************************************************
 * KasoFS: Virtual filesystem driver
 *	@file		filesystem.hpp
 ******************************************************************************/
#pragma once
#ifndef KASOFS_FS_HPP
#define KASOFS_FS_HPP

#include "vinode.hpp"

#include <solace/result.hpp>
#include <solace/error.hpp>
#include <solace/mutableMemoryView.hpp>
#include <solace/optional.hpp>

#include <memory>  // std::shared_ptr


namespace kasofs {

/// Alias for the error type used throughout the library
using Error = Solace::Error;

template<typename T>
using Result = Solace::Result<T, Error>;

/**
 * Content of an open file apart from the VFS, for I/O that may take long: unlike everything else of the VFS, it can be
 * used from any thread, and by several at once. It stays open until it is destroyed, whatever happens to the file it was
 * taken from, the driver or the VFS, so it must not refer to any of them.
 * Offsets, sizes and errors are as for the functions of Filesystem with the same names.
 */
struct SharedContent {
	using size_type = Solace::MemoryView::size_type;

	virtual ~SharedContent();

	virtual auto read(size_type offset, Solace::MutableMemoryView dest) -> Result<size_type> = 0;
	virtual auto write(size_type offset, Solace::MemoryView src) -> Result<size_type> = 0;
	virtual auto sync() -> Result<void> = 0;

	/**
	 * Put data into a pipe without copying it, to send it on with splice(2). For a driver whose data is in files of the
	 * host: others, and hosts without splice, keep the default.
	 * What is in the pipe stays as long as it is when the file is truncated later. It is not a snapshot: its bytes can
	 * still change when the file is written to.
	 * @param offset Where to begin to read.
	 * @param count Number of bytes wanted.
	 * @param pipe Descriptor of the end of a pipe that is written to. This does not wait for space in it.
	 * @return Number of bytes put into the pipe, or none if that is not supported, and then the pipe is as it was. Fewer
	 * than wanted means the end of the data or a full pipe: a read of the rest tells which.
	 */
	virtual auto splice(size_type offset, size_type count, int pipe) -> Result<Solace::Optional<size_type>>;

	/**
	 * Descriptor of the file of the host that has the data, at the same offsets, for those who hand operations to the
	 * kernel themselves, as with io_uring. It is valid as long as this object is. By default -1: there is none.
	 */
	virtual int descriptor() const noexcept { return -1; }
};


/**
 * A interface of a file system driver that implements IO operations..
 */
struct Filesystem {
	using size_type = Solace::MemoryView::size_type;
	using NodeType = VfsNodeType;
	using OpenFID = Solace::uint32;

	enum class SeekDirection {
		FromStart,
		Relative
	};

	virtual ~Filesystem();

	/// This driver as one that keeps directories, or nullptr if it only keeps the content of files.
	virtual struct TreeFilesystem* asTree() noexcept { return nullptr; }

	virtual FilePermissions defaultFilePermissions(NodeType type) const noexcept = 0;

	virtual auto createNode(NodeType type, User owner, FilePermissions perms) -> Result<INode> = 0;
	virtual auto destroyNode(INode& node) -> Result<void> = 0;

	virtual auto open(INode& node, Permissions op) -> Result<OpenFID> = 0;

	/**
	 * Read data at an offset.
	 * @return Number of bytes read: 0 at the end of the data or past it.
	 */
	virtual auto read(OpenFID fid, INode& node, size_type off, Solace::MutableMemoryView dest) -> Result<size_type> = 0;

	/**
	 * Write data at an offset. A driver that lets data be written past its end fills the gap with zeros.
	 * @return Number of bytes written.
	 */
	virtual auto write(OpenFID fid, INode& node, size_type offset, Solace::MemoryView src) -> Result<size_type> = 0;

	/**
	 * Check a position before a file moves to it. Drivers do not keep positions: reads and writes are given theirs.
	 * @param offset The new position.
	 * @param direction FromStart: File works out relative positions itself, as only it knows its own.
	 * @return The position to use.
	 */
	virtual auto seek(OpenFID fid, INode& node, size_type offset, SeekDirection direction) -> Result<size_type> = 0;

	virtual auto close(OpenFID fid, INode& node) -> Result<void> = 0;

	/**
	 * Change the size of a node's data: drop the data past the new size, or extend it with zeros.
	 * Drivers that can not resize data keep this default, which fails.
	 */
	virtual auto truncate(OpenFID fid, INode& node, size_type size) -> Result<void>;

	/**
	 * Make the data written to a node durable, as fsync(2) does: succeed only once it is.
	 * A driver that does not make this promise keeps the default, which fails with OPNOTSUPP. A driver whose data
	 * has no durable copy, such as RamFS, has nothing to do and succeeds.
	 */
	virtual auto sync(OpenFID fid, INode& node) -> Result<void>;

	/**
	 * Get the content of an open file for use by other threads.
	 * @return The content, or a null pointer, as by default, if the driver does not support that. A driver that does
	 * not wait for anything, such as RamFS, has no need to.
	 */
	virtual auto share(OpenFID fid) -> Result<std::shared_ptr<SharedContent>>;

	/**
	 * Read data at an offset only if that needs no waiting, for a driver that supports share.
	 * @return As for read, or none if it would have to wait. Then the space given can have been written to.
	 */
	virtual auto readAtOnce(OpenFID fid, size_type offset, Solace::MutableMemoryView dest)
		-> Result<Solace::Optional<size_type>>;
};


}  // namespace kasofs
#endif  // KASOFS_FS_HPP

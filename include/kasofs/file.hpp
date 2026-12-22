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
#ifndef KASOFS_FILE_HPP
#define KASOFS_FILE_HPP

#include "fs.hpp"


namespace kasofs {

/**
 * A file-like object.
 */
struct File {
	using size_type = Filesystem::size_type;

	~File();

	/// Constructed by Vfs::open, which pins the node: the file keeps it alive until closed.
	constexpr File(struct Vfs* fs, INode::Id nodeId, Filesystem::OpenFID openId, Permissions op) noexcept
		: _vfs{fs}
		, _fid{openId}
		, _nodeId{nodeId}
		, _op{op}
	{}

	File(File const&) = delete;
	File& operator= (File const&) = delete;

	constexpr File(File&& rhs) noexcept
		: _vfs{Solace::exchange(rhs._vfs, nullptr)}
		, _fid{rhs._fid}
		, _nodeId{rhs._nodeId}
		, _op{rhs._op}
		, _readOffset{rhs._readOffset}
		, _writeOffset{rhs._writeOffset}
	{}

	File& operator= (File&& rhs) noexcept {
		return swap(rhs);
	}

	File& swap(File& rhs) noexcept {
		using std::swap;
		swap(_vfs, rhs._vfs);
		swap(_fid, rhs._fid);
		swap(_nodeId, rhs._nodeId);
		swap(_op, rhs._op);

		swap(_readOffset, rhs._readOffset);
		swap(_writeOffset, rhs._writeOffset);

		return *this;
	}


	Result<size_type>
	seekRead(size_type offset, Filesystem::SeekDirection direction);

	Result<size_type>
	seekWrite(size_type offset, Filesystem::SeekDirection direction);

	/// Read from the read offset. The file must be open for reading (or executing).
	Result<size_type>
	read(Solace::MutableMemoryView dest);

	/// Write at the write offset. The file must be open for writing.
	Result<size_type>
	write(Solace::MemoryView src);

	/// Resize the file's data. The file must be open for writing, and its driver must support resizing.
	Result<void>
	truncate(size_type size);

	/// Make the data written durable. Fails if the file's driver does not support it, @see Filesystem::sync.
	Result<void>
	sync();

	/// Current state of the file's node. Changes made through other files or the VFS are seen.
	Result<INode> stat() const noexcept;

	/// Nodes are updated as each operation completes: there is nothing to flush.
	void flush() noexcept {}

	Result<INode::size_type> size() const noexcept {
		return stat().then([](INode const& node) { return node.dataSize; });
	}

private:
	/// Run an operation on the current node and the driver that serves it, then store the node it updated.
	template <typename T, typename F>
	Result<T> update(Solace::StringLiteral tag, F&& operation);

	struct Vfs*				_vfs;
	Filesystem::OpenFID		_fid;
	INode::Id				_nodeId;
	Permissions				_op;

	size_type				_readOffset{0};
	size_type				_writeOffset{0};
};


inline void
swap(File& lhs, File& rhs) noexcept {
	lhs.swap(rhs);
}

}  // namespace kasofs
#endif  // KASOFS_FILE_HPP

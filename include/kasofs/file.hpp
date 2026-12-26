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
		if (this != &rhs) {
			close();
			_vfs = Solace::exchange(rhs._vfs, nullptr);
			_fid = rhs._fid;
			_nodeId = rhs._nodeId;
			_op = rhs._op;
			_readOffset = rhs._readOffset;
			_writeOffset = rhs._writeOffset;
		}
		return *this;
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


	/**
	 * Move the read offset. It is separate from the write offset.
	 * @param offset Distance to move forward. There is no way to express a move back: seek from the start instead.
	 * @param direction Where to move from: the start of the file, or the current read offset.
	 * @return The new read offset, or an error, such as Overflow, that leaves it as it was.
	 * @note An offset past the end of the file is valid, and offsets stay when the file is truncated. What a read or a
	 * write does there is up to the driver, @see Filesystem.
	 */
	Result<size_type>
	seekRead(size_type offset, Filesystem::SeekDirection direction);

	/// Move the write offset, @see seekRead.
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

	/**
	 * Get the content for I/O on other threads, @see SharedContent. The offsets of this file do not apply to it.
	 * @param op What it is needed for: the file must be open for that.
	 * @return The content, or a null pointer if the file's driver does not support that.
	 */
	Result<std::shared_ptr<SharedContent>>
	share(Permissions op);

	/// Read at an offset if that needs no waiting, or return none. The read offset stays as it is.
	Result<Solace::Optional<size_type>>
	readAtOnce(size_type offset, Solace::MutableMemoryView dest);

	/// Current state of the file's node. Changes made through other files or the VFS are seen.
	Result<INode> stat() const noexcept;

	constexpr INode::Id nodeId() const noexcept { return _nodeId; }

	/// What the file is open for.
	constexpr Permissions mode() const noexcept { return _op; }

	/// Nodes are updated as each operation completes: there is nothing to flush.
	void flush() noexcept {}

	Result<INode::size_type> size() const noexcept {
		return stat().then([](INode const& node) { return node.dataSize; });
	}

private:
	void close() noexcept;

	/// Run an operation on the current node and the driver that serves it, optionally storing updates to the node.
	template <typename T, typename F>
	Result<T> update(Solace::StringLiteral tag, F&& operation, bool storesNode = true);

	/// Move one of the offsets.
	Result<size_type>
	seekFrom(size_type& cursor, size_type offset, Filesystem::SeekDirection direction, Solace::StringLiteral tag);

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

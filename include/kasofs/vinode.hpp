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
 *	@file		vinode.hpp
 ******************************************************************************/
#pragma once
#ifndef KASOFS_VINODE_HPP
#define KASOFS_VINODE_HPP

#include "permissions.hpp"

#include <solace/utils.hpp>  // mv


namespace kasofs {

using VfsId = Solace::uint32;
using VfsNodeType = Solace::uint32;

/// What a node is, whichever driver it belongs to.
enum class NodeKind : Solace::byte {
	File,
	Directory,
	Symlink,  //!< Symbolic link. The VFS never follows it
	Special,  //!< Something else, such as a device. It can not be opened
};


/**
 * Node of a virtual file system
 */
struct INode {

	using size_type = Solace::uint64;
	using VfsData = Solace::uint64;

	struct Id {
		Solace::uint32 index;
		Solace::uint32 gen;

		constexpr Id(Solace::uint32 i, Solace::uint32 g) noexcept
			: index{i}
			, gen{g}
		{}

		constexpr Id(INode::Id const& rhs) noexcept
			: index{rhs.index}
			, gen{rhs.gen}
		{}


		Id& operator= (INode::Id const& rhs) noexcept {
			index = rhs.index;
			gen = rhs.gen;

			return *this;
		}
	};


	VfsId				fsTypeId;			//!< Id of the vfs type of the node.
	VfsNodeType			nodeTypeId;			//!< FS specific type of the node.
	NodeKind			kind{NodeKind::File};

    User                owner;              //!< Owner of the node
    FilePermissions     permissions;        //!< Permissions and flags

    Solace::uint32      atime{0};           //!< last read time
    Solace::uint32      mtime{0};           //!< last write time
	Solace::uint32      atimeNsec{0};       //!< Nanoseconds of the last read time
	Solace::uint32      mtimeNsec{0};       //!< Nanoseconds of the last write time

	Solace::uint32      nLinks{0};			//!< Number of links to this node from other nodes / direcotries

	Solace::uint32      version{0};         //!< Version of the node
	VfsData				vfsData{0};			//!< Data storage used by vfs.
	size_type			dataSize{0};		//!< Size of the data stored by vfs

	/// Identity of the file, which its driver keeps longer than the VFS has a node for it. 0 if the node is the file.
	Solace::uint64		fileId{0};

public:

	constexpr INode(VfsNodeType minor, User user, FilePermissions perms) noexcept
		: fsTypeId{0}
		, nodeTypeId{minor}
		, owner{Solace::mv(user)}
		, permissions{Solace::mv(perms)}
	{
	}


	INode& swap(INode& rhs) noexcept {
		using std::swap;

		swap(fsTypeId, rhs.fsTypeId);
		swap(nodeTypeId, rhs.nodeTypeId);
		swap(kind, rhs.kind);

		swap(owner, rhs.owner);
		swap(permissions, rhs.permissions);

		swap(version, rhs.version);

		swap(atime, rhs.atime);
		swap(mtime, rhs.mtime);
		swap(atimeNsec, rhs.atimeNsec);
		swap(mtimeNsec, rhs.mtimeNsec);

		swap(vfsData, rhs.vfsData);
		swap(dataSize, rhs.dataSize);
		swap(fileId, rhs.fileId);

		return *this;
	}

	/// Test if a given user can perform operation
	constexpr bool userCan(User user, Permissions action) const noexcept {
		return canUserPerformAction(owner, permissions, user, action);
	}

};


inline bool
operator== (INode::Id const& lhs, INode::Id const& rhs) noexcept {
	return (lhs.index == rhs.index) && (lhs.gen == rhs.gen);
}

inline
void swap(INode& lhs, INode& rhs) noexcept {
	lhs.swap(rhs);
}

}  // namespace kasofs
#endif  // KASOFS_VINODE_HPP

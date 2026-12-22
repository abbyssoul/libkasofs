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
 *	@file		vfs.hpp
 ******************************************************************************/
#pragma once
#ifndef KASOFS_VFS_HPP
#define KASOFS_VFS_HPP

#include "vinode.hpp"
#include "fs.hpp"
#include "directoryDriver.hpp"
#include "file.hpp"


#include <solace/result.hpp>
#include <solace/error.hpp>
#include <solace/posixErrorDomain.hpp>
#include <solace/path.hpp>
#include <solace/utils.hpp>  // mv, fwd

#include <memory>  // std::unique_ptr
#include <vector>
#include <unordered_map>


namespace kasofs {


/**
 * Virtual file system.
 * File system - is a graph with named edges. Each node in the graph is either a file or a directory.
 * Files are leafs of the graph. Directories - are regular vertices.
 *
 * Virtual file system allows creation of user defined graphs just like real file system. By default nodes
 * do not persist as the graph is created entirely in memory.
 *
 * Much like moder file systems - VFS allows mouning of other VFSs at a given location in the graph. That is
 * sub graph can be 'served' by a different file system.
 *
 * VFS also features simple ownerhip and permission model based on Unix uid & gid along with file access permissions.
 * Methods that take a User check that user's permissions. The others check none: they are for trusted callers, such as a
 * server that has checked a request itself, @see updateNode, lookup, entryOf, entryByLink, nodeById, findFs.
 *
 * The tree: a directory has one link, from its parent, so that '..' has one meaning and there are no cycles. Files can
 * have any number of links. A name can not be empty, "." or "..", nor have a '/' or a NUL in it.
 *
 * Lifetime: open files and enumerators refer to the VFS. It must outlive them, and must not be moved while there are any.
 * Threads: a VFS and its files are not synchronized.
 *
 * ```
 * /// VFS level opeartions
 * registerFileSystem
 * unregisterFileSystem
 * mount
 * unmount
 *
 * /// Universal operations on nodes of the graph
 * link
 * unlink
 * stat
 * walk / namei
 *
 * // File operations
 * createFile
 * openFile
 * read
 * write
 * close
 *
 * createDirectory
 * openDirectory
 * enumerateDirectory  // Equivalent of file's read
 * close
 * # Note: link is directory's write
 * ```
 *
 */
struct Vfs {
	static Solace::StringLiteral const kThisDir;
	static Solace::StringLiteral const kParentDir;

	using size_type = std::vector<INode>::size_type;

	/// Largest number of nodes a VFS can have: a node's index has 32 bits, and one value stands for "none".
	static constexpr Solace::uint32 MaxNodes = 0xFFFFFFFE;

	/// What rename does when a link with the new name exists.
	enum class RenameMode : Solace::byte {
		KeepExisting,  //!< Fail, and leave both links in place
		Replace,  //!< Replace the existing link, as rename(2) does
	};

	/**
	 * Descriptor of a mounted vfs
	 */
	struct Mount {
		constexpr Mount(VfsId fsId, INode::Id nodeId) noexcept
			: vfsIndex{fsId}
			, mountingPoint{nodeId}
		{}

		VfsId			vfsIndex;
		INode::Id		mountingPoint;
	};


public:

	Vfs(Vfs const&) = delete;
	Vfs& operator= (Vfs const&) = delete;

	/**
	 * Make a VFS with an empty root directory.
	 * @param rootOwner Owner of the root directory.
	 * @param rootPerms Permissions of the root directory.
	 * @param maxNodes Limit of the number of nodes, the root and unlinked files that are still open included. Making a
	 * node over the limit fails with NOSPC. It does not limit the number of links to a file.
	 */
	Vfs(
		User rootOwner,
		FilePermissions rootPerms = kDefaultDirectoryPermissions,
		size_type maxNodes = MaxNodes);

	Vfs(Vfs&&) = default;
	Vfs& operator= (Vfs&&) noexcept = default;

	/////////////////////////////////////////////////////////////
	/// Index management
	/////////////////////////////////////////////////////////////

	INode::Id rootId() const noexcept { return {0, 0}; }

	/**
	 * Get number of nodes in this VFS
	 * @return Number of nodes linked into the tree. An unlinked node that is still open is not counted.
	 */
	size_type size() const noexcept {
		return _nodeCount;
	}


	/**
	 * Find an inode by node Id. Equivalent to FS stat call
	 * @param id inode number.
	 * @return Optional INode if given inode was found, none otherwise.
	 */
	auto nodeById(INode::Id id) const noexcept -> Solace::Optional<INode>;

	auto nodeById(Result<INode::Id> const& maybeId) const noexcept {
		return maybeId
				? nodeById(*maybeId)
				: Solace::none;
	}

	Result<void>
	updateNode(INode::Id id, INode inode);


	/////////////////////////////////////////////////////////////
	/// VFS management
	/////////////////////////////////////////////////////////////

	/**
	 * Register a new type of FS
	 * @return Id of the registered vfs or an error.
	 */
	template<class Type, typename...Args>
	Result<VfsId> registerFilesystem(Args&& ...args) {
		auto fs = std::make_unique<Type>(Solace::fwd<Args>(args)...);

		const auto regId = _nextId;
		_vfs.emplace(regId, Solace::mv(fs));
		_nextId += 1;

		return Solace::Ok(regId);
	}

	/**
	 * Find previously registered FS driver
	 * @param vfs New virtual file system operations.
	 * @return Id of the registered vfs or an error.
	 */
	Solace::Optional<Filesystem*>
	findFs(VfsId id) const noexcept;

	/**
	 * Un-Register previously registered vFS. The driver is destroyed.
	 * @param fsId Id of the previously registered vfs
	 * @return Void or an error: BUSY while the driver has nodes, including those of unlinked files that are still open,
	 * PERM for the built-in directory driver, and BADF if there is no such driver.
	 */
	Result<void>
	unregisterFileSystem(VfsId fsId);

	/**
	 * Mount registered vfs to a given mount point.
	 * @param user User credentials to perform the operation as.
	 * @param mountingPoint INode where the vfs should be mounted.
	 * @param fsId Id of the previously registered vfs.
	 * @return Void or an error.
	 */
// Result<void>
// mount(User user, INode::Id mountingPoint, VfsId fsId);

	/**
	 * Unmount vfs from the given mounting point.
	 * @param user User credentials to perform the operation as.
	 * @param mountingPoint INode to unmount vfs from.
	 * @return Void or an error.
	 */
// Result<void>
// umount(User user, INode::Id mountingPoint);

	/////////////////////////////////////////////////////////////
	/// Graph node linking
	/////////////////////////////////////////////////////////////

	/**
	 * Create a named link from inode A to inode B
	 * @param user A user owner of the link. Note: this user must have write permission to the A inode where the link is added.
	 * @param name Name of the link. Directory entry name to identify inode B in A.
	 * @param from The index of the directory node to link to B
	 * @param to The index of the link target
	 * @return Result<void> on success or an error.
	 *
	 * @note User must have write permission to the A node in order to link it to B.
	 * @note The link created does not change ownership or access permissions of linked-to node.
	 *
	 * @note It is NOT an error to create multiple links to the same file B with different names. A directory can have
	 * only one link: another one fails with PERM.
	 */
	Result<void>
	link(User user, Solace::StringView name, INode::Id from, INode::Id to);

	/**
	 * Unlink given name from the given node
	 * @param user Credentials of the user performing the operation. Note: User must have write permission to the from node.
	 * @param from Directory NodeID to remove a link from.
	 * @param name Name of the link to remove.
	 * @return Void or error.
	 *
	 * @note User must have write permission to the node to unlink name from it.
	 */
	Result<void>
	unlink(User user, INode::Id from, Solace::StringView name);

	/**
	 * Rename a link in a directory. The node it points to is not changed, so a non-empty directory can be renamed.
	 * @param user Credentials of the user performing the operation. Note: User must have write permission to the dir.
	 * @param dir Directory NodeID that holds the link.
	 * @param from Current name of the link.
	 * @param to New name of the link.
	 * @param mode What to do if the directory has a link 'to' already.
	 * @return Void or error: NOENT if there is no link 'from', EXIST if a link 'to' exists and is to be kept.
	 *
	 * @note Replacing follows rename(2): two links to the same node are both left in place, a directory replaces only
	 * an empty directory, and a file only a file. On error the directory is not changed.
	 */
	Result<void>
	rename(User user, INode::Id dir, Solace::StringView from, Solace::StringView to,
		   RenameMode mode = RenameMode::KeepExisting);

	/**
	 * @brief Find directory entry in the given inode. No permissions are checked.
	 * @param dirNodeId Id of the Node to search link from.
	 * @param name Name of the link to find.
	 * @return Either an entry record or none. The entry's name is owned by the directory and stays valid until
	 * the link is removed or renamed.
	 */
	Solace::Optional<Entry>
	lookup(INode::Id dirNodeId, Solace::StringView name) const noexcept;

	/**
	 * @brief Find the link to a node in the given directory, by the node's id. No permissions are checked.
	 * A client that holds on to a node can find its current name this way, even after the link was renamed.
	 * @param dirNodeId Id of the directory to search.
	 * @param nodeId Id of the node linked to. With several links to it in the directory, any one of them is found.
	 * @return Either an entry record or none. The entry's name is owned by the directory, @see lookup.
	 */
	Solace::Optional<Entry>
	entryOf(INode::Id dirNodeId, INode::Id nodeId) const noexcept;

	/**
	 * @brief Find a link in the given directory by its identity. No permissions are checked.
	 * Unlike a node's id, this tells apart several links to one node. The link is found after it was renamed.
	 * @param dirNodeId Id of the directory to search.
	 * @param linkId Id of the link, as reported in an Entry.
	 * @return Either an entry record or none if the link was removed. The entry's name is owned by the directory,
	 * @see lookup.
	 */
	Solace::Optional<Entry>
	entryByLink(INode::Id dirNodeId, LinkId linkId) const noexcept;

	/**
	 * Parent of a directory: the directory it is linked into. The root is its own parent.
	 * @return The parent's id, or none if the node is not a linked directory.
	 */
	Solace::Optional<INode::Id>
	parentOf(INode::Id dirNodeId) const noexcept;


	template<typename P, typename F>
	Result<Entry>
	walk(User user, INode::Id rootId, P const& path, F&& f) const {
		auto maybeNode = nodeById(rootId);
		if (!maybeNode) {   // Valid file id required to start the walk
			return makeError(Solace::GenericError::BADF , "walk");
		}

		auto resultingEntry = Entry{kThisDir, rootId};
		for (auto pathSegment : path) {
			INode node = *maybeNode;
			if (!node.userCan(user, Permissions::READ)) {
				return makeError(Solace::GenericError::PERM, "walk");
			}

			// '.' is the directory itself and '..' its parent: the root is its own parent.
			auto maybeEntry = kThisDir.equals(pathSegment)
					? Solace::Optional<Entry>{Entry{kThisDir, resultingEntry.nodeId}}
					: kParentDir.equals(pathSegment)
					  ? parentOf(resultingEntry.nodeId).map([](INode::Id id) { return Entry{kParentDir, id}; })
					  : lookup(resultingEntry.nodeId, pathSegment);
			if (!maybeEntry) {
				return makeError(Solace::GenericError::NOENT, "walk");
			}

			resultingEntry = maybeEntry.move();
			maybeNode = nodeById(resultingEntry.nodeId);
			if (!maybeNode) {  // FIXME: It is fs consistency error if entry.index does not exist. Must be hadled here.
				return makeError(Solace::GenericError::NXIO, "walk");
			}

			// Invoke the callback handler
			f(resultingEntry, *maybeNode);
		}

		return Result<Entry>{Solace::types::okTag, Solace::in_place, resultingEntry};
	}

	auto walk(User user, INode::Id rootId, Solace::Path const& path) const {
		return walk(user, rootId, path, [](Entry const&, INode const&){});
	}

	auto walk(User user, Solace::Path const& path) const {
		return walk(user, rootId(), path);
	}

	/**
	 * Create a node of the given type and link it to the specified root.
	 * @param user Owner of the node to be created. Note this user must have write permission to the location.
	 * @param type - Type of the node to be created.
	 * @param perms Permission to be set for a newly created node.
	 * @param where - An index of the node that likes to the newly created one.
	 * @param name Name of the link from the 'where' node to the newly created node.
	 *
	 * @return Index of the new node on success or an error.
	 */
	Result<INode::Id>
	mknode(INode::Id where,
		   Solace::StringView name,
		   VfsId fsType,
		   VfsNodeType nodeType,
		   User user,
		   FilePermissions perms = {0777});

	/**
	 * Create a directory node
	 * @param where Id of the root to link a new node to.
	 * @param name Name of the link for a new node.
	 * @param user User owner of a new node.
	 * @param perms Access permissions for a new node.
	 * @return Either an entry record or none.
	 */
	Result<INode::Id>
	createDirectory(INode::Id where, Solace::StringView name, User user,
					FilePermissions perms = kDefaultDirectoryPermissions);

	/// Return iterator for directory's entries of the give dirNode
	Result<EntriesEnumerator>
	enumerateDirectory(User user, INode::Id dirId);

	/**
	 * Open a file for IO operations.
	 * @param user User principal requesting operation.
	 * @param fid Id of the file to be opened.
	 * @param op Opearions to be performed on the file.
	 * @return Result - either an IO object or an error.
	 */
	Result<File>
	open(User user, INode::Id fid, Permissions op);

protected:

	/// Driver that serves the node.
	Solace::Optional<Filesystem*>
	findFsOf(INode const& vnode) const noexcept;

	/// Create unlinked node
	Result<INode::Id>
	createUnlinkedNode(VfsId type, VfsNodeType nodeType, User owner, FilePermissions perms, FilePermissions dirPerms);

	/// Remove a link to the node. A node without links or pins is destroyed.
	void
	releaseNode(INode::Id id) noexcept;

	/// Account for a link from the directory to the node that was removed from the directory's entries.
	void
	removedLink(INode::Id dir, INode::Id nodeId) noexcept;

	/// Add a link to the node.
	void
	addNodeLink(INode::Id id) noexcept;

	/**
	 * Keep a node alive while it is used, such as by an open file, even if its last link is removed.
	 * Unlike a link, a pin does not make the node visible.
	 */
	void
	pinNode(INode::Id id) noexcept;

	/// Release a pin. A node without links or pins is destroyed.
	void
	unpinNode(INode::Id id) noexcept;

	/// A node that exists, linked or not. @see nodeById for linked nodes only.
	Solace::Optional<INode>
	liveNode(INode::Id id) const noexcept;

	/// Destroy the node if it has neither links nor pins.
	void
	destroyIfUnused(INode::Id id) noexcept;

	friend struct EntriesEnumerator;
	friend struct File;

private:

	/// Index that no slot has.
	static constexpr Solace::uint32 NoSlot = MaxNodes + 1;

	/**
	 * A slot of the node index. Slots are never removed or moved to another index, as node ids refer to them by index.
	 * The slot of a destroyed node is marked dead and used for a node made later. That one has another generation, so
	 * the id of the destroyed node does not resolve to it.
	 */
	struct INodeEntry {
		Solace::uint32		gen;  //!< VFS generation of node.
		INode				inode;
		Solace::uint32		pins{0};  //!< Users, such as open files, that keep the node alive.
		bool				isLive{true};  //!< False once the node was destroyed.
		bool				hasParent{false};  //!< A directory that is linked into another one, or the root.
		INode::Id			parent{0, 0};  //!< The directory a directory is linked into.
		Solace::uint32		nextFree{NoSlot};  //!< Index of the next dead slot, if this one is dead.

		constexpr INodeEntry(Solace::uint32 generation, INode node) noexcept
			: gen{generation}
			, inode{Solace::mv(node)}
		{}
	};

	INodeEntry*
	liveEntry(INode::Id id) noexcept;

	INodeEntry const*
	liveEntry(INode::Id id) const noexcept;

	/// Index nodes are vertices of a graph: e.g all addressable nodes
	std::vector<INodeEntry>		_index;
	/// The driver of directories. On the heap, so that its address stays the same when the VFS is moved.
	std::unique_ptr<DirFs>		_directories;

	size_type					_maxNodes;
	Solace::uint32				_firstFreeSlot{NoSlot};  //!< Head of the list of dead slots.
	Solace::uint32				_genCount{0};  //!< Generation of the next node: no two nodes have the same.
	size_type					_nodeCount{0};  //!< Number of linked nodes.

	/// Mounted filesystems
//    std::vector<Mount> mounts;

	/// Registered virtual filesystems, apart from the built-in directories
	VfsId _nextId{DirFs::kTypeId + 1};
	std::unordered_map<VfsId, std::unique_ptr<Filesystem>> _vfs;
};


}  // namespace kasofs
#endif  // KASOFS_VFS_HPP

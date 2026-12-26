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
#include "change.hpp"
#include "directoryDriver.hpp"
#include "treeFilesystem.hpp"
#include "file.hpp"


#include <solace/result.hpp>
#include <solace/error.hpp>
#include <solace/posixErrorDomain.hpp>
#include <solace/path.hpp>
#include <solace/utils.hpp>  // mv, fwd

#include <concepts>
#include <cstddef>  // std::max_align_t
#include <memory>  // std::unique_ptr
#include <new>  // std::launder
#include <optional>
#include <type_traits>
#include <vector>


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
 * sub graph can be 'served' by a different file system, @see mount. Such a tree is not kept in memory. Its driver decides
 * who can do what, and others can change it at any time. A node of it has an id only while it is in use, @see hold.
 *
 * VFS also features simple ownerhip and permission model based on Unix uid & gid along with file access permissions.
 * Methods that take a User check that user's permissions. The others check none: they are for trusted callers, such as a
 * server that has checked a request itself, @see updateNode, lookup, entryOf, entryByLink, nodeById, findFs, mount.
 *
 * The tree: a directory has one link, from its parent, so that '..' has one meaning and there are no cycles. Files can
 * have any number of links. A name can not be empty, "." or "..", nor have a '/' or a NUL in it.
 *
 * Lifetime: open files and enumerators refer to the VFS. It must outlive them, and must not be moved while there are any.
 * Threads: a VFS and its files are not synchronized. For what can wait for a disk, @see Operation and File::share.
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
	static constexpr Solace::StringLiteral kThisDir{"."};
	static constexpr Solace::StringLiteral kParentDir{".."};

	using size_type = std::vector<INode>::size_type;

	/// Largest number of nodes a VFS can have: a node's index has 32 bits, and one value stands for "none".
	/// The other half of the values is for nodes of mounted trees.
	static constexpr Solace::uint32 MaxNodes = 0x7FFFFFFE;
	static constexpr Solace::uint32 TreeFirstIndex = 0x80000000U;

	/// What rename does when a link with the new name exists.
	enum class RenameMode : Solace::byte {
		KeepExisting,  //!< Fail, and leave both links in place
		Replace,  //!< Replace the existing link, as rename(2) does
	};

	/// Keeps the id of a node valid, @see hold. The VFS must outlive it, and must not be moved while there is one.
	struct Hold {
		Hold() noexcept = default;
		~Hold() { release(); }

		Hold(Vfs& vfs, INode::Id id) noexcept
			: _vfs{&vfs}
			, _id{id}
		{}

		Hold(Hold const&) = delete;
		Hold& operator= (Hold const&) = delete;

		Hold(Hold&& rhs) noexcept
			: _vfs{Solace::exchange(rhs._vfs, nullptr)}
			, _id{rhs._id}
		{}

		Hold& operator= (Hold&& rhs) noexcept {
			if (this != &rhs) {
				release();
				_vfs = Solace::exchange(rhs._vfs, nullptr);
				_id = rhs._id;
			}
			return *this;
		}

	private:
		void release() noexcept;

		Vfs*		_vfs{nullptr};
		INode::Id	_id{0, 0};
	};

	/**
	 * An operation that can wait for a disk, in parts, so that others need not wait too. The functions named begin…
	 * make it, and check what can be checked. Then run does it, on any thread, and finish has the outcome.
	 *
	 * One of a node in memory is done from the start. An operation can be destroyed at any time, also after the VFS.
	 * Without finish the VFS does not know what was done: watchers are not told.
	 */
	template <typename T>
	struct Operation {
		explicit Operation(Result<T>&& outcome)
			: _outcome{Solace::mv(outcome)}
		{}

		template <typename F>
			requires std::invocable<F&, Result<TreeTask::Made>&&>
		Operation(std::unique_ptr<TreeTask>&& task, F&& finish) noexcept
			: _task{Solace::mv(task)}
			, _finish{Solace::fwd<F>(finish)}
		{}

		/// Whether there is nothing to run.
		bool isDone() const noexcept { return !_task; }

		/// Do what can take long. The names that the operation was begun with have to be valid until it is finished.
		void run() noexcept {
			if (_task) {
				_task->run();
			}
		}

		/// Take the outcome, once, after run. The thread has to be that of the VFS, which must not have been moved.
		Result<T> finish() && {
			auto const task = Solace::mv(_task);
			return task ? _finish(task->take()) : Solace::mv(*_outcome);
		}

	private:
		/// Inline move-only callable storage: avoids std::function heap allocations on async tree ops.
		struct InlineFinish {
			static constexpr size_t StorageSize = 160;

			InlineFinish() noexcept = default;

			template <typename F>
				requires(!std::same_as<std::remove_cvref_t<F>, InlineFinish>)
			explicit InlineFinish(F&& fn) noexcept {
				using Stored = std::decay_t<F>;
				static_assert(sizeof(Stored) <= StorageSize, "Operation finish callable exceeds inline storage");
				static_assert(alignof(Stored) <= alignof(std::max_align_t));
				static_assert(std::is_nothrow_move_constructible_v<Stored>);

				::new (static_cast<void*>(_storage)) Stored{Solace::fwd<F>(fn)};
				_ops = &opsFor<Stored>;
			}

			~InlineFinish() {
				if (_ops) {
					_ops->destroy(_storage);
				}
			}

			InlineFinish(InlineFinish const&) = delete;
			InlineFinish& operator= (InlineFinish const&) = delete;

			InlineFinish(InlineFinish&& rhs) noexcept
				: _ops{Solace::exchange(rhs._ops, nullptr)}
			{
				if (_ops) {
					_ops->move(_storage, rhs._storage);
				}
			}

			InlineFinish& operator= (InlineFinish&& rhs) noexcept {
				if (this != &rhs) {
					if (_ops) {
						_ops->destroy(_storage);
					}
					_ops = Solace::exchange(rhs._ops, nullptr);
					if (_ops) {
						_ops->move(_storage, rhs._storage);
					}
				}
				return *this;
			}

			Result<T> operator() (Result<TreeTask::Made>&& made) {
				return _ops->invoke(_storage, Solace::mv(made));
			}

		private:
			struct Ops {
				Result<T> (*invoke)(Solace::byte*, Result<TreeTask::Made>&&);
				void (*move)(Solace::byte* dst, Solace::byte* src) noexcept;
				void (*destroy)(Solace::byte*) noexcept;
			};

			template <typename Stored>
			static constexpr Ops opsFor{
				+[](Solace::byte* buf, Result<TreeTask::Made>&& made) -> Result<T> {
					return (*std::launder(reinterpret_cast<Stored*>(buf)))(Solace::mv(made));
				},
				+[](Solace::byte* dst, Solace::byte* src) noexcept {
					auto* s = std::launder(reinterpret_cast<Stored*>(src));
					::new (static_cast<void*>(dst)) Stored{Solace::mv(*s)};
					s->~Stored();
				},
				+[](Solace::byte* buf) noexcept {
					std::launder(reinterpret_cast<Stored*>(buf))->~Stored();
				},
			};

			alignas(std::max_align_t) Solace::byte	_storage[StorageSize];
			Ops const*								_ops{nullptr};
		};

		std::optional<Result<T>>	_outcome{};
		std::unique_ptr<TreeTask>	_task{};
		InlineFinish				_finish{};
	};

	/// Keeps a node watched, @see watch. The VFS must outlive it, and must not be moved while there is one.
	struct Watch {
		Watch() noexcept = default;
		~Watch() { release(); }

		Watch(Vfs& vfs, INode::Id id, int descriptor) noexcept
			: _vfs{&vfs}
			, _id{id}
			, _descriptor{descriptor}
		{}

		Watch(Watch const&) = delete;
		Watch& operator= (Watch const&) = delete;

		Watch(Watch&& rhs) noexcept
			: _vfs{Solace::exchange(rhs._vfs, nullptr)}
			, _id{rhs._id}
			, _descriptor{Solace::exchange(rhs._descriptor, -1)}
		{}

		Watch& operator= (Watch&& rhs) noexcept {
			if (this != &rhs) {
				release();
				_vfs = Solace::exchange(rhs._vfs, nullptr);
				_id = rhs._id;
				_descriptor = Solace::exchange(rhs._descriptor, -1);
			}
			return *this;
		}

		INode::Id nodeId() const noexcept { return _id; }

		/**
		 * A file descriptor that is readable when it is time to call takeChanges, or -1 if there is no need to: only the VFS
		 * can change nodes in memory. All nodes of a mounted tree have the same one, which stays valid while the tree is
		 * mounted.
		 */
		int descriptor() const noexcept { return _descriptor; }

	private:
		void release() noexcept;

		Vfs*		_vfs{nullptr};
		INode::Id	_id{0, 0};
		int			_descriptor{-1};
	};

	using ObserverId = Solace::uint32;

	/// Gets an entry of a directory, its attributes, and the offset of the entry after it. Returns false to stop.
	using EntryVisitor = FunctionRef<bool(Entry const&, INode const&, Solace::uint64)>;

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

	~Vfs();
	Vfs(Vfs&&) noexcept;
	Vfs& operator= (Vfs&&) noexcept;

	/////////////////////////////////////////////////////////////
	/// Index management
	/////////////////////////////////////////////////////////////

	static constexpr INode::Id rootId() noexcept { return {0, 0}; }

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

	/// Replace the attributes of a node. For a node of a mounted tree, those that differ are changed in the tree.
	Result<void>
	updateNode(INode::Id id, INode inode);

	/// Whether the user can perform an operation on the node. For nodes of a mounted tree, its driver decides.
	bool
	userCan(User user, INode const& node, Permissions op) const noexcept;

	/**
	 * Keep the id of a node valid, for a user that comes back to it later. A node of a mounted tree has an id only while
	 * it is in use and for a short time after: long enough for one operation to follow another, but no longer.
	 * Nodes in memory do not need it, and it does not keep them.
	 */
	Hold
	hold(INode::Id id) noexcept;

	/// Whether the node belongs to a mounted tree.
	static constexpr bool
	isInTree(INode::Id id) noexcept { return id.index >= TreeFirstIndex; }

	/////////////////////////////////////////////////////////////
	/// News about changes
	/////////////////////////////////////////////////////////////

	/**
	 * Report changes of a node to the observers from now on: whoever reads the node after this either gets the current
	 * state or is told of the change. Nodes that are not watched can change without news. What the VFS and its files change
	 * is reported at once, and what others change in a mounted tree by takeChanges.
	 * @return It ends the watch when it is destroyed. An error if changes by others would not be noticed.
	 */
	Result<Watch>
	watch(INode::Id id);

	/// Report what others have changed in mounted trees. This does not wait. @see Watch::descriptor
	void
	takeChanges();

	/**
	 * Report a change to the observers, if the node is watched. Only for changes that the VFS does not see: writes to
	 * SharedContent, after they were made.
	 */
	void
	changed(INode::Id id, ChangeKind kind, Solace::StringView name = {}) const;

	/// Have a function called for each change of a watched node. @return What to remove it with.
	ObserverId
	addObserver(ChangeObserver observer);

	void
	removeObserver(ObserverId id);

	/////////////////////////////////////////////////////////////
	/// VFS management
	/////////////////////////////////////////////////////////////

	/**
	 * Register a new type of FS
	 * @return Id of the registered vfs or an error.
	 */
	template<class Type, typename...Args>
		requires std::derived_from<Type, Filesystem>
	Result<VfsId> registerFilesystem(Args&& ...args) {
		return registerFilesystem(std::make_unique<Type>(Solace::fwd<Args>(args)...));
	}

	/// Register a driver that was made before.
	Result<VfsId> registerFilesystem(std::unique_ptr<Filesystem> fs) {
		_vfs.push_back(Solace::mv(fs));
		return Solace::Ok(static_cast<VfsId>(_vfs.size()));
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
	 * Make the tree of a driver appear as a directory with a new name. It stays there for good: the name can not be
	 * removed, nor the driver unregistered. No permissions are checked.
	 * @param where Directory in memory to add the name to.
	 * @param name Name of the tree's root.
	 * @param fsId Id of a registered driver that keeps a tree, @see TreeFilesystem. It can be mounted once.
	 * @return Id of the tree's root, which is always valid.
	 */
	Result<INode::Id>
	mount(INode::Id where, Solace::StringView name, VfsId fsId);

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
	 * Move a link to another directory of the same mounted tree. The node it points to is not changed.
	 * @return Void or error: XDEV if the directories are not in one tree, as nodes in memory can not be moved.
	 * @see rename
	 */
	Result<void>
	move(User user, INode::Id fromDir, Solace::StringView from, INode::Id toDir, Solace::StringView to,
		 RenameMode mode = RenameMode::KeepExisting);

	/**
	 * Make a file in a directory of a mounted tree, and open it. What its permissions allow does not matter for that.
	 * @return The open file, or an error: PERM if the directory is not in a mounted tree, @see mknode.
	 */
	Result<File>
	createFile(INode::Id where, Solace::StringView name, User user, FilePermissions perms, Permissions op);

	/// Make a symbolic link in a directory of a mounted tree. Its target is any text, and is not followed.
	Result<INode::Id>
	createSymlink(INode::Id where, Solace::StringView name, Solace::StringView target, User user);

	/// Read the target of a symbolic link. @return Its length. It fails if the target does not fit.
	Result<Filesystem::size_type>
	readSymlink(INode::Id id, Solace::MutableMemoryView dest);

	/// Capacity of the storage of a mounted tree. Fails with OPNOTSUPP for nodes in memory.
	Result<TreeFilesystem::Space>
	space(INode::Id id);

	/// Find an entry of a directory, like lookup, but tell why there is none: NOENT or an error of the driver.
	Result<Entry>
	find(INode::Id dirNodeId, Solace::StringView name) const;

	/**
	 * @brief Find directory entry in the given inode. No permissions are checked.
	 * @param dirNodeId Id of the Node to search link from.
	 * @param name Name of the link to find.
	 * @return Either an entry record or none. The entry's name is owned by the directory and stays valid until
	 * the link is removed or renamed.
	 */
	Solace::Optional<Entry>
	lookup(INode::Id dirNodeId, Solace::StringView name) const;

	/**
	 * @brief Find the link to a node in the given directory, by the node's id. No permissions are checked.
	 * A client that holds on to a node can find its current name this way, even after the link was renamed.
	 * @param dirNodeId Id of the directory to search.
	 * @param nodeId Id of the node linked to. With several links to it in the directory, any one of them is found.
	 * @return Either an entry record or none. The entry's name is owned by the directory, @see lookup.
	 */
	Solace::Optional<Entry>
	entryOf(INode::Id dirNodeId, INode::Id nodeId) const;

	/**
	 * @brief Find a link in the given directory by its identity. No permissions are checked.
	 * Unlike a node's id, this tells apart several links to one node. The link is found after it was renamed.
	 * @param dirNodeId Id of the directory to search.
	 * @param linkId Id of the link, as reported in an Entry.
	 * @return Either an entry record or none if the link was removed. The entry's name is owned by the directory,
	 * @see lookup.
	 */
	Solace::Optional<Entry>
	entryByLink(INode::Id dirNodeId, LinkId linkId) const;

	/**
	 * Parent of a directory: the directory it is linked into. The root is its own parent.
	 * @return The parent's id, or none if the node is not a linked directory.
	 */
	Solace::Optional<INode::Id>
	parentOf(INode::Id dirNodeId) const noexcept;


	template<typename P, typename F>
		requires std::invocable<F&, Entry const&, INode const&>
	Result<Entry>
	walk(User user, INode::Id rootId, P const& path, F&& f) const {
		auto maybeNode = nodeById(rootId);
		if (!maybeNode) {   // Valid file id required to start the walk
			return makeError(Solace::GenericError::BADF , "walk");
		}

		auto resultingEntry = Entry{kThisDir, rootId};
		for (auto pathSegment : path) {
			INode node = *maybeNode;
			auto const searches = isInTree(resultingEntry.nodeId) ? Permissions::EXEC : Permissions::READ;
			if (!userCan(user, node, searches)) {
				return makeError(Solace::GenericError::PERM, "walk");
			}

			auto maybeFound = step(resultingEntry.nodeId, pathSegment);
			if (!maybeFound) {
				return maybeFound.moveError();
			}

			resultingEntry = (*maybeFound).entry;
			maybeNode = (*maybeFound).node;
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

	/**
	 * Go through the entries of a directory, in memory or in a mounted tree. "." and ".." are not among them.
	 * @param offset 0 for the first entry, or an offset that the visitor was given. In a mounted tree it stays valid when
	 * entries are added or removed. In memory it counts entries, so that others can then be skipped or repeated.
	 * @param visitor Must not change the directory. The entry has no node id if the directory is in a mounted tree.
	 * @param detail What the visitor needs to know. Less is several times faster in a mounted tree.
	 */
	Result<void>
	readDirectory(User user, INode::Id dirId, Solace::uint64 offset, EntryVisitor const& visitor,
				  EntryDetail detail = EntryDetail::Attributes);

	/// Return iterator for directory's entries of the give dirNode, which has to be in memory: @see readDirectory.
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

	/////////////////////////////////////////////////////////////
	/// Operations in parts, @see Operation
	/////////////////////////////////////////////////////////////

	/// @see createFile
	Operation<File>
	beginCreateFile(INode::Id where, Solace::StringView name, User user, FilePermissions perms, Permissions op);

	/// @see createDirectory
	Operation<INode::Id>
	beginCreateDirectory(INode::Id where, Solace::StringView name, User user, FilePermissions perms);

	/// @see createSymlink
	Operation<INode::Id>
	beginCreateSymlink(INode::Id where, Solace::StringView name, Solace::StringView target, User user);

	/// @see open. @param truncates Whether to remove the content first. That needs permission to write.
	Operation<File>
	beginOpen(User user, INode::Id fid, Permissions op, bool truncates = false);

	/// @see link
	Operation<void>
	beginLink(User user, Solace::StringView name, INode::Id from, INode::Id to);

	/// @see unlink
	Operation<void>
	beginUnlink(User user, INode::Id from, Solace::StringView name);

	/// Rename in a directory, @see rename, or move to another one, @see move.
	Operation<void>
	beginRename(User user, INode::Id fromDir, Solace::StringView from, INode::Id toDir, Solace::StringView to,
				RenameMode mode = RenameMode::KeepExisting);

protected:

	/// An entry of a directory, and the node it leads to: none if that does not exist.
	struct Found {
		Entry					entry;
		Solace::Optional<INode>	node;
	};

	/// A directory of a mounted tree, as it was when the access to it was checked.
	struct TreeDirectory {
		TreeFilesystem*	fs;
		INode			node;
	};

	/// One step of a walk. '.' is the directory itself and '..' its parent: the root is its own parent.
	Result<Found>
	step(INode::Id dir, Solace::StringView name) const;

	/// Keep the state of a node after its driver used it. The driver of a mounted tree keeps it itself.
	Result<void>
	storeNode(INode::Id id, INode inode);

	/// A directory with its driver, if the user can perform an operation on it. The driver is null if it is in memory.
	Result<TreeDirectory>
	treeOf(User user, INode::Id dir, Permissions op, Solace::StringLiteral tag) const;

	/// Whether an operation of a tree is done at once, or can be left to another thread.
	enum class Pace : Solace::byte { AtOnce, CanWait };

	/// Do an operation of a tree, or get it ready. @param finish Gets what the driver has made. It returns the outcome.
	template <typename T, typename F>
	static Operation<T>
	startInTree(TreeFilesystem& fs, TreeRequest const& request, Pace pace, F&& finish);

	/// Take over a node that the driver has made for a name.
	Result<Entry>
	addToTree(TreeFilesystem& fs, INode::Id where, Solace::StringView name, INode&& node);

	Operation<File>
	createFileInTree(INode::Id where, Solace::StringView name, User user, FilePermissions perms, Permissions op,
					 Pace pace);

	/// Make a directory or a symbolic link.
	Operation<INode::Id>
	createNodeInTree(TreeRequest&& request, INode::Id where, User user, Pace pace);

	Operation<File>
	openInTree(User user, INode::Id id, Permissions op, bool truncates, Pace pace);

	Operation<void>
	linkInTree(User user, Solace::StringView name, INode::Id from, INode::Id to, Pace pace);

	Operation<void>
	unlinkInTree(User user, INode::Id from, Solace::StringView name, Pace pace);

	Operation<void>
	renameInTree(User user, INode::Id fromDir, Solace::StringView from, INode::Id toDir, Solace::StringView to,
				 RenameMode mode, Pace pace);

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

	/// A node to give to its driver: as liveNode, but the attributes of one in a mounted tree can be old.
	Solace::Optional<INode>
	usedNode(INode::Id id) const noexcept;

	/// Destroy the node if it has neither links nor pins.
	void
	destroyIfUnused(INode::Id id) noexcept;

	void
	tell(Change const& change) const;

	/// What a name in a directory of a mounted tree leads to, if anybody could be watching it.
	Solace::Optional<INode::Id>
	watchedIn(INode::Id dir, Solace::StringView name) const;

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
		Solace::uint32		watches{0};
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

	/// Registered virtual filesystems, apart from the built-in directories (id = index + 1)
	std::vector<std::unique_ptr<Filesystem>> _vfs;

	std::vector<std::pair<ObserverId, ChangeObserver>>	_observers;
	ObserverId					_nextObserver{0};
	size_type					_watches{0};  //!< Of all nodes together

	/// Nodes of mounted trees. They are given back to the drivers above, so they have to go first.
	std::unique_ptr<struct TreeNodes> _trees;
};


}  // namespace kasofs
#endif  // KASOFS_VFS_HPP

/*
*  Copyright (C) Ivan Ryabov - All Rights Reserved
*
*  Unauthorized copying of this file, via any medium is strictly prohibited.
*  Proprietary and confidential.
*
*  Written by Ivan Ryabov <abbyssoul@gmail.com>
*/
/*******************************************************************************
 * KasoFS: Virtual filesystem driver that keeps directories
 *	@file		treeFilesystem.hpp
 ******************************************************************************/
#pragma once
#ifndef KASOFS_TREEFILESYSTEM_HPP
#define KASOFS_TREEFILESYSTEM_HPP

#include "change.hpp"
#include "fs.hpp"
#include "functionRef.hpp"

#include <memory>  // std::unique_ptr


namespace kasofs {

/// What is asked about the entries of a directory.
enum class EntryDetail : Solace::byte {
	Kind,  //!< INode::kind and INode::fileId only: other attributes mean nothing
	Attributes,  //!< All, as for a node
};


/// An operation of a tree on names, or to open a file. @see the functions of TreeFilesystem
struct TreeRequest {
	enum class Kind : Solace::byte {
		CreateFile,
		CreateDirectory,
		CreateSymlink,
		Open,
		Link,
		Remove,
		Rename,
	};

	Kind				kind;
	/// The directory that has the name. For Open, it is the file itself.
	INode				node{0, User{0, 0}, FilePermissions{0}};
	Solace::StringView	name{};
	INode				otherNode{0, User{0, 0}, FilePermissions{0}};  //!< Target of a link, or the directory to move to
	Solace::StringView	otherName{};  //!< Target of a symbolic link, or the new name
	FilePermissions		permissions{0};
	Permissions			mode{0};
	bool				truncates{false};  //!< Open: remove the content first, which needs permission to write
	bool				replaces{false};  //!< Rename
};


/**
 * An operation of a tree that waits for the disk, for another thread to do. It refers to nothing of its driver, so it can
 * be destroyed at any time, and gives back what it has made then.
 */
struct TreeTask {
	/// What an operation made: a node, an open file, both, or nothing.
	struct Made {
		INode				node{0, User{0, 0}, FilePermissions{0}};
		Filesystem::OpenFID	fid{0};
	};

	virtual ~TreeTask();

	/// Do it. This can be called on any thread, once.
	virtual void run() noexcept = 0;

	/// The outcome, after run. What was made belongs to the caller then, as if the driver had returned it.
	virtual auto take() -> Result<Made> = 0;
};


/**
 * A driver that keeps a whole tree: directories as well as files, such as those on a disk. @see Vfs::mount
 *
 * The VFS asks such a driver each time instead of keeping copies, as others can change the tree too. Every node the
 * driver returns has an INode::fileId, which is the same for the same file, and belongs to the caller until it is given
 * back by destroyNode. The driver keeps that very file accessible until then, even if it is renamed or removed.
 *
 * The names it is given were checked: they are one path element, and not "." or "..".
 *
 * The nodes it is given tell which file is meant. Their other attributes can be as old as the node.
 */
struct TreeFilesystem : public Filesystem {

	/// Capacity of the storage, as statvfs(3) reports it.
	struct Space {
		Solace::uint64	blockSize{0};
		Solace::uint64	blocks{0};
		Solace::uint64	freeBlocks{0};
		Solace::uint64	availableBlocks{0};  //!< Free blocks that users other than root can use.
		Solace::uint64	files{0};
		Solace::uint64	freeFiles{0};
	};

	/// A new file, which is open.
	struct NewFile {
		INode		node;
		OpenFID		fid;
	};

	/**
	 * Gets an entry of a directory: its name, its attributes, and the offset of the entry after it. The node is a
	 * description only, that no operation accepts.
	 * @return False to stop.
	 */
	using EntryVisitor = FunctionRef<bool(Solace::StringView, INode const&, Solace::uint64)>;

	TreeFilesystem* asTree() noexcept final { return this; }

	/// The directory that the tree starts from.
	virtual auto root() -> Result<INode> = 0;

	/// Whether a user may ask for an operation. The driver can still fail it. EXEC of a directory is to look up names.
	virtual bool userCan(User user, INode const& node, Permissions op) const noexcept = 0;

	/// Current attributes of a node. It has no links if the file was removed.
	virtual auto stat(INode const& node) noexcept -> Result<INode> = 0;

	virtual auto lookup(INode const& dir, Solace::StringView name) -> Result<INode> = 0;

	/**
	 * Current attributes of the file with a name in a directory, INode::fileId included. The node is a description only:
	 * it is not given back, and no operation accepts it. The VFS asks this first, and looks up only files that it has no
	 * node for. By default this looks up too, and drivers can do better.
	 */
	virtual auto describe(INode const& dir, Solace::StringView name) -> Result<INode>;

	/// Make a file and open it. What its permissions allow does not matter for this first time, as in open(2).
	virtual auto createFile(INode const& dir, Solace::StringView name, FilePermissions perms, Permissions op)
		-> Result<NewFile> = 0;

	virtual auto createDirectory(INode const& dir, Solace::StringView name, FilePermissions perms) -> Result<INode> = 0;

	/// Make a symbolic link. Its target is any text: neither the driver nor the VFS follows it.
	virtual auto createSymlink(INode const& dir, Solace::StringView name, Solace::StringView target) -> Result<INode> = 0;

	/// Read the target of a symbolic link. @return Its length. It fails if the target does not fit.
	virtual auto readSymlink(INode const& node, Solace::MutableMemoryView dest) -> Result<size_type> = 0;

	/// Add a name to an existing file.
	virtual auto link(INode const& dir, Solace::StringView name, INode const& target) -> Result<void> = 0;

	/// Remove a name: that of a file or of an empty directory.
	virtual auto remove(INode const& dir, Solace::StringView name) -> Result<void> = 0;

	/// Rename or move, as rename(2) does. @param replaces Whether an existing target is replaced or an error.
	virtual auto rename(INode const& fromDir, Solace::StringView from, INode const& toDir, Solace::StringView to,
						bool replaces) -> Result<void> = 0;

	/**
	 * Get an operation ready for another thread, as the disk can take long. The VFS has checked that the user may ask for
	 * it. By default there is none, and the VFS calls the function above that does it. A driver that has no disk to wait
	 * for is faster that way.
	 * @param request Its names have to stay valid until the task has run.
	 */
	virtual auto prepare(TreeRequest const& request) -> Result<std::unique_ptr<TreeTask>>;

	/// Set the permissions and times of a node to those of 'wanted' that differ. Another owner is an error.
	virtual auto setAttributes(INode const& node, INode const& wanted) -> Result<void> = 0;

	/**
	 * Go through the entries of a directory. "." and ".." are not among them.
	 * @param offset 0 for the first entry, or an offset that the visitor was given, also by an earlier call. It stays
	 * valid when other entries are added or removed.
	 * @param detail What the visitor needs to know. It can be told more.
	 */
	virtual auto readDirectory(INode const& dir, Solace::uint64 offset, EntryDetail detail, EntryVisitor const& visitor)
		-> Result<void> = 0;

	virtual auto space(INode const& node) -> Result<Space> = 0;

	/// Gets a change of a watched file: its kind, INode::fileId of the file, and for a directory the name that changed.
	using ChangeVisitor = FunctionRef<void(ChangeKind, Solace::uint64, Solace::StringView)>;

	/**
	 * Begin to notice when others change a file: its attributes, and its content or names. Changes that were made with
	 * this driver are not reported, as the VFS knows them. Without support, or for a file that can not be watched, it is
	 * an error, and the file is as usable as before.
	 */
	virtual auto watch(INode const& node) -> Result<void>;

	/// Stop to notice. Changes from before can still be reported.
	virtual void unwatch(INode const& node) noexcept;

	/// Report the changes since the last call. This does not wait.
	virtual void takeChanges(ChangeVisitor const& visitor);

	/// A file descriptor that is readable while there are changes to take. None, that is -1, before a file is watched.
	virtual int changesDescriptor() const noexcept { return -1; }

	/**
	 * What the files are on, such as a disk. Two drivers with the same one, which is not 0, can both have a file, and then
	 * use the same INode::fileId for it.
	 */
	virtual Solace::uint64 volume() const noexcept { return 0; }
};


}  // namespace kasofs
#endif  // KASOFS_TREEFILESYSTEM_HPP

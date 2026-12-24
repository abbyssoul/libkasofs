/*
*  Copyright (C) Ivan Ryabov - All Rights Reserved
*
*  Unauthorized copying of this file, via any medium is strictly prohibited.
*  Proprietary and confidential.
*
*  Written by Ivan Ryabov <abbyssoul@gmail.com>
*/
#pragma once
#ifndef KASOFS_SRC_TREENODES_HPP
#define KASOFS_SRC_TREENODES_HPP

#include "kasofs/directoryDriver.hpp"
#include "kasofs/treeFilesystem.hpp"

#include <string>
#include <unordered_map>
#include <vector>


namespace kasofs {

/**
 * The nodes of mounted trees that are in use or were a moment ago. A node is made when its file is looked up, and
 * destroyed some time after nothing uses it. The tree itself is the driver's: nothing here says what exists.
 *
 * Ids have an index of at least FirstIndex, so they differ from those of nodes in memory.
 */
struct TreeNodes {
	static constexpr Solace::uint32 FirstIndex = 0x80000000;

	/**
	 * How many nodes that nothing uses are kept. It has to be more than one request uses before it pins them, such as
	 * those of a walk. Each can hold resources of its driver, such as a file descriptor, so it is not more than needed.
	 */
	static constexpr size_t MaxIdle = 128;

	static constexpr bool isTreeNode(INode::Id id) noexcept { return id.index >= FirstIndex; }

	TreeNodes() = default;
	~TreeNodes();

	TreeNodes(TreeNodes const&) = delete;
	TreeNodes& operator= (TreeNodes const&) = delete;

	/// Add the root of a tree, which is kept for good.
	Result<INode::Id>
	addRoot(TreeFilesystem& fs, VfsId fsId, INode::Id mountedIn);

	bool isRoot(INode::Id id) const noexcept;

	/// Whether the driver has nodes here.
	bool uses(VfsId fsId) const noexcept;

	/// Current attributes of a node. None if there is no such node, or the driver can not tell.
	Solace::Optional<INode>
	stat(INode::Id id) const noexcept;

	/// An entry with the current attributes of its node.
	struct Found {
		Entry	entry;
		INode	node;
	};

	Result<Found>
	find(INode::Id dir, Solace::StringView name);

	/// The node as its driver made it, so its attributes can be old. This does not ask the driver.
	Solace::Optional<INode>
	nodeOf(INode::Id id) const noexcept;

	/// Take over a node that its driver has just made for a name in a directory.
	Result<Entry>
	add(INode::Id dir, Solace::StringView name, INode&& node);

	/// The link with the id, if the directory still has it, leading to the same file.
	Solace::Optional<Entry>
	entryByLink(INode::Id dir, LinkId linkId) const;

	/// A link to the node in the directory.
	Solace::Optional<Entry>
	entryOf(INode::Id dir, INode::Id id) const;

	Solace::Optional<INode::Id>
	parentOf(INode::Id id) const noexcept;

	/// Rename or move a file. Both directories have to be in the same tree.
	Result<void>
	rename(INode::Id fromDir, Solace::StringView from, INode::Id toDir, Solace::StringView to, bool replaces);

	/// Node of the file with a name in a directory, if there is one already. This makes none.
	Solace::Optional<INode::Id>
	knownAs(INode::Id dir, Solace::StringView name) const;

	/// Node of a file, if there is one already.
	Solace::Optional<INode::Id>
	knownFile(VfsId fsId, Solace::uint64 fileId) const noexcept;

	/// Have the driver report changes of a node until there were as many calls of unwatch.
	Result<void>
	watch(INode::Id id);

	void unwatch(INode::Id id) noexcept;

	bool isWatched(INode::Id id) const noexcept;

	/// INode::fileId of the node, which must exist.
	Solace::uint64 fileIdOf(INode::Id id) const noexcept { return slotOf(id)->inode.fileId; }

	void pin(INode::Id id) noexcept;
	void unpin(INode::Id id) noexcept;

	/// Driver of the node. The node must exist.
	TreeFilesystem* fsOf(INode::Id id) const noexcept;

	size_t size() const noexcept { return _size; }

private:
	static constexpr Solace::uint32 NoSlot = 0xFFFFFFFF;

	struct Slot {
		TreeFilesystem*		fs{nullptr};  //!< None if the slot is free
		INode				inode{0, User{0, 0}, FilePermissions{0}};
		Solace::uint32		gen{0};  //!< Ids of the nodes that a slot had before have another one
		Solace::uint32		pins{0};
		Solace::uint32		watches{0};
		bool				isRoot{false};
		bool				hasParent{false};  //!< Directories only
		INode::Id			parent{0, 0};  //!< It is pinned, if it is a tree node
		std::vector<LinkId>	links{};
		bool				isIdle{false};  //!< It is in the list of those that nothing uses
		Solace::uint32		previousIdle{NoSlot};  //!< Index of the slot that was used before this one
		Solace::uint32		nextIdle{NoSlot};
		Solace::uint32		nextFree{NoSlot};
	};

	struct Link {
		INode::Id		node;
		INode::Id		dir;
		std::string		name;
	};

	struct FileKey {
		VfsId			fsId;
		Solace::uint64	fileId;

		bool operator== (FileKey const& rhs) const noexcept { return fsId == rhs.fsId && fileId == rhs.fileId; }
	};

	struct HashFileKey {
		size_t operator() (FileKey const& key) const noexcept {
			return std::hash<Solace::uint64>{}(key.fileId * 31 + key.fsId);
		}
	};

	Slot* slotOf(INode::Id id) noexcept;
	Slot const* slotOf(INode::Id id) const noexcept;

	/// Id of the driver's node: that of the same file, if it has one already.
	Result<INode::Id>
	adopt(TreeFilesystem& fs, VfsId fsId, INode&& node);

	/// Id of the link from a directory to the node.
	LinkId
	linkTo(INode::Id id, INode::Id dir, Solace::StringView name);

	void
	setParent(INode::Id id, INode::Id parent);

	void
	dropParent(INode::Id id) noexcept;

	/// Note that a node was used. If nothing pins it, it is destroyed once MaxIdle others were used after it.
	void
	touch(INode::Id id) noexcept;

	/// Take a slot out of the list of those that nothing uses, if it is there.
	void
	removeIdle(Slot& slot) noexcept;

	void
	destroy(INode::Id id) noexcept;

	static Entry
	toEntry(LinkId id, Link const& link) noexcept {
		return Entry{Solace::StringView{link.name.data(), static_cast<Solace::StringView::size_type>(link.name.size())},
					 link.node, id};
	}

	std::vector<Slot>										_slots;
	Solace::uint32											_firstFree{NoSlot};
	size_t													_size{0};
	std::unordered_map<FileKey, INode::Id, HashFileKey>		_byFile;
	std::unordered_map<LinkId, Link>						_links;
	LinkId													_nextLinkId{NoLink + 1};
	Solace::uint32											_oldestIdle{NoSlot};
	Solace::uint32											_newestIdle{NoSlot};
	size_t													_idleCount{0};
	bool													_isEvicting{false};
};


}  // namespace kasofs
#endif  // KASOFS_SRC_TREENODES_HPP

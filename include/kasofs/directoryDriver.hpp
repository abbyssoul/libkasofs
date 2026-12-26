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
#ifndef KASOFS_DIRDRIVER_HPP
#define KASOFS_DIRDRIVER_HPP

#include "vinode.hpp"
#include "fs.hpp"


#include <solace/utils.hpp>  // exchange

#include <cstddef>  // std::ptrdiff_t
#include <functional>  // std::less
#include <iterator>  // std::forward_iterator_tag
#include <map>
#include <string>  // std::string
#include <string_view>
#include <unordered_map>
#include <utility>  // std::swap


namespace kasofs {

/// Default set of permissions a directory is created wiht.
inline constexpr auto kDefaultDirectoryPermissions =
	FilePermissions{kPermissionAll, kPermissionReadOnly, kPermissionReadOnly};


/**
 * Identity of a link: a named entry of a directory. Several links may lead to one node, so a node's id does not tell
 * which of them was followed. A link keeps its id when it is renamed, and ids are never reused.
 */
using LinkId = Solace::uint64;

/// Id that no link has, such as that of '.' and '..' walked to.
inline constexpr LinkId NoLink = 0;


/**
 * Directory entry - helper struct to represent a directory entry: Key and Value
 */
struct Entry {
	constexpr Entry(Solace::StringView n, INode::Id i, LinkId link = NoLink) noexcept
		: name{n}
		, nodeId{i}
		, linkId{link}
	{}

	Solace::StringView  name;
	INode::Id			nodeId;
	LinkId				linkId;
};


/// What a name in a directory stands for: a node, and the identity of the link to it.
struct Link {
	INode::Id	nodeId;
	LinkId		id;
};

/**
 * Entries of a directory, for use in a for-each loop. It pins the directory: even if that is unlinked, it exists for as
 * long as the enumerator does. The VFS must outlive the enumerator, and must not be moved while there is one.
 *
 * Adding, removing or renaming entries of the directory invalidates iterators and the entries they returned. Collect
 * the names first to change a directory while going through it. begin() can be called again after a change.
 */
struct EntriesEnumerator {
	using Entries = std::map<std::string, Link, std::less<>>;
	using Iter = Entries::const_iterator;

	struct Iterator {
		using iterator_concept = std::forward_iterator_tag;
		using value_type = Entry;
		using difference_type = std::ptrdiff_t;

		Iterator() noexcept = default;
		explicit Iterator(Iter pos) noexcept
			: _position{pos}
		{}

		bool operator== (Iterator const& other) const noexcept {
			return (_position == other._position);
		}

		Iterator& operator++ () {
			++_position;
			return *this;
		}

		Iterator operator++ (int) {
			auto prev = *this;
			++_position;
			return prev;
		}

		Entry operator* () const {
			return operator ->();
		}

		Entry operator-> () const {
			auto const& [name, link] = *_position;
			return Entry{Solace::StringView(name.data(), name.size()), link.nodeId, link.id};
		}

		Iter _position{};
	};

	~EntriesEnumerator();

	EntriesEnumerator(struct Vfs& vfs, INode::Id dirId, Entries const& entries) noexcept;

	// Each pin is released once: a copy would release one that it does not hold.
	EntriesEnumerator(EntriesEnumerator const&) = delete;
	EntriesEnumerator& operator= (EntriesEnumerator const&) = delete;

	/// Takes over the pin. The enumerator moved from has no entries.
	EntriesEnumerator(EntriesEnumerator&& rhs) noexcept
		: _vfs{Solace::exchange(rhs._vfs, nullptr)}
		, _dirId{rhs._dirId}
		, _entries{Solace::exchange(rhs._entries, nullptr)}
	{}

	EntriesEnumerator& operator= (EntriesEnumerator&& rhs) noexcept {
		if (this != &rhs) {
			release();
			_vfs = Solace::exchange(rhs._vfs, nullptr);
			_dirId = rhs._dirId;
			_entries = Solace::exchange(rhs._entries, nullptr);
		}
		return *this;
	}

	EntriesEnumerator& swap(EntriesEnumerator& rhs) noexcept {
		using std::swap;
		swap(_vfs, rhs._vfs);
		swap(_dirId, rhs._dirId);
		swap(_entries, rhs._entries);

		return *this;
	}

	auto begin() const noexcept  { return _entries ? Iterator{_entries->begin()} : Iterator{}; }
	auto end() const noexcept    { return _entries ? Iterator{_entries->end()} : Iterator{}; }

private:
	void release() noexcept;

	Vfs*			_vfs;
	INode::Id		_dirId;
	Entries const*	_entries;
};




struct DirFs final : public Filesystem {

	using Entries = EntriesEnumerator::Entries;

	static constexpr VfsId kTypeId{0};
	static constexpr VfsNodeType kNodeType{0};


	Result<INode>
	createNode(NodeType type, User owner, FilePermissions perms) override;

	Result<void>
	destroyNode(INode& node) override;


	FilePermissions defaultFilePermissions(NodeType) const noexcept override {
		return kDefaultDirectoryPermissions;
	}

	auto open(INode&, Permissions op) -> Result<OpenFID> override;

	auto read(OpenFID, INode&, size_type, Solace::MutableMemoryView) -> Result<size_type> override;

	auto write(OpenFID, INode&, size_type, Solace::MemoryView) -> Result<size_type> override;

	auto seek(OpenFID, INode&, size_type, SeekDirection) -> Result<size_type> override;

	auto close(OpenFID, INode&) -> Result<void> override;

	/// Directories are kept in memory only: there is nothing to make durable.
	auto sync(OpenFID, INode&) -> Result<void> override { return Solace::Ok(); }

	Result<void>
	addEntry(INode& dirNode, Entry entry);

	Result<Solace::Optional<INode::Id>>
	removeEntry(INode& dirNode, Solace::StringView name);

	/**
	 * Rename an entry, keeping the identity of its link. An entry that has the new name is replaced. The directory
	 * either changes as a whole or, on error, not at all.
	 * @return The node the replaced entry was linked to, if there was one.
	 */
	Result<Solace::Optional<INode::Id>>
	renameEntry(INode& dirNode, Solace::StringView from, Solace::StringView to);

	Solace::Optional<Entry>
	lookup(INode const& dirNode, Solace::StringView name) const noexcept;

	/// Find a link to the given node in the directory. With several links to the node, any one of them.
	Solace::Optional<Entry>
	findEntry(INode const& dirNode, INode::Id nodeId) const noexcept;

	/// Find the entry of the given link in the directory.
	Solace::Optional<Entry>
	findLink(INode const& dirNode, LinkId linkId) const noexcept;

	size_type
	countEntries(INode const& dirNode) const noexcept;

	Result<EntriesEnumerator>
	enumerateEntries(Vfs& vfs, INode::Id dirNodeId, INode const& dirNode) const noexcept;

	static constexpr bool isDirectoryNode(INode const& node) noexcept {
		return (kNodeType == node.nodeTypeId);
	}

private:

	using DataId = INode::VfsData;
	DataId nextId() noexcept { return _idBase++; }

	/// Find an entry that the predicate accepts.
	template <typename Predicate>
	Solace::Optional<Entry>
	findIf(INode const& dirNode, Predicate&& predicate) const noexcept;

	DataId _idBase{0};
	LinkId _nextLinkId{NoLink + 1};

	/// Directory entries - Named Graph edges
	std::unordered_map<DataId, Entries> _adjacencyList;
};


/// Whether the node is a directory, in memory or of a mounted tree.
inline constexpr
bool isDirectory(INode const& vnode) noexcept {
	return (vnode.kind == NodeKind::Directory);
}


}  // namespace kasofs
#endif  // KASOFS_DIRDRIVER_HPP

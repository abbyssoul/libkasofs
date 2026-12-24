/*
*  Copyright (C) Ivan Ryabov - All Rights Reserved
*
*  Unauthorized copying of this file, via any medium is strictly prohibited.
*  Proprietary and confidential.
*
*  Written by Ivan Ryabov <abbyssoul@gmail.com>
*/
#include "treeNodes.hpp"

#include <solace/posixErrorDomain.hpp>

#include <algorithm>
#include <limits>


using namespace kasofs;
using namespace Solace;


TreeNodes::~TreeNodes() {
	for (auto& slot : _slots) {
		if (slot.fs) {
			slot.fs->destroyNode(slot.inode);
		}
	}
}


TreeNodes::Slot*
TreeNodes::slotOf(INode::Id id) noexcept {
	return const_cast<Slot*>(static_cast<TreeNodes const*>(this)->slotOf(id));
}


TreeNodes::Slot const*
TreeNodes::slotOf(INode::Id id) const noexcept {
	auto const index = id.index - FirstIndex;
	if (!isTreeNode(id) || index >= _slots.size()) {
		return nullptr;
	}

	auto const& slot = _slots[index];
	return (slot.fs && slot.gen == id.gen) ? &slot : nullptr;
}


kasofs::Result<INode::Id>
TreeNodes::addRoot(TreeFilesystem& fs, VfsId fsId, INode::Id mountedIn) {
	return fs.root()
			.then([&](INode&& node) { return adopt(fs, fsId, mv(node)); })
			.then([&](INode::Id id) {
				slotOf(id)->isRoot = true;
				pin(id);
				setParent(id, mountedIn);
				return id;
			});
}


bool
TreeNodes::isRoot(INode::Id id) const noexcept {
	auto const* const slot = slotOf(id);
	return slot && slot->isRoot;
}


bool
TreeNodes::uses(VfsId fsId) const noexcept {
	return std::any_of(_slots.begin(), _slots.end(), [fsId](Slot const& slot) {
		return slot.fs && slot.inode.fsTypeId == fsId;
	});
}


Optional<INode>
TreeNodes::stat(INode::Id id) const noexcept {
	auto const* const slot = slotOf(id);
	if (!slot) {
		return none;
	}

	auto maybeNode = slot->fs->stat(slot->inode);
	if (!maybeNode) {
		return none;
	}

	auto node = *maybeNode;
	node.fsTypeId = slot->inode.fsTypeId;
	return node;
}


Optional<INode>
TreeNodes::nodeOf(INode::Id id) const noexcept {
	auto const* const slot = slotOf(id);
	if (!slot) {
		return none;
	}

	return slot->inode;
}


TreeFilesystem*
TreeNodes::fsOf(INode::Id id) const noexcept {
	auto const* const slot = slotOf(id);
	return slot ? slot->fs : nullptr;
}


kasofs::Result<INode::Id>
TreeNodes::adopt(TreeFilesystem& fs, VfsId fsId, INode&& node) {
	/// Gives the node back, unless a slot has it.
	struct Guard {
		~Guard() {
			if (isOwner) {
				fs.destroyNode(node);
			}
		}

		TreeFilesystem&	fs;
		INode			node;
		bool			isOwner{true};
	} guard{fs, mv(node)};
	guard.node.fsTypeId = fsId;

	auto const key = FileKey{fsId, guard.node.fileId};
	auto const known = _byFile.find(key);  // Its driver keeps the file, so no other one can have the same id
	if (known != _byFile.end()) {
		auto const id = known->second;
		touch(id);
		return Ok(INode::Id{id});
	}

	if (_firstFree == NoSlot) {
		if (_slots.size() >= NoSlot - FirstIndex) {
			return makeError(GenericError::NOSPC, "too many nodes");
		}
		_slots.emplace_back();
		_slots.back().nextFree = _firstFree;
		_firstFree = static_cast<uint32>(_slots.size() - 1);
	}

	auto const index = _firstFree;
	auto& slot = _slots[index];
	auto const id = INode::Id{FirstIndex + index, slot.gen};
	_byFile.emplace(key, id);  // Nothing after this fails

	_firstFree = slot.nextFree;
	slot.fs = &fs;
	slot.inode = guard.node;
	guard.isOwner = false;
	_size += 1;
	touch(id);

	return Ok(INode::Id{id});
}


LinkId
TreeNodes::linkTo(INode::Id id, INode::Id dir, StringView name) {
	auto& links = slotOf(id)->links;
	for (auto const linkId : links) {
		auto const& link = _links.at(linkId);
		if (link.dir == dir && name.equals(toEntry(linkId, link).name)) {
			return linkId;
		}
	}

	// Names that others have removed are not noticed, so do not let them pile up
	constexpr size_t MaxLinks = 64;
	if (links.size() >= MaxLinks) {
		_links.erase(links.front());
		links.erase(links.begin());
	}

	links.reserve(links.size() + 1);
	auto const linkId = _nextLinkId++;
	_links.emplace(linkId, Link{id, dir, std::string{name.data(), name.size()}});
	links.push_back(linkId);

	return linkId;
}


kasofs::Result<Entry>
TreeNodes::add(INode::Id dir, StringView name, INode&& node) {
	auto const* const dirSlot = slotOf(dir);
	if (!dirSlot) {
		return makeError(GenericError::NOENT, "lookup");
	}

	auto const isDir = (node.kind == NodeKind::Directory);
	auto maybeId = adopt(*dirSlot->fs, dirSlot->inode.fsTypeId, mv(node));
	if (!maybeId) {
		return maybeId.moveError();
	}

	auto const id = *maybeId;
	if (isDir) {
		setParent(id, dir);
	}

	auto const linkId = linkTo(id, dir, name);
	return kasofs::Result<Entry>{types::okTag, toEntry(linkId, _links.at(linkId))};
}


kasofs::Result<TreeNodes::Found>
TreeNodes::find(INode::Id dir, StringView name) {
	auto const* const dirSlot = slotOf(dir);
	if (!dirSlot) {
		return makeError(GenericError::NOENT, "lookup");
	}

	touch(dir);
	auto& fs = *dirSlot->fs;
	auto const fsId = dirSlot->inode.fsTypeId;
	auto maybeSeen = fs.describe(dirSlot->inode, name);
	if (!maybeSeen) {
		return maybeSeen.moveError();
	}

	// The driver keeps the file of a node, so another one with the same id is not possible
	if (auto const known = knownFile(fsId, (*maybeSeen).fileId)) {
		auto const id = *known;
		auto node = *maybeSeen;
		node.fsTypeId = fsId;
		node.vfsData = slotOf(id)->inode.vfsData;

		touch(id);
		if (node.kind == NodeKind::Directory) {
			setParent(id, dir);
		}
		auto const linkId = linkTo(id, dir, name);
		return kasofs::Result<Found>{types::okTag, Found{toEntry(linkId, _links.at(linkId)), node}};
	}

	auto maybeNode = fs.lookup(dirSlot->inode, name);
	if (!maybeNode) {
		return maybeNode.moveError();
	}

	auto node = *maybeNode;
	node.fsTypeId = fsId;
	auto maybeEntry = add(dir, name, maybeNode.moveResult());
	if (!maybeEntry) {
		return maybeEntry.moveError();
	}

	node.vfsData = slotOf((*maybeEntry).nodeId)->inode.vfsData;  // Others can have put a known file there meanwhile
	return kasofs::Result<Found>{types::okTag, Found{*maybeEntry, node}};
}


Optional<Entry>
TreeNodes::entryByLink(INode::Id dir, LinkId linkId) const {
	auto const found = _links.find(linkId);
	auto const* const dirSlot = slotOf(dir);
	if (!dirSlot || found == _links.end() || !(found->second.dir == dir)) {
		return none;
	}

	// Others can have removed the name, or given it to another file
	auto const& link = found->second;
	auto const entry = toEntry(linkId, link);
	auto const maybeNode = dirSlot->fs->describe(dirSlot->inode, entry.name);
	if (!maybeNode) {
		return none;
	}

	auto const* const slot = slotOf(link.node);
	auto const isSame = slot && slot->inode.fileId == (*maybeNode).fileId;

	return isSame ? Optional<Entry>{entry} : none;
}


Optional<Entry>
TreeNodes::entryOf(INode::Id dir, INode::Id id) const {
	if (auto const* const slot = slotOf(id)) {
		for (auto const linkId : slot->links) {
			if (_links.at(linkId).dir == dir) {
				return entryByLink(dir, linkId);
			}
		}
	}

	return none;
}


Optional<INode::Id>
TreeNodes::parentOf(INode::Id id) const noexcept {
	auto const* const slot = slotOf(id);
	if (!slot || !slot->hasParent) {
		return none;
	}

	return slot->parent;
}


kasofs::Result<void>
TreeNodes::rename(INode::Id fromDir, StringView from, INode::Id toDir, StringView to, bool replaces) {
	auto maybeSource = find(fromDir, from);
	if (!maybeSource) {
		return maybeSource.moveError();
	}

	auto const source = (*maybeSource).entry;
	auto const* const fromSlot = slotOf(fromDir);
	auto const* const toSlot = slotOf(toDir);
	if (!fromSlot || !toSlot) {
		return makeError(GenericError::NOENT, "rename");
	}
	if (fromSlot->fs != toSlot->fs) {
		return makeError(GenericError::XDEV, "rename");
	}

	auto newName = std::string{to.data(), to.size()};  // Allocates: nothing has changed yet
	auto renamed = fromSlot->fs->rename(fromSlot->inode, from, toSlot->inode, to, replaces);
	if (!renamed) {
		return renamed;
	}

	// The link keeps its id, so that others who hold on to it find its new name
	auto& link = _links.at(source.linkId);
	link.dir = toDir;
	link.name.swap(newName);
	auto const* const slot = slotOf(source.nodeId);
	if (slot && slot->inode.kind == NodeKind::Directory) {
		setParent(source.nodeId, toDir);
	}

	return Ok();
}


void
TreeNodes::setParent(INode::Id id, INode::Id parent) {
	auto* const slot = slotOf(id);
	if (slot->hasParent && slot->parent == parent) {
		return;
	}

	pin(parent);
	dropParent(id);
	slot->hasParent = true;
	slot->parent = parent;

	// If others moved directories, what is known here can be old, and lead back to this one. Forget that.
	for (auto next = parent; auto const* const ancestor = slotOf(next); next = ancestor->parent) {
		if (!ancestor->hasParent) {
			break;
		}
		if (ancestor->parent == id) {
			dropParent(next);
			break;
		}
	}
}


void
TreeNodes::dropParent(INode::Id id) noexcept {
	auto* const slot = slotOf(id);
	if (slot && slot->hasParent) {
		slot->hasParent = false;
		unpin(slot->parent);
	}
}


Optional<INode::Id>
TreeNodes::knownAs(INode::Id dir, StringView name) const {
	auto const* const dirSlot = slotOf(dir);
	if (!dirSlot) {
		return none;
	}

	auto const maybeNode = dirSlot->fs->describe(dirSlot->inode, name);
	return maybeNode ? knownFile(dirSlot->inode.fsTypeId, (*maybeNode).fileId) : none;
}


Optional<INode::Id>
TreeNodes::knownFile(VfsId fsId, uint64 fileId) const noexcept {
	auto const known = _byFile.find(FileKey{fsId, fileId});
	return known != _byFile.end() ? Optional<INode::Id>{known->second} : none;
}


kasofs::Result<void>
TreeNodes::watch(INode::Id id) {
	auto* const slot = slotOf(id);
	if (!slot) {
		return makeError(GenericError::BADF, "watch");
	}

	if (slot->watches == 0) {
		if (auto watched = slot->fs->watch(slot->inode); !watched) {
			return watched;
		}
	}

	slot->watches += 1;
	pin(id);
	return Ok();
}


void
TreeNodes::unwatch(INode::Id id) noexcept {
	auto* const slot = slotOf(id);
	if (!slot || slot->watches == 0) {
		return;
	}

	slot->watches -= 1;
	if (slot->watches == 0) {
		slot->fs->unwatch(slot->inode);
	}
	unpin(id);
}


bool
TreeNodes::isWatched(INode::Id id) const noexcept {
	auto const* const slot = slotOf(id);
	return slot && slot->watches > 0;
}


void
TreeNodes::pin(INode::Id id) noexcept {
	if (auto* const slot = slotOf(id)) {
		slot->pins += 1;
		removeIdle(*slot);
	}
}


void
TreeNodes::unpin(INode::Id id) noexcept {
	auto* const slot = slotOf(id);
	if (!slot || slot->pins == 0) {
		return;
	}

	slot->pins -= 1;
	touch(id);
}


void
TreeNodes::touch(INode::Id id) noexcept {
	auto* const slot = slotOf(id);
	if (!slot || slot->pins > 0) {
		return;
	}

	removeIdle(*slot);
	auto const index = id.index - FirstIndex;
	slot->isIdle = true;
	slot->previousIdle = _newestIdle;
	(_newestIdle == NoSlot ? _oldestIdle : _slots[_newestIdle].nextIdle) = index;
	_newestIdle = index;
	_idleCount += 1;

	if (_isEvicting) {  // Destroying a directory releases its parent
		return;
	}

	_isEvicting = true;
	while (_idleCount > MaxIdle) {
		destroy(INode::Id{FirstIndex + _oldestIdle, _slots[_oldestIdle].gen});
	}
	_isEvicting = false;
}


void
TreeNodes::removeIdle(Slot& slot) noexcept {
	if (!slot.isIdle) {
		return;
	}

	(slot.previousIdle == NoSlot ? _oldestIdle : _slots[slot.previousIdle].nextIdle) = slot.nextIdle;
	(slot.nextIdle == NoSlot ? _newestIdle : _slots[slot.nextIdle].previousIdle) = slot.previousIdle;
	slot.isIdle = false;
	slot.previousIdle = NoSlot;
	slot.nextIdle = NoSlot;
	_idleCount -= 1;
}


void
TreeNodes::destroy(INode::Id id) noexcept {
	dropParent(id);

	auto& slot = *slotOf(id);
	removeIdle(slot);
	for (auto const linkId : slot.links) {
		_links.erase(linkId);
	}
	_byFile.erase(FileKey{slot.inode.fsTypeId, slot.inode.fileId});
	slot.fs->destroyNode(slot.inode);  // Nothing is left to report a driver error to
	_size -= 1;

	auto const nextGen = slot.gen + 1;
	slot = Slot{};
	slot.gen = nextGen;
	if (nextGen != std::numeric_limits<uint32>::max()) {  // Otherwise it is out of ids, and not used again
		slot.nextFree = _firstFree;
		_firstFree = id.index - FirstIndex;
	}
}
